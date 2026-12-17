// SPDX-License-Identifier: GPL-2.0-or-later
#include "render_core/frame_plan.h"
#include <algorithm>
#include <optional>

namespace render {
namespace {
/// A use with the memory behind it
struct Placed {
    Key resource{};
    bool image{};
    Part part{};
    WorkMask work{};
    bool write{}, keeps{}, everything{};
    u64 allocation{}, begin{}, end{}; ///< (an image: all of its storage)
    u64 storage{};
};
/// One resource in one storage: what one of them names, the other names too
bool Same(const Placed& a, const Placed& b) { return a.resource == b.resource && a.allocation == b.allocation && a.storage == b.storage; }
bool Meet(const Placed& a, const Placed& b) {
    if (a.everything || b.everything) return true;
    if (Same(a, b)) return a.part.Meets(b.part);
    return a.allocation == b.allocation && a.begin < b.end && b.begin < a.end;
}
/// A write's kinds of reading at other stages than where it writes
WorkMask Besides(const Placed& a) { return a.write && !a.everything ? a.work & ~AllWrites & ~((a.work & AllWrites) >> 1) : 0; }
/// What a barrier between the two has to name: what they share of one resource, or nothing (all memory)
PlannedBarrier Between(const Placed& a, const Placed& b) {
    PlannedBarrier x{.from = a.write ? a.work & AllWrites : a.work, .to = b.work}; // (a write at a stage speaks for a read at the same one)
    if (a.everything || b.everything || !Same(a, b)) return x;
    x.resource = a.resource, x.image = a.image;
    x.part = {std::max(a.part.begin, b.part.begin), std::min(a.part.end, b.part.end), std::max(a.part.mip, b.part.mip), std::min(a.part.mip_end, b.part.mip_end), std::max(a.part.layer, b.part.layer), std::min(a.part.layer_end, b.part.layer_end)};
    return x;
}
/// The barrier speaks for all that `need` names
bool Names(const PlannedBarrier& b, const PlannedBarrier& need) {
    return !b.resource.valid() || (b.resource == need.resource && b.part.Holds(need.part));
}
/// What of `a` is not in `b`
void Without(const Part& a, const Part& b, std::vector<Part>& out) {
    if (!a.Meets(b)) { out.push_back(a); return; }
    Part rest = a;
    const auto cut = [&](auto Part::*lo, auto Part::*hi) {
        if (rest.*lo < b.*lo) { Part x = rest; x.*hi = b.*lo, out.push_back(x), rest.*lo = b.*lo; }
        if (b.*hi < rest.*hi) { Part x = rest; x.*lo = b.*hi, out.push_back(x), rest.*hi = b.*hi; }
    };
    cut(&Part::begin, &Part::end), cut(&Part::mip, &Part::mip_end), cut(&Part::layer, &Part::layer_end);
}
void Cut(std::vector<Part>& open, const Part& by) {
    std::vector<Part> rest;
    for (const Part& p : open) Without(p, by, rest);
    open.swap(rest);
}
bool Any(const std::vector<Part>& open, const Part& p) {
    return std::any_of(open.begin(), open.end(), [&](const Part& x) { return x.Meets(p); });
}
/// The box around what `p` holds of them
Part Around(const std::vector<Part>& open, const Part& p) {
    Part box{~0ull, 0, ~0u, 0, ~0u, 0};
    for (const Part& x : open) if (x.Meets(p)) {
        box.begin = std::min(box.begin, std::max(x.begin, p.begin)), box.end = std::max(box.end, std::min(x.end, p.end));
        box.mip = std::min(box.mip, std::max(x.mip, p.mip)), box.mip_end = std::max(box.mip_end, std::min(x.mip_end, p.mip_end));
        box.layer = std::min(box.layer, std::max(x.layer, p.layer)), box.layer_end = std::max(box.layer_end, std::min(x.layer_end, p.layer_end));
    }
    return box;
}
/// What `w` touches of `x`, counted as `x` counts. An image under another name: all of `x`, nobody knows which texels. Nothing: they do not meet
std::optional<Part> Seen(const Placed& w, const Placed& x) {
    if (Same(w, x)) return w.part.Meets(x.part) ? std::optional{w.part} : std::nullopt;
    if (w.allocation != x.allocation || w.begin >= x.end || x.begin >= w.end) return std::nullopt;
    Part p = x.part;
    if (x.image) return p;
    const u64 base = x.begin - x.part.begin; // (where the buffer lies in the allocation)
    p.begin = std::max(w.begin, x.begin) - base, p.end = std::min(w.end, x.end) - base;
    return p;
}
/// The contents `x` finds in front of pass `j` are known, all of them: back from there, the last write of each piece, then what the resource held before the frame
bool Filled(const std::vector<std::vector<Placed>>& uses, u32 first, u32 j, const Placed& x, bool published) {
    std::vector<Part> open{x.part};
    for (u32 i = j; i-- > first && !open.empty();) for (const Placed& w : uses[i]) {
        if (!w.write || w.everything) continue; // (an undeclared pass: proves nothing)
        const auto made = Seen(w, x);
        if (!made || !Any(open, *made)) continue;
        if (!Same(w, x) && (w.image || x.image)) return false; // (texels in their own order under another name: what was there is lost, and nothing anybody can name is there instead)
        if (!w.keeps) Cut(open, *made);
    }
    return open.empty() || published;
}
constexpr u32 None = ~0u;
u32 Later(u32 a, u32 b) { return a == None ? b : b == None ? a : std::max(a, b); }
/// The stages of a set of work, reading or writing
WorkMask Stages(WorkMask m) { return (m | m >> 1) & 0x55555555u; }
struct Edge {
    u32 from{}, to{};
    PlannedBarrier need;
    const CarriedUse* shown{}; ///< a read of what an earlier frame wrote: that frame's write, which may have been shown to this kind of work already
};
} // namespace

Result<FramePlan> PlanFrame(std::span<const PassDecl> passes, const ResourceTable& frame, const PlanRules& rules, const Carried& before) {
    // What earlier frames did stands in front of the passes as passes of its own, one per stretch of the same frame and queue, in the order it was done: a frame that went from one queue to the
    // other and back must not have its queues sorted apart, or a write would hide one that came after it. They are on the queues: nothing is put in front of them, and they go out of the plan
    // again at the end
    std::vector<std::pair<u64, Lane>> early;
    for (const CarriedUse& u : before.uses) if (early.empty() || early.back() != std::pair{u.frame, u.lane}) early.emplace_back(u.frame, u.lane);
    const u32 count = static_cast<u32>(passes.size()), m = static_cast<u32>(early.size()), n = m + count, ground = m != 0 ? 1 : 0; // (`ground`: the first level of this frame)
    std::vector<std::vector<Placed>> uses(n);
    std::vector<std::vector<const CarriedUse*>> origin(m);
    std::size_t stretch = 0;
    for (const CarriedUse& u : before.uses) {
        if (early[stretch] != std::pair{u.frame, u.lane}) ++stretch;
        const std::size_t at = stretch;
        uses[at].push_back({.resource = u.resource, .image = u.image, .part = u.part, .work = u.work, .write = u.write, .keeps = u.keeps, .everything = u.everything, .allocation = u.allocation, .begin = u.begin, .end = u.end, .storage = u.storage});
        origin[at].push_back(&u);
    }
    // what is still being written by somebody this plan cannot order
    struct Open { const ResourceState* r; Code code; const char* why; };
    std::vector<Open> outside;
    for (const ResourceState& r : frame.All()) {
        if (r.ready != Readiness::Pending) continue;
        if (r.writer == 0) { outside.push_back({&r, Code::PendingWriter, "is being written outside the plan"}); continue; }
        const bool there = r.writer <= count && !passes[r.writer - 1].unknown && std::any_of(passes[r.writer - 1].uses.begin(), passes[r.writer - 1].uses.end(), [&](const PassUse& u) { return u.write && u.resource == r.resource; });
        if (!there) outside.push_back({&r, Code::MissingWriter, "waits for a writer that is not in the plan, or does not declare the write"});
    }
    for (u32 j = m; j < n; ++j) {
        const PassDecl& p = passes[j - m];
        if (p.unknown) {
            if (!outside.empty()) return Refusal{outside[0].code, outside[0].r->resource, "pass " + p.name + " does not say what it touches, and something " + outside[0].why};
            uses[j].push_back({.work = AllWork, .write = true, .everything = true});
            continue;
        }
        for (const PassUse& u : p.uses) {
            const ResourceState* r = frame.Find(u.resource);
            if (u.also != 0 && (!u.write || !u.keeps || (u.also & (AllWrites | ~AllWork)) != 0)) return Refusal{Code::AliasConflict, u.resource, "pass " + p.name + ": only a write that keeps can be looked at otherwise too, and only be looked at"};
            if (r == nullptr) return Refusal{Code::NoTarget, u.resource, "pass " + p.name + " names a resource the frame does not know"};
            if (r->lease == nullptr || r->lease->storage != r->storage) return Refusal{Code::StorageRenamedWithoutLease, u.resource, "pass " + p.name + ": no storage held for it"};
            Placed x{.resource = u.resource, .image = r->image, .part = u.part, .work = Work(u.stage, u.write) | (u.write && u.keeps ? Work(u.stage, false) | (u.also & ~AllWrites) : 0), .write = u.write, .keeps = u.write && u.keeps, .allocation = r->lease->allocation, .begin = r->lease->base, .end = r->lease->base + r->lease->bytes, .storage = r->storage};
            if (r->image) {
                x.part.begin = 0, x.part.end = ~0ull;
                const auto clamp = [](u32& end, u32 most) { const bool in = end == ~0u || most == 0 || end <= most; if (end == ~0u && most != 0) end = most; return in; };
                const bool mips = clamp(x.part.mip_end, r->mips), layers = clamp(x.part.layer_end, r->layers);
                if (!mips || !layers || x.part.mip >= x.part.mip_end || x.part.layer >= x.part.layer_end) return Refusal{Code::InvalidRange, u.resource, "pass " + p.name + ": mips or layers it does not have"};
            } else {
                x.part.mip = x.part.layer = 0, x.part.mip_end = x.part.layer_end = ~0u, x.part.end = std::min(x.part.end, r->lease->bytes);
                if (x.part.begin >= x.part.end || (u.part.end != ~0ull && u.part.end > r->lease->bytes)) return Refusal{Code::RangeOutOfLease, u.resource, "pass " + p.name + ": a range outside the storage"};
                x.begin = r->lease->base + x.part.begin, x.end = r->lease->base + x.part.end;
            }
            for (const Open& o : outside) {
                const Backing* l = o.r->lease.get();
                const bool same = o.r->resource == u.resource, shared = l != nullptr && l->allocation == x.allocation && x.begin < l->base + l->bytes && l->base < x.end;
                if (same || shared) return Refusal{o.code, u.resource, "pass " + p.name + ": what it touches " + o.why};
            }
            for (const Placed& o : uses[j]) if ((o.write || x.write) && Meet(o, x)) return Refusal{Code::AliasConflict, u.resource, "pass " + p.name + " writes a part it also names otherwise"};
            const bool pending = r->ready == Readiness::Pending;
            if ((!u.write || u.keeps) && !Filled(uses, m, j, x, !pending && r->content != 0 && r->provenance != Provenance::Unknown)) {
                if (pending && r->writer == j - m + 1) return Refusal{Code::Cycle, u.resource, "pass " + p.name + " would wait for itself"};
                if (pending && r->writer > j - m + 1) return Refusal{Code::Cycle, u.resource, "pass " + p.name + " reads what a pass behind it writes"};
                return Refusal{Code::MissingProducer, u.resource, "pass " + p.name + " reads what nobody has written, at least in part"};
            }
            uses[j].push_back(x);
        }
    }
    // who depends on whom, and through what
    std::vector<Edge> edges;
    FramePlan out;
    out.needs.resize(n);
    for (u32 j = 0; j < n; ++j) {
        out.needs[j].id = j + 1;
        if (j < m) continue;
        for (const Placed& u : uses[j]) {
            // What of it no pass in between has written again. Those that did are waited for, and they waited themselves. Something written under another name of the memory is
            // only settled by a write that leaves nothing of it: a barrier for this name does not speak for that one
            std::vector<Part> open{u.part}, open_other{u.part};
            for (u32 i = j; i-- > 0 && !(open.empty() && open_other.empty());) {
                bool all = false;
                for (std::size_t at = 0; at < uses[i].size(); ++at) {
                    const Placed& v = uses[i][at];
                    if (!(u.write || v.write)) continue;
                    PlannedBarrier need = Between(v, u);
                    if (!u.everything && !v.everything) {
                        const auto part = Seen(v, u);
                        if (!part || !Any(Same(v, u) ? open : open_other, *part)) continue;
                        if (Same(v, u)) need.part = Around(open, *part); // (no more than what is still open)
                    }
                    edges.push_back({i, j, need, i < m && !u.write && Same(v, u) ? origin[i][at] : nullptr}), all = all || v.everything;
                    if (const WorkMask looked = Besides(v); looked != 0 && u.write) { // (the looking is done too before it is written again, or before a pass that does not say what it does: an order, at its own stages)
                        PlannedBarrier order = need;
                        order.from = looked, edges.push_back({i, j, order, nullptr});
                    }
                    if (auto& a = out.needs[j].after; std::find(a.begin(), a.end(), i + 1) == a.end()) a.push_back(i + 1);
                }
                if (all && i >= m) break;     // (of earlier frames there may be one for each queue, and neither stands behind the other)
                if (u.everything || all) continue;
                for (const Placed& w : uses[i]) {
                    if (!w.write || (!Same(w, u) && (w.image || u.image))) continue;
                    const auto part = Seen(w, u);
                    if (!part) continue;
                    Cut(open, *part);
                    if (!w.keeps) Cut(open_other, *part);
                }
            }
        }
        std::sort(out.needs[j].after.begin(), out.needs[j].after.end());
    }
    // the second queue: what is allowed there and has something of the first queue to run beside
    std::vector<Lane> lane(n, Lane::Graphics);
    if (rules.second_queue) {
        std::vector<std::vector<bool>> behind(n, std::vector<bool>(n)); // [j][i]: j comes after i
        for (u32 j = m; j < n; ++j) for (const u32 a : out.needs[j].after) {
            if (a <= m) continue;
            behind[j][a - 1] = true;
            for (u32 k = 0; k < a - 1; ++k) if (behind[a - 1][k]) behind[j][k] = true;
        }
        const WorkMask compute = Work(Stage::Compute, false) | Work(Stage::Compute, true) | Work(Stage::Indirect, false) | Work(Stage::Copy, false) | Work(Stage::Copy, true);
        for (u32 j = m; j < n; ++j) {
            if (!passes[j - m].beside || passes[j - m].unknown || std::any_of(uses[j].begin(), uses[j].end(), [&](const Placed& u) { return (u.work & ~compute) != 0; })) continue;
            for (u32 k = m; k < n && lane[j] == Lane::Graphics; ++k) if (k != j && !passes[k - m].beside && !behind[j][k] && !behind[k][j]) lane[j] = Lane::Compute;
        }
    }
    for (u32 i = 0; i < m; ++i) lane[i] = early[i].second;
    std::erase_if(edges, [&](const Edge& e) { return e.shown != nullptr && (e.need.to & ~e.shown->shown[static_cast<std::size_t>(lane[e.to])]) == 0; });
    for (u32 j = m; j < n; ++j) std::erase_if(out.needs[j].after, [&](u32 a) { return a <= m && std::none_of(edges.begin(), edges.end(), [&](const Edge& e) { return e.to == j && e.from == a - 1; }); });
    std::vector<u32> level(n);
    std::array<u32, 2> last{ground, ground};
    std::size_t at = 0; // (edges are sorted by the later pass)
    for (u32 j = m; j < n; ++j) {
        level[j] = ground;
        u32& here = last[static_cast<std::size_t>(lane[j])];
        if (rules.keep_order) level[j] = here;
        for (; at < edges.size() && edges[at].to == j; ++at) level[j] = std::max(level[j], level[edges[at].from] + 1);
        here = std::max(here, level[j]);
        out.levels = std::max(out.levels, level[j] + 1);
    }
    out.levels = std::max(out.levels, ground);
    std::vector<u32> order(n), place(n);
    for (u32 j = 0; j < n; ++j) order[j] = j;
    std::stable_sort(order.begin(), order.end(), [&](u32 a, u32 b) { return level[a] < level[b]; });
    for (u32 s = 0; s < n; ++s) place[order[s]] = s, out.steps.push_back({.pass = order[s], .lane = lane[order[s]], .level = level[order[s]]});
    // in front of which step a queue's level begins
    std::vector<std::array<u32, 2>> first(out.levels, {None, None});
    for (u32 s = n; s-- > 0;) first[out.steps[s].level][static_cast<std::size_t>(out.steps[s].lane)] = s;
    // Across queues first: what a step waits for, and which steps of its own queue that brings with it (there and back again)
    std::vector<u32> other(n, None), own(n, None); // per step, with what the steps before it on its queue already have
    for (u32 s = m; s < n; ++s) {
        PlanStep& step = out.steps[s];
        u32 front = None;
        for (u32 k = s; k-- > 0 && front == None;) if (out.steps[k].lane == step.lane) front = k;
        if (front != None) other[s] = other[front], own[s] = own[front];
        u32 need = None;
        for (const u32 a : out.needs[step.pass].after) if (lane[a - 1] != step.lane) need = Later(need, place[a - 1]);
        if (need < m) for (u32 k = need + 1; k < m; ++k) if (early[k] == early[need]) need = k; // (a frame is waited for as a whole)
        if (need == None || (other[s] != None && other[s] >= need)) continue;
        step.waits.assign(1, need), other[s] = need;
        own[s] = Later(own[s], other[need]);
    }
    // On one queue: barriers, level by level. A read before a write needs an order only, no memory: last, when what the others bring is known
    std::erase_if(edges, [&](const Edge& e) { return lane[e.from] != lane[e.to] || (own[place[e.to]] != None && own[place[e.to]] >= place[e.from]); });
    const auto only_order = [](const Edge& e) { return (e.need.from & AllWrites) == 0; };
    std::stable_sort(edges.begin(), edges.end(), [&](const Edge& a, const Edge& b) { return level[a.to] != level[b.to] ? level[a.to] < level[b.to] : only_order(a) < only_order(b); });
    // The earlier pass of `e` is served: what comes after it, barrier by barrier, reaches the later one; and what it wrote, once out of the caches, is shown by every later
    // barrier over it that comes after it. For memory the chain goes through barriers that speak for this resource only (Khronos' validation does not follow it through another
    // one's: random frame 386). `without`: a barrier of the last batch that is not counted
    const auto served = [&](const Edge& e, std::size_t without) {
        const std::size_t l = static_cast<std::size_t>(lane[e.to]);
        WorkMask behind = Stages(e.need.from), reached = 0, shown = 0;
        bool flushed = false;
        for (u32 k = level[e.from] + 1; k <= level[e.to]; ++k) {
            if (first[k][l] == None) continue;
            const auto& batch = out.steps[first[k][l]].before;
            WorkMask more = 0;
            bool now = false;
            for (std::size_t i = 0; i < batch.size(); ++i) {
                const PlannedBarrier& x = batch[i];
                if (k == level[e.to] && i == without) continue;
                const bool after = (Stages(x.from) & behind) != 0, over = (x.from & AllWrites) != 0 && Names(x, e.need), its = over && (e.need.from & ~x.from) == 0;
                if (after && (only_order(e) || Names(x, e.need))) more |= Stages(x.to);
                if (its || (over && after && flushed)) shown |= x.to;
                now = now || its;
            }
            behind |= more, reached |= more, flushed = flushed || now;
        }
        return only_order(e) ? (Stages(e.need.to) & ~reached) == 0 : (e.need.to & ~shown) == 0;
    };
    // Barriers of a level that turn out not to be needed for any of these edges
    const auto tidy = [&](u32 here, std::size_t a, std::size_t b, bool orders) {
        for (const u32 s : first[here]) {
            if (s == None) continue;
            auto& batch = out.steps[s].before;
            for (std::size_t i = batch.size(); i-- > 0;) {
                if (((batch[i].from & AllWrites) == 0) != orders) continue;
                bool needed = false;
                for (std::size_t k = a; k < b && !needed; ++k) needed = lane[edges[k].to] == out.steps[s].lane && !served(edges[k], i);
                if (!needed) batch.erase(batch.begin() + static_cast<std::ptrdiff_t>(i));
            }
        }
    };
    for (std::size_t from = 0, half = 0, to = 0; from < edges.size(); from = to) {
        const u32 here = level[edges[from].to];
        for (half = from; half < edges.size() && level[edges[half].to] == here && !only_order(edges[half]); ++half) {
            const Edge& e = edges[half];
            if (served(e, ~std::size_t{0})) continue;
            auto& batch = out.steps[first[here][static_cast<std::size_t>(lane[e.to])]].before;
            const auto same = std::find_if(batch.begin(), batch.end(), [&](const PlannedBarrier& x) { return x.resource == e.need.resource && x.part == e.need.part; });
            if (same != batch.end()) same->from |= e.need.from, same->to |= e.need.to;
            else batch.push_back(e.need);
        }
        tidy(here, from, half, false);
        for (to = half; to < edges.size() && level[edges[to].to] == here; ++to) {
            const Edge& e = edges[to];
            if (served(e, ~std::size_t{0})) continue;
            auto& batch = out.steps[first[here][static_cast<std::size_t>(lane[e.to])]].before;
            const auto same = std::find_if(batch.begin(), batch.end(), [&](const PlannedBarrier& x) { return x.from == e.need.from; });
            if (same != batch.end()) same->to |= e.need.to;
            else batch.push_back({.from = e.need.from, .to = e.need.to});
        }
        tidy(here, half, to, true);
    }
    // what the next frame has to know
    out.uses.resize(count);
    for (u32 j = m; j < n; ++j) for (const Placed& u : uses[j])
        out.uses[j - m].push_back({.resource = u.resource, .image = u.image, .write = u.write, .keeps = u.keeps, .everything = u.everything, .part = u.part, .work = u.work, .allocation = u.allocation, .begin = u.begin, .end = u.end, .lane = lane[j], .frame = frame.Stamp().frame, .storage = u.storage});
    // the early ones go out again
    out.steps.erase(out.steps.begin(), out.steps.begin() + m), out.needs.erase(out.needs.begin(), out.needs.begin() + m), out.levels -= ground;
    for (Node& x : out.needs) {
        x.id -= m, std::erase_if(x.after, [&](u32 a) { return a <= m; });
        for (u32& a : x.after) a -= m;
    }
    for (PlanStep& s : out.steps) {
        s.pass -= m, s.level -= ground;
        for (u32& w : s.waits) if (w < m) s.waits_frame = early[w].first; else w -= m;
        if (s.waits_frame != 0) s.waits.clear();
        out.barriers += static_cast<u32>(s.before.size());
        for (const u32 w : s.waits) out.steps[w].signals = true, ++out.cuts;
    }
    if (rules.second_queue) {
        std::map<Key, u32> by;
        for (u32 j = 0; j < n; ++j) for (const Placed& u : uses[j]) if (!u.everything && (j >= m || (frame.Find(u.resource) != nullptr && frame.Find(u.resource)->storage == u.storage))) by[u.resource] |= 1u << static_cast<u32>(lane[j]);
        for (const auto& [k, queues] : by) if (queues == 3) out.on_both.push_back(k);
    }
    out.after = Left(out, before, out.steps.size());
    return out;
}
void Carried::Add(const CarriedUse& u) {
    const auto same = [&](const CarriedUse& c) { return c.resource == u.resource && c.allocation == u.allocation && c.storage == u.storage; };
    if (u.everything) uses.clear();
    else if (u.write && !u.keeps) std::erase_if(uses, [&](const CarriedUse& c) {
        return !c.everything && ((same(c) && u.part.Holds(c.part)) || (!u.image && !c.image && u.allocation == c.allocation && u.begin <= c.begin && c.end <= u.end));
    });
    else if (!u.write) for (CarriedUse& c : uses) if (c.write && same(c) && u.part.Holds(c.part)) c.shown[static_cast<std::size_t>(u.lane)] |= u.lane == c.lane ? u.work : AllWork; // (a wait shows everything)
    // (the same again takes the newest place: later than it was can only wait for more. Two stages never become one use: a barrier behind one of them says nothing of the other)
    std::erase_if(uses, [&](const CarriedUse& c) { return !c.everything && !u.everything && c.lane == u.lane && c.work == u.work && same(c) && c.part == u.part; });
    uses.push_back(u);
    if (uses.size() <= Most) return;
    const bool both = std::any_of(uses.begin(), uses.end(), [](const CarriedUse& c) { return c.lane == Lane::Compute; });
    uses.assign(both ? 2 : 1, {.write = true, .everything = true, .work = AllWork, .lane = Lane::Graphics, .frame = u.frame});
    if (both) uses[0].lane = Lane::Compute;
}
Carried Left(const FramePlan& plan, const Carried& before, std::size_t steps) {
    std::vector<bool> ran(plan.uses.size());
    for (std::size_t s = 0; s < std::min(steps, plan.steps.size()); ++s) ran[plan.steps[s].pass] = true;
    Carried c = before;
    for (std::size_t p = 0; p < plan.uses.size(); ++p) if (ran[p]) for (const CarriedUse& u : plan.uses[p]) c.Add(u);
    return c;
}
} // namespace render
