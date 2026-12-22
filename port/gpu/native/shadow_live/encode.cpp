// SPDX-License-Identifier: GPL-2.0-or-later
#include "render_core/empty_gpu.h"
#include "shadow_live/encode.h"
#include <algorithm>

namespace shadow::live {
u32 BindingMask(DepthVariant v) {
    const auto bits = [](auto... b) { return ((1u << b) | ...); };
    switch (v) {
    case DepthVariant::RigidOpaque: return bits(Vertices);
    case DepthVariant::Cutout: return bits(Vertices, Uvs, AlphaTexture);
    case DepthVariant::GroupOpaque: return bits(Records, Kept, Vertices);
    case DepthVariant::GroupCutout: return bits(Records, Kept, Vertices, Uvs, AlphaTexture);
    case DepthVariant::PackedOpaque: return bits(Vertices, PackedIds, PackedMatrices);
    case DepthVariant::GroupBlendCutout: return bits(Records, Kept, Vertices, Uvs, BlendWeights, AlphaTexture);
    case DepthVariant::CutoutCells: return bits(Vertices, Uvs, CellIds, CellTable, AlphaTexture);
    default: return 0;
    }
}
PipelineKey KeyOf(const cmd::Pipeline& p) {
    return {p.variant, p.compare, p.cull, p.front, p.bias_constant, p.bias_slope};
}

bool Resolves(const ScheduleData& s, const Bindings& b, std::string& why) {
    const auto refuse = [&](const char* w) {
        why = w;
        return false;
    };
    for (const Use& u : s.uses) {
        if (u.stage == Stage::DepthTarget || u.stage == Stage::Pixel) {
            if (!b.image(u.resource)) return refuse("an image is not there");
            continue;
        }
        const auto x = b.buffer(u.resource);
        if (!x) return refuse("a buffer is not there");
        if (u.stage == Stage::Vertex && x->offset % b.storage_alignment != 0) return refuse("a buffer starts where the device cannot bind it");
        if ((u.stage == Stage::Index && x->offset % 2 != 0) || (u.stage == Stage::Indirect && x->offset % 4 != 0)) return refuse("index or argument buffer alignment");
    }
    for (const Packet& p : s.pass.packets) {
        if (p.probe != 0 && !b.probes) return refuse("no queries for the probes");
        if (!b.pipeline(KeyOf(PipelineOf(s.pass, p)))) return refuse("a pipeline is not made");
        if (p.alpha_texture.valid() && !b.sampler(p.alpha_test.sampler)) return refuse("the sampler is not there");
        if (p.vertex_stride % 4 != 0 || p.position_offset % 4 != 0 || (p.uv_offset != ~0u && p.uv_offset % 4 != 0)) return refuse("a vertex layout that is not whole words");
    }
    return true;
}

u32 Encode(vk::CommandBuffer cb, std::span<const Command> unit, const Bindings& b) {
    u32 size = 0, left_out = 0, missing = 0; // (`missing`: a bit per binding that names something which is not there)
    bool no_index = false, no_pipeline = false;
    u32 number = 0;
    const render::runs::Visible* visible = b.visible;
    if (visible != nullptr) {
        const auto draws = std::count_if(unit.begin(), unit.end(), [](const Command& c) { return std::holds_alternative<cmd::Draw>(c) || std::holds_alternative<cmd::DrawGroup>(c) || std::holds_alternative<cmd::DrawIndirect>(c); });
        if (static_cast<std::size_t>(draws) != visible->Draws() || visible->at.size() != visible->Draws() + 1) visible = nullptr;
    }
    ImageBinding target{};
    PushConstants push{};
    DepthVariant variant{};
    bool second_uv = false;
    std::array<vk::DescriptorBufferInfo, AlphaTexture> buffers{};
    vk::DescriptorImageInfo texture{};
    bool dirty = true, writes_depth = true;
    std::optional<u32> probe;
    const auto put = [&](Binding at, const Key& k) {
        const auto x = k.valid() ? b.buffer(k) : std::nullopt;
        const vk::DescriptorBufferInfo info = x ? vk::DescriptorBufferInfo{.buffer = x->buffer, .offset = x->offset, .range = x->bytes} : vk::DescriptorBufferInfo{};
        dirty = dirty || buffers[at] != info;
        buffers[at] = info;
        missing = k.valid() && !x ? missing | 1u << at : missing & ~(1u << at);
    };
    const auto flush = [&] { // before a draw: the set when something in it changed, and the constants
        if (dirty) {
            std::array<vk::WriteDescriptorSet, BindingCount> writes;
            u32 n = 0;
            const u32 mask = BindingMask(variant);
            for (u32 i = 0; i < AlphaTexture; ++i) {
                if ((mask >> i & 1) != 0) writes[n++] = vk::WriteDescriptorSet{.dstBinding = i, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &buffers[i]};
            }
            if ((mask >> AlphaTexture & 1) != 0) writes[n++] = vk::WriteDescriptorSet{.dstBinding = AlphaTexture, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eCombinedImageSampler, .pImageInfo = &texture};
            cb.pushDescriptorSetKHR(vk::PipelineBindPoint::eGraphics, b.layout, 0, vk::ArrayProxy<const vk::WriteDescriptorSet>{n, writes.data()});
            dirty = false;
        }
        cb.pushConstants(b.layout, vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment, 0, sizeof push, &push);
    };
    const auto write = [&](bool on) {
        if (writes_depth != on) cb.setDepthWriteEnable(on), writes_depth = on;
    };
    const auto drawing = [&](u32 indices, const auto& draw) {
        if (no_index || no_pipeline || (missing & BindingMask(variant)) != 0) {
            ++left_out, probe.reset();
            return;
        }
        flush();
        write(!probe);
        if (probe) cb.beginQuery(b.probes, *probe, {});
        draw();
        if (probe) cb.endQuery(b.probes, *probe);
        if (b.behind_draw) b.behind_draw(cb, BindingMask(variant), indices);
        probe.reset();
    };
    for (const Command& c : unit) {
        if (const auto* begin = std::get_if<cmd::Begin>(&c)) {
            size = begin->size, target = *b.image(begin->atlas);
        } else if (const auto* clear = std::get_if<cmd::Clear>(&c); clear != nullptr || std::holds_alternative<cmd::Keep>(c)) {
            // the whole slot view is cleared by the load (or keeps what it holds), then the pass draws into it
            const vk::RenderingAttachmentInfo depth{.imageView = target.view, .imageLayout = target.layout, .loadOp = clear != nullptr ? vk::AttachmentLoadOp::eClear : vk::AttachmentLoadOp::eLoad,
                                                    .storeOp = vk::AttachmentStoreOp::eStore, .clearValue = {.depthStencil = {.depth = clear != nullptr ? clear->depth : 1.f, .stencil = 0}}};
            cb.beginRendering({.renderArea = {{0, 0}, {size, size}}, .layerCount = 1, .pDepthAttachment = &depth});
            cb.setScissor(0, vk::Rect2D{{0, 0}, {size, size}});
            cb.setDepthWriteEnable(true), writes_depth = true;
        } else if (const auto* view = std::get_if<cmd::SetViewport>(&c)) {
            cb.setViewport(0, vk::Viewport{view->v.x, view->v.y + view->v.h, view->v.w, -view->v.h, 0.f, 1.f}); // (y up in clip space, as every captured spot draw)
        } else if (const auto* pipeline = std::get_if<cmd::Pipeline>(&c)) {
            const vk::Pipeline made = b.pipeline(KeyOf(*pipeline));
            no_pipeline = !made;
            if (made) cb.bindPipeline(vk::PipelineBindPoint::eGraphics, made);
            dirty = dirty || variant != pipeline->variant;
            variant = pipeline->variant, second_uv = pipeline->second_uv;
            push.vertex_words = pipeline->stride / 4, push.position_word = pipeline->position_offset / 4;
            push.uv_word = pipeline->uv_offset != ~0u ? pipeline->uv_offset / 4 : 0, push.uv_words = second_uv ? 2 : push.vertex_words;
            if (!second_uv && buffers[Uvs] != buffers[Vertices]) buffers[Uvs] = buffers[Vertices], dirty = true;
            if (!second_uv) missing = (missing >> Vertices & 1) != 0 ? missing | 1u << Uvs : missing & ~(1u << Uvs);
        } else if (const auto* index = std::get_if<cmd::Index>(&c)) {
            const auto i = b.buffer(index->buffer);
            no_index = !i;
            if (i) cb.bindIndexBuffer(i->buffer, i->offset, vk::IndexType::eUint16);
        } else if (const auto* vertex = std::get_if<cmd::Vertex>(&c)) {
            put(Vertices, vertex->buffer);
            if (!second_uv) put(Uvs, vertex->buffer);
        } else if (const auto* streams = std::get_if<cmd::Streams>(&c)) {
            if (streams->uv1.valid()) put(Uvs, streams->uv1);
            put(PackedIds, streams->packed_ids), put(PackedMatrices, streams->packed_matrices), put(BlendWeights, streams->blend_weights);
            put(CellIds, streams->cell_ids), put(CellTable, streams->cell_table);
        } else if (const auto* constants = std::get_if<cmd::Constants>(&c)) {
            push.clip_from_object = constants->clip_from_object;
        } else if (const auto* instances = std::get_if<cmd::Instances>(&c)) {
            push.use_list = instances->list.valid() ? 1 : 0;
            put(Records, instances->records), put(Kept, instances->list.valid() ? instances->list : instances->records); // (the shader names both)
        } else if (const auto* alpha = std::get_if<cmd::Alpha>(&c)) {
            push.uv_transform = alpha->test.uv_transform, push.alpha_reference = alpha->test.reference;
            push.alpha_floor = alpha->test.floor, push.alpha_dither = alpha->test.dither ? 1 : 0, push.cells = alpha->test.cells;
            const auto i = b.image(alpha->texture);
            missing = i ? missing & ~(1u << AlphaTexture) : missing | 1u << AlphaTexture;
            if (i) texture = {.sampler = b.sampler(alpha->test.sampler), .imageView = i->view, .imageLayout = i->layout}, dirty = true;
        } else if (const auto* draw = std::get_if<cmd::Draw>(&c)) {
            const u32 n = number++;
            const bool cut = visible != nullptr && visible->whole[n] == 0;
            if (cut && !probe && visible->at[n] == visible->at[n + 1]) continue; // (nothing of it is in the view; a query is still opened and answers none)
            drawing(draw->count, [&] {
                if (render::NoDraws()) return;
                if (!cut) cb.drawIndexed(draw->count, 1, draw->first, draw->base, 0);
                else for (u32 i = visible->at[n]; i < visible->at[n + 1]; ++i) cb.drawIndexed(visible->ranges[i].count, 1, visible->ranges[i].first, draw->base, 0);
            });
        } else if (const auto* group = std::get_if<cmd::DrawGroup>(&c)) {
            ++number;
            drawing(group->count * group->instances, [&] { if (!render::NoDraws() && !render::NoGroups(true)) cb.drawIndexed(group->count, group->instances, group->first, group->base, 0); });
        } else if (const auto* indirect = std::get_if<cmd::DrawIndirect>(&c)) {
            ++number;
            if (const auto a = b.buffer(indirect->args)) drawing(0, [&] { if (!render::NoDraws() && !render::NoGroups(true)) cb.drawIndexedIndirect(a->buffer, a->offset + indirect->offset, 1, 0x18); });
            else ++left_out, probe.reset();
        } else if (const auto* p = std::get_if<cmd::Probe>(&c)) {
            probe = p->index;
        } else if (std::holds_alternative<cmd::End>(c)) {
            cb.endRendering();
        } // (waits, accesses and the signal are the caller's)
    }
    return left_out;
}
} // namespace shadow::live
