// SPDX-License-Identifier: GPL-2.0-or-later
#include "c8_adapter.h"
#include "native/native_vkb_stream.h"

namespace shadow::adapter {
namespace Gr = Core::C8::Graph;
namespace G = Core::Vkb::Graphics;
namespace Stream = Core::Vkb::Stream;

namespace {
/// Into the current thread's stream (the C8 stage when the graph opened one), with every use declared
struct StreamSink final : CommandSink {
    const ScheduleData& s;
    const GraphBindings& b;
    StreamSink(const ScheduleData& schedule, const GraphBindings& bindings) : s(schedule), b(bindings) {}
    bool Submit(const std::vector<Command>& unit) override {
        std::vector<Stream::Use> uses;
        for (const Use& u : s.uses) {
            if (u.stage == Stage::DepthTarget || u.stage == Stage::Pixel) {
                uses.push_back(Stream::ImageUse(b.vulkan.image(u.resource)->image, u.write));
            } else {
                const live::BufferBinding x = *b.vulkan.buffer(u.resource);
                uses.push_back(Stream::BufferUse(x.buffer, x.offset + u.offset, u.bytes, false));
            }
        }
        Stream::DeferDeclared(Stream::Work::Draw, std::move(uses), [unit, bindings = b.vulkan](vk::CommandBuffer cb) { live::Encode(cb, unit, bindings); });
        return true;
    }
};
} // namespace

std::optional<Gr::Unit> ToGraphUnit(const Schedule& s, std::shared_ptr<Unit> unit, const GraphBindings& b, std::string& why) {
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
                       .check = [s, b](std::string& reason) { return live::Resolves(*s, b.vulkan, reason); },
                       .run =
                           [s, b, unit = std::move(unit)] {
                               StreamSink sink{*s, b};
                               const auto refused = unit->Commit(sink, b.live());
                               return G::DrawResult{.outcome = refused ? G::DrawOutcome::Rejected : G::DrawOutcome::Recorded};
                           }});
    return out;
}
} // namespace shadow::adapter
