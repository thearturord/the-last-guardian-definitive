// SPDX-License-Identifier: GPL-2.0-or-later
#include "geometry_scene/pass.h"
#include <algorithm>

namespace geometry {
u32 Pass::Add(std::span<const u8> bytes) {
    blocks.push_back({static_cast<u32>(constants.size()), static_cast<u32>(bytes.size())});
    constants.insert(constants.end(), bytes.begin(), bytes.end());
    return static_cast<u32>(blocks.size() - 1);
}

Result<Schedule> Compile(Pass pass, const ResourceTable& table, u32 node, std::span<const Node> others, u32 span) {
    if (!pass.stamp.valid() || !(pass.stamp == table.Stamp())) return Refusal{Code::Stale, {}, "the resource facts are another frame's"};
    if (span == 0) return Refusal{Code::InvalidRecord, {}, "span size"};
    UseCollector uses{table, node, others, pass.packets.size() * 8};
    if (auto bad = uses.Image(pass.depth, Stage::DepthTarget, true)) return *bad;
    if (pass.Coloured()) for (const Key& k : pass.colour) if (auto bad = uses.Image(k, Stage::ColorTarget, true)) return *bad;
    const auto inside = [](u64 at, u64 n, u64 size) { return at <= size && n <= size - at; };
    for (const Packet& p : pass.packets) {
        if (!inside(p.buffers_at, p.buffer_count, pass.buffers.size()) || !inside(p.images_at, p.image_count, pass.images.size()) || !inside(p.samplers_at, p.sampler_count, pass.samplers.size()))
            return Refusal{Code::InvalidRange, p.instance, "a packet's bindings"};
        for (u32 i = 0; i < p.buffer_count; ++i) {
            const Bound& b = pass.buffers[p.buffers_at + i];
            if (b.from == Bound::From::Resource) { if (auto bad = uses.WholeBuffer(b.resource, Stage::Vertex)) return *bad; }
            else if (b.from == Bound::From::Block && (b.block >= pass.blocks.size() || pass.blocks[b.block].bytes == 0)) return Refusal{Code::InvalidRange, p.instance, "a constant block that is not there"};
        }
        for (u32 i = 0; i < p.image_count; ++i) if (auto bad = uses.Image(pass.images[p.images_at + i], Stage::Pixel)) return *bad;
        if (p.args.valid()) {
            if (auto bad = uses.WholeBuffer(p.indices, Stage::Index)) return *bad; // (the range is in the arguments)
            if (auto bad = uses.Buffer(p.args, Stage::Indirect, p.args_offset, IndirectBytes)) return *bad;
        } else {
            if (p.index_count == 0 || p.index_count % 3 != 0) return Refusal{Code::InvalidRange, p.instance, "not whole triangles"};
            if (auto bad = uses.Buffer(p.indices, Stage::Index, u64{p.first_index} * 2, u64{p.index_count} * 2)) return *bad;
        }
    }
    auto all = uses.Finish();
    if (!ok(all)) return std::get<Refusal>(all);
    auto& d = std::get<Dependencies>(all);
    auto s = std::make_shared<ScheduleData>();
    const u32 n = static_cast<u32>(pass.packets.size());
    for (u32 at = 0; at < n || at == 0; at += span) s->spans.push_back({at, std::min(span, n - at)});
    s->pass = std::move(pass), s->node = node, s->uses = std::move(d.uses), s->waits = std::move(d.waits);
    return Schedule{std::move(s)};
}

Result<Chunk> RecordSpan(const Schedule& s, u32 span) {
    if (s == nullptr || span >= s->spans.size()) return Refusal{Code::InvalidRecord, {}, "span"};
    Chunk out{s, span, {}};
    out.commands.reserve(std::size_t{s->spans[span].count} * 5);
    std::optional<cmd::Program> program;
    std::optional<cmd::Raster> raster;
    std::optional<cmd::Buffers> buffers;
    std::optional<cmd::Images> images;
    std::optional<cmd::Indices> indices;
    const auto bind = [&](auto& last, auto now) { if (Changes(last, now)) out.commands.emplace_back(std::move(now)); };
    const Pass& pass = s->pass;
    for (u32 i = 0; i < s->spans[span].count; ++i) {
        const Packet& p = pass.packets[s->spans[span].first + i];
        const auto part = [](const auto& all, u32 at, u32 n) { return std::vector(all.begin() + at, all.begin() + at + n); };
        if (Changes(program, cmd::Program{p.program})) out.commands.emplace_back(*program), buffers.reset(), images.reset(); // (another program, another meaning of the bindings)
        bind(raster, cmd::Raster{p.raster});
        bind(buffers, cmd::Buffers{part(pass.buffers, p.buffers_at, p.buffer_count)});
        bind(images, cmd::Images{part(pass.images, p.images_at, p.image_count), part(pass.samplers, p.samplers_at, p.sampler_count)});
        bind(indices, cmd::Indices{p.indices});
        if (p.args.valid()) out.commands.emplace_back(cmd::DrawIndirect{p.instance, p.section, p.args, p.args_offset});
        else out.commands.emplace_back(cmd::Draw{p.instance, p.section, p.first_index, p.index_count});
    }
    return out;
}

std::optional<Refusal> Unit::Commit(CommandSink& sink, const Live& live) {
    return Join(
        sink,
        [&](const ScheduleData& s) -> std::optional<Refusal> {
            if (live.load == s.pass.stamp.load && live.depth == s.pass.depth) return std::nullopt;
            return Refusal{Code::Cancelled, live.depth, "the world or the targets changed since the plan"};
        },
        [](const ScheduleData& s, std::vector<Command>& all) {
            for (const u32 w : s.waits) all.emplace_back(cmd::Wait{w});
            for (const Use& u : s.uses) all.emplace_back(cmd::Access{u.resource, u.content, u.storage, u.offset, u.bytes, u.stage, u.write});
            all.emplace_back(cmd::Begin{s.pass.colour, s.pass.depth, s.pass.width, s.pass.height, s.pass.stamp});
        },
        [](const ScheduleData& s, std::vector<Command>& all) { all.emplace_back(cmd::End{}), all.emplace_back(cmd::Signal{s.node}); });
}
} // namespace geometry
