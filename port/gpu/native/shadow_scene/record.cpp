// SPDX-License-Identifier: GPL-2.0-or-later
#include "shadow_scene/record.h"
#include <cstdio>

namespace shadow {
namespace {
std::string Name(const Key& k) {
    static constexpr const char* kinds = "IMALRG"; // instance, mesh, material, light, resource, group
    const char c = k.kind < Kind::Count ? kinds[static_cast<std::size_t>(k.kind)] : '?';
    return std::string(1, c) + std::to_string(k.index) + "." + std::to_string(k.generation);
}
std::string Num(float f) {
    char b[32];
    std::snprintf(b, sizeof b, "%.9g", static_cast<double>(f));
    return b;
}
struct Text {
    std::string operator()(const cmd::Wait& c) const { return "wait " + std::to_string(c.node); }
    std::string operator()(const cmd::Access& c) const {
        static constexpr const char* stages[] = {"index", "vertex", "depth", "indirect", "pixel"};
        return std::string(c.write ? "write " : "read ") + Name(c.resource) + " v" + std::to_string(c.content) + " s" + std::to_string(c.storage) + " [" + std::to_string(c.offset) +
               "+" + std::to_string(c.bytes) + "] " + stages[static_cast<std::size_t>(c.stage)];
    }
    std::string operator()(const cmd::Begin& c) const {
        return "begin " + Name(c.atlas) + " slot " + std::to_string(c.slot) + " size " + std::to_string(c.size) + " frame " + std::to_string(c.stamp.load) + "/" +
               std::to_string(c.stamp.frame) + "/" + std::to_string(c.stamp.material);
    }
    std::string operator()(const cmd::Clear& c) const { return "clear " + Num(c.depth); }
    std::string operator()(const cmd::Keep&) const { return "keep"; }
    std::string operator()(const cmd::SetViewport& c) const { return "viewport " + Num(c.v.x) + " " + Num(c.v.y) + " " + Num(c.v.w) + " " + Num(c.v.h); }
    std::string operator()(const cmd::Pipeline& c) const {
        static constexpr const char* compare[] = {"?", "less", "less_equal", "other"};
        static constexpr const char* cull[] = {"?", "none", "back", "front"};
        static constexpr const char* variant[] = {"rigid_opaque", "cutout", "group_opaque", "group_cutout", "packed_opaque", "group_blend_cutout", "cutout_cells"};
        static_assert(std::size(variant) == static_cast<std::size_t>(DepthVariant::Count));
        return std::string("pipeline ") + variant[static_cast<std::size_t>(c.variant)] + " " + compare[static_cast<std::size_t>(c.compare)] + " cull " + cull[static_cast<std::size_t>(c.cull)] + " bias " + Num(c.bias_constant) +
               " " + Num(c.bias_slope) + " stride " + std::to_string(c.stride) + " at " + std::to_string(c.position_offset) +
               (c.uv_offset != ~0u ? (c.second_uv ? " uv1 " : " uv ") + std::to_string(c.uv_offset) : "") +
               (c.cull == CullMode::None ? "" : c.front == FrontFace::Clockwise ? " front cw" : c.front == FrontFace::CounterClockwise ? " front ccw" : " front ?");
    }
    std::string operator()(const cmd::Index& c) const { return "index " + Name(c.buffer) + " u" + std::to_string(8 * c.bytes); }
    std::string operator()(const cmd::Vertex& c) const { return "vertex " + Name(c.buffer); }
    std::string operator()(const cmd::Constants& c) const {
        std::string s = "constants";
        for (const float f : c.clip_from_object) s += " " + Num(f);
        return s;
    }
    std::string operator()(const cmd::Draw& c) const {
        return "draw " + Name(c.instance) + " section " + std::to_string(c.section) + " first " + std::to_string(c.first) + " count " + std::to_string(c.count) + " base " + std::to_string(c.base);
    }
    std::string operator()(const cmd::Instances& c) const { return "instances " + Name(c.records) + (c.list.valid() ? " list " + Name(c.list) : ""); }
    std::string operator()(const cmd::Alpha& c) const {
        std::string s = "alpha " + Name(c.texture) + " sampler " + std::to_string(c.test.sampler) + " below " + Num(c.test.reference) + " uv";
        for (const float f : c.test.uv_transform) s += " " + Num(f);
        if (c.test.floor != 0.f) s += " floor " + Num(c.test.floor);
        if (c.test.dither) s += " dither";
        if (c.test.cells != 0) s += " cells " + std::to_string(c.test.cells);
        return s;
    }
    std::string operator()(const cmd::Streams& c) const {
        std::string s = "streams";
        for (const auto& [name, k] : {std::pair{" uv1 ", c.uv1}, {" ids ", c.packed_ids}, {" matrices ", c.packed_matrices}, {" weights ", c.blend_weights}, {" cell_ids ", c.cell_ids}, {" cell_table ", c.cell_table}}) {
            if (k.valid()) s += name + Name(k);
        }
        return s;
    }
    std::string operator()(const cmd::DrawGroup& c) const {
        return "draw " + Name(c.instance) + " section " + std::to_string(c.section) + " first " + std::to_string(c.first) + " count " + std::to_string(c.count) + " base " + std::to_string(c.base) +
               " instances " + std::to_string(c.instances);
    }
    std::string operator()(const cmd::DrawIndirect& c) const {
        return "draw " + Name(c.instance) + " section " + std::to_string(c.section) + " arguments " + Name(c.args) + " at " + std::to_string(c.offset);
    }
    std::string operator()(const cmd::Probe& c) const { return "probe " + std::to_string(c.index); }
    std::string operator()(const cmd::End&) const { return "end"; }
    std::string operator()(const cmd::Signal& c) const { return "signal " + std::to_string(c.node); }
};
} // namespace
std::string ToText(const Command& c) {
    return std::visit(Text{}, c);
}

cmd::Pipeline PipelineOf(const Pass& pass, const Packet& p) {
    const RasterState& r = pass.target.depth.raster[p.raster];
    return {p.variant, pass.target.depth.compare, r.cull, r.bias_constant, r.bias_slope, p.vertex_stride, p.position_offset, p.uv_offset, pass.target.depth.front, p.uv1_buffer.valid()};
}

Result<Chunk> RecordSpan(const Schedule& s, u32 span) {
    if (s == nullptr || span >= s->spans.size()) return Refusal{Code::InvalidRecord, {}, "span"};
    Chunk out{s, span, {}};
    out.commands.reserve(16 + std::size_t{s->spans[span].count} * 7);
    std::optional<cmd::Pipeline> pipeline;
    std::optional<cmd::Index> index;
    std::optional<cmd::Vertex> vertex;
    std::optional<cmd::Instances> instances;
    std::optional<cmd::Alpha> alpha;
    std::optional<cmd::Streams> streams;
    const auto bind = [&](auto& last, const auto& now) {
        if (last == now) return;
        last = now;
        out.commands.emplace_back(now);
    };
    for (u32 i = 0; i < s->spans[span].count; ++i) {
        const Packet& p = s->pass.packets[s->spans[span].first + i];
        bind(pipeline, PipelineOf(s->pass, p));
        bind(index, cmd::Index{p.index_buffer, p.index_bytes});
        if (vertex != cmd::Vertex{p.vertex_buffer}) streams.reset(); // (a packed mesh reads its vertices through the streams' bindings)
        bind(vertex, cmd::Vertex{p.vertex_buffer});
        if (const cmd::Streams x{p.uv1_buffer, p.packed_ids, p.packed_matrices, p.blend_weights, p.cell_ids, p.cell_table}; !(x == cmd::Streams{})) bind(streams, x);
        if (p.source != DrawSource::Single) bind(instances, cmd::Instances{p.records, p.list});
        if (p.alpha_texture.valid()) bind(alpha, cmd::Alpha{p.alpha_texture, p.alpha_test});
        out.commands.emplace_back(cmd::Constants{p.clip_from_object});
        if (p.probe != 0) out.commands.emplace_back(cmd::Probe{p.probe - 1});
        switch (p.source) {
        case DrawSource::Single: out.commands.emplace_back(cmd::Draw{p.instance, p.section, p.first_index, p.index_count, p.base_vertex}); break;
        case DrawSource::AllInstances: out.commands.emplace_back(cmd::DrawGroup{p.instance, p.section, p.first_index, p.index_count, p.base_vertex, p.instances}); break;
        case DrawSource::ProducerList: out.commands.emplace_back(cmd::DrawIndirect{p.instance, p.section, p.args, p.args_offset}); break;
        }
    }
    return out;
}

std::optional<Refusal> Unit::Deliver(Chunk c) {
    const std::scoped_lock lock{m_};
    if (state_ == State::Cancelled) return Refusal{Code::Cancelled, {}, "late span of a cancelled unit"};
    if (state_ != State::Open) return Refusal{Code::AlreadyCommitted, {}, {}};
    if (c.of != schedule_ || c.span >= chunks_.size()) return Refusal{Code::Stale, {}, "span of another schedule"};
    if (chunks_[c.span]) return Refusal{Code::AlreadyCommitted, {}, "span delivered twice"};
    const u32 at = c.span;
    chunks_[at] = std::move(c);
    return std::nullopt;
}
void Unit::Cancel() {
    const std::scoped_lock lock{m_};
    if (state_ != State::Open) return; // (a committed unit is the GPU's: it completes)
    state_ = State::Cancelled;
    chunks_.clear(), schedule_.reset();
}
std::optional<Refusal> Unit::Commit(CommandSink& sink, const Live& live) {
    const std::scoped_lock lock{m_};
    if (state_ == State::Cancelled) return Refusal{Code::Cancelled, {}, {}};
    if (state_ != State::Open) return Refusal{Code::AlreadyCommitted, {}, "one commit, no retry"};
    for (const auto& c : chunks_) {
        if (!c) return Refusal{Code::NotRecorded, {}, "a span is missing"}; // (still open: it may arrive)
    }
    const Pass& p = schedule_->pass;
    if (live.load != p.stamp.load || !(live.atlas == p.target.atlas)) {
        state_ = State::Cancelled;
        chunks_.clear(), schedule_.reset();
        return Refusal{Code::Cancelled, live.atlas, "the world or the atlas changed since the plan"};
    }
    std::vector<Command> all;
    std::size_t n = schedule_->waits.size() + schedule_->uses.size() + 5;
    for (const auto& c : chunks_) n += c->commands.size();
    all.reserve(n);
    for (const u32 w : schedule_->waits) all.emplace_back(cmd::Wait{w});
    for (const Use& u : schedule_->uses) all.emplace_back(cmd::Access{u.resource, u.content, u.storage, u.offset, u.bytes, u.stage, u.write});
    all.emplace_back(cmd::Begin{p.target.atlas, p.target.slot, p.target.size, p.stamp});
    if (p.keep) all.emplace_back(cmd::Keep{});
    else all.emplace_back(cmd::Clear{p.clear_depth}); // (the whole slot view, whatever the viewport)
    all.emplace_back(cmd::SetViewport{p.viewport});
    for (auto& c : chunks_) all.insert(all.end(), c->commands.begin(), c->commands.end());
    all.emplace_back(cmd::End{});
    all.emplace_back(cmd::Signal{schedule_->node});
    chunks_.clear();
    const bool taken = sink.Submit(std::move(all));
    state_ = taken ? State::Committed : State::Failed;
    if (!taken) {
        schedule_.reset();
        return Refusal{Code::SinkRefused, {}, "the sink took nothing"};
    }
    return std::nullopt;
}
void Unit::Completed() {
    const std::scoped_lock lock{m_};
    if (state_ == State::Committed) schedule_.reset();
}
} // namespace shadow
