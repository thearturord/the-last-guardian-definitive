// SPDX-License-Identifier: GPL-2.0-or-later
#include "c8_adapter.h"
#include "native/native_vkb_stream.h"

namespace shadow::adapter {
namespace Gr = Core::C8::Graph;
namespace G = Core::Vkb::Graphics;
namespace Stream = Core::Vkb::Stream;

bool Resolves(const ScheduleData& s, const Bindings& b, std::string& why) {
    for (const Use& u : s.uses) {
        const bool bound = u.stage == Stage::DepthTarget || u.stage == Stage::Pixel ? b.image(u.resource).has_value() : b.buffer(u.resource).has_value();
        if (!bound || !b.graph_id(u.resource)) {
            why = "shadow_scene_unbound_resource";
            return false;
        }
    }
    for (const Packet& p : s.pass.packets) {
        if (!b.pipeline(PipelineOf(s.pass, p))) {
            why = "shadow_scene_pipeline_not_made";
            return false;
        }
        const cmd::Streams streams{{}, p.packed_ids, p.packed_matrices, p.blend_weights, p.cell_ids, p.cell_table};
        if (!(streams == cmd::Streams{}) && !b.stream_set(streams, p.vertex_buffer)) {
            why = "shadow_scene_descriptors_not_made";
            return false;
        }
        if ((p.source != DrawSource::Single && !b.instance_set({p.records, p.list})) || (p.alpha_texture.valid() && !b.alpha_set({p.alpha_texture, p.alpha_test}))) {
            why = "shadow_scene_descriptors_not_made";
            return false;
        }
    }
    return true;
}

void Encode(vk::CommandBuffer cb, const std::vector<Command>& unit, const Bindings& b) {
    ImageBinding target{};
    cmd::Begin begin{};
    PushConstants push{};
    Key vertices{};
    const auto constants = [&] { cb.pushConstants(b.layout, vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment, 0, sizeof push, &push); };
    for (const Command& c : unit) {
        if (const auto* x = std::get_if<cmd::Begin>(&c)) {
            begin = *x, target = *b.image(x->atlas);
        } else if (const auto* x = std::get_if<cmd::Clear>(&c)) {
            // the whole slot view is cleared by the load, then the pass draws into it
            const vk::RenderingAttachmentInfo depth{.imageView = target.view, .imageLayout = target.layout, .loadOp = vk::AttachmentLoadOp::eClear,
                                                    .storeOp = vk::AttachmentStoreOp::eStore, .clearValue = {.depthStencil = {.depth = x->depth, .stencil = 0}}};
            cb.beginRendering({.renderArea = {{0, 0}, {begin.size, begin.size}}, .layerCount = 1, .pDepthAttachment = &depth});
            cb.setScissor(0, vk::Rect2D{{0, 0}, {begin.size, begin.size}});
        } else if (const auto* x = std::get_if<cmd::SetViewport>(&c)) {
            // y up in clip space, as the light matrix has it (to be confirmed against the consumer's lookup before any live use)
            cb.setViewport(0, vk::Viewport{x->v.x, x->v.y + x->v.h, x->v.w, -x->v.h, 0.f, 1.f});
        } else if (const auto* x = std::get_if<cmd::Pipeline>(&c)) {
            cb.bindPipeline(vk::PipelineBindPoint::eGraphics, b.pipeline(*x));
            push.vertex_words = x->stride / 4;
        } else if (const auto* x = std::get_if<cmd::Index>(&c)) {
            const BufferBinding i = *b.buffer(x->buffer);
            cb.bindIndexBuffer(i.buffer, i.offset, vk::IndexType::eUint16);
        } else if (const auto* x = std::get_if<cmd::Vertex>(&c)) {
            const BufferBinding v = *b.buffer(x->buffer);
            cb.bindVertexBuffers(0, v.buffer, v.offset);
            vertices = x->buffer;
        } else if (const auto* x = std::get_if<cmd::Streams>(&c)) { // (recorded after the vertex buffer)
            if (x->uv1.valid()) {
                const BufferBinding v = *b.buffer(x->uv1);
                cb.bindVertexBuffers(1, v.buffer, v.offset);
            }
            cmd::Streams rest = *x;
            rest.uv1 = {};
            if (!(rest == cmd::Streams{})) cb.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, b.layout, 2, b.stream_set(rest, vertices), {});
        } else if (const auto* x = std::get_if<cmd::Constants>(&c)) {
            push.clip_from_object = x->clip_from_object;
            constants();
        } else if (const auto* x = std::get_if<cmd::Draw>(&c)) {
            cb.drawIndexed(x->count, 1, x->first, x->base, 0);
        } else if (const auto* x = std::get_if<cmd::Instances>(&c)) {
            push.use_list = x->list.valid() ? 1 : 0; // (pushed with the draw's constants, which follow)
            cb.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, b.layout, 0, b.instance_set(*x), {});
        } else if (const auto* x = std::get_if<cmd::Alpha>(&c)) {
            push.uv_transform = x->test.uv_transform, push.alpha_reference = x->test.reference;
            push.alpha_floor = x->test.floor, push.alpha_dither = x->test.dither ? 1 : 0, push.cells = x->test.cells;
            cb.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, b.layout, 1, b.alpha_set(*x), {});
        } else if (const auto* x = std::get_if<cmd::DrawGroup>(&c)) {
            cb.drawIndexed(x->count, x->instances, x->first, x->base, 0);
        } else if (const auto* x = std::get_if<cmd::DrawIndirect>(&c)) {
            const BufferBinding a = *b.buffer(x->args);
            cb.drawIndexedIndirect(a.buffer, a.offset + x->offset, 1, 0x18);
        } else if (std::holds_alternative<cmd::End>(c)) {
            cb.endRendering();
        } // (waits, accesses and the signal are the graph's: declared before recording)
    }
}

namespace {
/// Into the current thread's stream (the C8 stage when the graph opened one), with every use declared
struct StreamSink final : CommandSink {
    const ScheduleData& s;
    const Bindings& b;
    StreamSink(const ScheduleData& schedule, const Bindings& bindings) : s(schedule), b(bindings) {}
    bool Submit(const std::vector<Command>& unit) override {
        std::vector<Stream::Use> uses;
        for (const Use& u : s.uses) {
            if (u.stage == Stage::DepthTarget) {
                uses.push_back(Stream::ImageUse(b.image(u.resource)->image, true));
            } else if (u.stage == Stage::Pixel) {
                uses.push_back(Stream::ImageUse(b.image(u.resource)->image, false));
            } else {
                const BufferBinding x = *b.buffer(u.resource);
                uses.push_back(Stream::BufferUse(x.buffer, x.offset + u.offset, u.bytes, false));
            }
        }
        Stream::DeferDeclared(Stream::Work::Draw, std::move(uses), [unit, bindings = b](vk::CommandBuffer cb) { Encode(cb, unit, bindings); });
        return true;
    }
};
} // namespace

std::optional<Gr::Unit> ToGraphUnit(const Schedule& s, std::shared_ptr<Unit> unit, const Bindings& b, std::string& why) {
    Gr::Unit out;
    out.version = {s->pass.stamp.load, s->pass.stamp.frame, s->pass.stamp.material};
    out.view = 1, out.slot = s->pass.target.slot;
    for (const Use& u : s->uses) {
        const auto id = b.graph_id(u.resource);
        if (!id) {
            why = "shadow_scene_unbound_resource";
            return std::nullopt;
        }
        const u32 size = s->pass.target.size;
        out.accesses.push_back({.resource_id = id->first, .generation = id->second, .offset = u.write ? 0 : u.offset, .size = u.write ? 0 : u.bytes,
                                .rect = u.write ? Gr::Rect{0, 0, size, size} : Gr::Rect{}, .write = u.write, .stage = 0});
    }
    for (const u32 w : s->waits) out.waits.push_back(w);
    out.pre.push_back({.name = "shadow_scene",
                       .check = [s, b](std::string& reason) { return Resolves(*s, b, reason); },
                       .run =
                           [s, b, unit = std::move(unit)] {
                               StreamSink sink{*s, b};
                               const auto refused = unit->Commit(sink, b.live());
                               return G::DrawResult{.outcome = refused ? G::DrawOutcome::Rejected : G::DrawOutcome::Recorded};
                           }});
    return out;
}
} // namespace shadow::adapter
