// SPDX-License-Identifier: GPL-2.0-or-later
// plan_cases: frames for the planner (the cave's lighting chain, random ones) and a judge that shares no code with it: what is touched as a set of cells, what a barrier does as a
// walk over the recorded steps.
#pragma once
#include <algorithm>
#include <cstdio>
#include <map>
#include <random>
#include <set>
#include <string>
#include "render_core/frame_plan.h"

namespace cases {
using namespace render;
inline constexpr u64 Unit = 256;
struct Thing {
    Key key{};
    std::string name;
    bool image{}, depth{};
    u64 allocation{}, base{}, units{4}; ///< in Unit bytes
    u32 mips{1}, layers{1};
    bool filled{true}; ///< it holds something before the frame
    bool pending{};    ///< not ready: its contents are still to come, from pass `writer` - 1 (0: from outside)
    u32 writer{};
};
struct Case { ///< a frame to be planned
    std::vector<Thing> things;
    std::vector<PassDecl> passes;
    ResourceTable table{FrameStamp{1, 1, 1}};
    Thing& Add(Thing t) {
        t.key = {1, static_cast<u32>(things.size()) + 1, 1, Kind::Resource};
        if (t.allocation == 0) t.allocation = 1000 + t.key.index;
        table.Set({.resource = t.key, .content = t.filled ? 1ull : 0ull, .storage = 1, .lease = std::make_shared<Backing>(Backing{t.allocation, t.base * Unit, t.units * Unit, 1}), .image = t.image, .provenance = t.filled ? Provenance::Fixture : Provenance::Unknown, .mips = t.image ? t.mips : 0, .layers = t.image ? t.layers : 0});
        things.push_back(std::move(t));
        return things.back();
    }
    void Pend(const Key& k, u32 writer) {
        Thing& t = things[k.index - 1];
        t.pending = true, t.writer = writer;
        ResourceState s = *table.Find(k);
        s.ready = Readiness::Pending, s.writer = writer, table.Set(s);
    }
    [[nodiscard]] const Thing& Of(const Key& k) const { return things[k.index - 1]; }
};
/// The cave from the skinning to the picture, as the live traces (two_two4_4c, barr2_20), the capture of the Vulkan commands and the recorded pixels (light1) show it: native
/// plan/native-lighting-and-graph.md. The scene colour is the picture the frame before left, its fog draw the last to write it (19 of 19 frame changes in the commands, 10 of 10 in the
/// pixels: testdata/tick/scene_colour_frames.py, scene_colour_content.py): nothing in a frame fills it. The sky is drawn onto it where no surface is, the lighting leaves
/// 1,188 to 2,432 texels of it alone, and the surfaces drawn after the lighting cover those
enum CaveThing : int { Pose, Atlas, Depth, DepthCopy, Normals, Motion, ColorA, ColorB, Mask, Sky, Lights, Tiles, Args, Fog, Occlusion, Hdr, Final, Scatter, ScatterRest, TileDepths, TileLights, TileProbes, TileMarks };
inline Case Cave(u32 frames = 1) {
    Case f;
    const auto image = [&](const char* n, bool depth = false, bool filled = false, u32 layers = 1) { f.Add({.name = n, .image = true, .depth = depth, .layers = layers, .filled = filled}); };
    const auto buffer = [&](const char* n) { f.Add({.name = n, .filled = false}); };
    buffer("pose"), image("shadow atlas", true, false, 4), image("depth", true), image("depth copy", true), image("normals"), image("motion"), image("colour a"), image("colour b"), image("light mask"), image("sky");
    buffer("light tables"), buffer("tile lists"), buffer("tile arguments"), image("fog volume"), image("occlusion"), image("scene colour", false, true), image("picture"), image("scattered light"), image("the rest of it"), buffer("tile depths"), buffer("tile lights"), buffer("tile probes"), buffer("tile marks");
    const auto k = [&](int i) { return f.things[static_cast<std::size_t>(i)].key; };
    const auto r = [&](int i, Stage s) { return PassUse{k(i), s, false, {}}; };
    const auto w = [&](int i, Stage s) { return PassUse{k(i), s, true, {}}; };
    const auto on = [&](int i, Stage s) { return PassUse{k(i), s, true, {}, true}; }; // (onto what is there)
    using enum Stage;
    const auto sampled = [&](int i) { return PassUse{.resource = k(i), .stage = DepthTarget, .write = true, .keeps = true, .also = Work(Pixel, false)}; }; // (drawn onto and looked at in one)
    const auto slices = [&](u32 from, u32 to, Stage s, bool write) { return PassUse{k(Atlas), s, write, {.layer = from, .layer_end = to}}; };
    const std::vector<PassUse> surface{r(DepthCopy, Compute), r(Normals, Compute), r(ColorA, Compute), r(ColorB, Compute), r(Lights, Compute), on(Hdr, Compute)};
    const auto lit = [&](std::vector<PassUse> more) { more.insert(more.begin(), surface.begin(), surface.end()); return more; };
    const std::vector<PassDecl> one{{"skinning", {w(Pose, Compute)}},
                {"shadow, first light", {r(Pose, Vertex), slices(0, 1, DepthTarget, true)}}, {"shadow, second light", {r(Pose, Vertex), slices(1, 2, DepthTarget, true)}}, {"shadow, the others", {r(Pose, Vertex), slices(2, 4, DepthTarget, true)}},
                {"g-buffer", {r(Pose, Vertex), w(Depth, DepthTarget), w(Normals, ColorTarget), w(Motion, ColorTarget), w(ColorA, ColorTarget), w(ColorB, ColorTarget)}},
                {"depth copy", {r(Depth, Copy), w(DepthCopy, Copy)}},
                {"depth of blended surfaces", {r(Pose, Vertex), on(Depth, DepthTarget)}},
                {"light mask", {slices(0, 2, Pixel, false), sampled(Depth), w(Mask, ColorTarget)}}, // (its volumes count in the stencil of the depth it looks at: the drawn one, not the copy)
                {"sky picture", {w(Sky, Compute)}},
                {"sky", {r(Sky, Pixel), r(Depth, DepthTarget), on(Hdr, ColorTarget), on(Normals, ColorTarget), on(Motion, ColorTarget)}},
                {"mark class 8", {r(Pose, Vertex), on(Depth, DepthTarget)}},
                {"fill class 8", {r(Depth, DepthTarget), on(ColorA, ColorTarget), on(ColorB, ColorTarget)}},
                {"light tables", {w(Lights, Compute)}},
                {"tiles, clear", {w(Args, Compute)}},
                {"tiles, depth and kind", {r(DepthCopy, Compute), r(ColorB, Compute), r(Depth, Compute), on(Args, Compute), w(Tiles, Compute), w(TileDepths, Compute)}},
                {"tiles, lists", {r(TileDepths, Compute), r(Lights, Compute), w(TileLights, Compute), w(TileProbes, Compute), w(TileMarks, Compute)}},
                {.name = "fog volume", .uses = {slices(0, 4, Compute, false), w(Fog, Compute)}, .beside = true},
                {"deferred, first", lit({r(Mask, Compute), r(Tiles, Compute), r(TileLights, Compute), r(Args, Indirect)})},
                {"deferred, second", lit({r(Mask, Compute), r(Tiles, Compute), r(TileLights, Compute), r(Args, Indirect)})},
                {"deferred, ambient", lit({r(TileProbes, Compute)})}, // (neither the mask nor the lists of tiles: 12 of 12 frames)
                {"occlusion", {r(DepthCopy, Compute), w(Occlusion, Compute)}},
                {"forward", {r(Pose, Vertex), on(DepthCopy, DepthTarget), r(Mask, Pixel), r(Occlusion, Pixel), on(Hdr, ColorTarget), on(Normals, ColorTarget), on(Motion, ColorTarget), on(ColorA, ColorTarget), on(ColorB, ColorTarget)}}, // (onto the surfaces too)
                {"scattering, taken apart", {r(DepthCopy, Pixel), r(Depth, Pixel), r(Hdr, Pixel), w(Scatter, ColorTarget), w(ScatterRest, ColorTarget)}}, // (light under the skin: spread, and put back)
                {"light mask, again", {slices(0, 2, Pixel, false), sampled(Depth), w(Mask, ColorTarget)}}, // (cleared and drawn anew into the same image, for the skin alone: nobody else reads it)
                {"forward, skin", {r(Pose, Vertex), sampled(Depth), r(Mask, Pixel), on(Scatter, ColorTarget), on(Normals, ColorTarget), on(ColorA, ColorTarget), on(ColorB, ColorTarget)}},
                {"scattering, put back", {r(Normals, Pixel), r(DepthCopy, Pixel), r(Scatter, Pixel), r(ScatterRest, Pixel), r(Depth, DepthTarget), on(Hdr, ColorTarget)}},
                {"fog on it", {r(DepthCopy, Pixel), r(Fog, Pixel), on(Hdr, ColorTarget)}},
                {"post", {r(Hdr, Compute), w(Final, Compute)}}};
    for (u32 i = 0; i < frames; ++i) f.passes.insert(f.passes.end(), one.begin(), one.end());
    return f;
}
/// The memory of a use, piece by piece: mip and layer of an image, unit of an allocation
inline std::set<std::pair<u64, u64>> Cells(const Case& f, const PassUse& u) {
    std::set<std::pair<u64, u64>> c;
    const Thing& t = f.Of(u.resource);
    if (t.image) { for (u32 m = u.part.mip; m < std::min(u.part.mip_end, t.mips); ++m) for (u32 l = u.part.layer; l < std::min(u.part.layer_end, t.layers); ++l) c.insert({t.key.index, m * 16 + l}); }
    else for (u64 b = u.part.begin / Unit; b < std::min((std::min(u.part.end, 64 * Unit) + Unit - 1) / Unit, t.units); ++b) c.insert({1000000 + t.allocation, t.base + b});
    return c;
}
/// Two uses meet, cell by cell
inline bool Meet(const Case& f, const PassUse& a, const PassUse& b) {
    const Thing &s = f.Of(a.resource), &t = f.Of(b.resource);
    if (s.key == t.key && s.image) {
        for (u32 m = 0; m < s.mips; ++m) for (u32 l = 0; l < s.layers; ++l) {
            const auto in = [&](const Part& p) { return m >= p.mip && m < p.mip_end && l >= p.layer && l < p.layer_end; };
            if (in(a.part) && in(b.part)) return true;
        }
        return false;
    }
    if (s.allocation != t.allocation) return false;
    for (u64 u = 0; u < 64; ++u) {
        const auto in = [&](const Thing& x, const Part& p) { return u >= x.base && u < x.base + x.units && (x.image || ((u - x.base) * Unit < p.end && (u - x.base + 1) * Unit > p.begin)); };
        if (in(s, a.part) && in(t, b.part)) return true;
    }
    return false;
}
struct Wild {
    bool plain{};        ///< whole buffers, no shared memory, no unknown pass: what any planner can be told
    u32 passes{20};
    bool both{};         ///< depth targets that are looked at while they are written (PassUse::also)
    bool loose{};        ///< reads of anything, images in shared memory too: many of them are to be refused
};
/// A frame nobody thought of. Always a legal one: no read of nothing, no pass against itself
inline Case Random(u32 seed, const Wild& o = {}) {
    std::mt19937 rng{seed};
    const auto roll = [&](u32 n) { return static_cast<u32>(rng() % n); };
    Case f;
    for (u32 i = 0, n = 4 + roll(10); i < n; ++i) {
        Thing t{.name = "r" + std::to_string(i), .filled = roll(3) != 0};
        t.image = roll(2) == 0;
        if (t.image) t.depth = roll(3) == 0, t.mips = t.depth ? 1 : 1 + roll(3), t.layers = 1 + roll(3);
        else if (!o.plain && roll(3) == 0) t.allocation = 7, t.base = roll(6), t.units = 1 + roll(5); // (windows over one piece of memory)
        if (o.loose && t.image && roll(3) == 0) t.allocation = 7, t.base = roll(6), t.units = 1 + roll(5);
        f.Add(std::move(t));
    }
    const u32 n = 3 + roll(o.passes);
    std::set<std::pair<u64, u64>> made; // cells written in this frame
    const auto cells = [&](const PassUse& u) { return Cells(f, u); };
    for (u32 p = 0; p < n; ++p) {
        PassDecl d{.name = "p" + std::to_string(p)};
        if (!o.plain && roll(16) == 0) { d.unknown = true, f.passes.push_back(std::move(d)); continue; }
        const bool compute = roll(2) == 0;
        d.beside = compute && roll(2) == 0;
        std::set<std::pair<u64, u64>> read, written;
        for (u32 k = 0, m = 1 + roll(5); k < m; ++k) {
            const Thing& t = f.things[roll(static_cast<u32>(f.things.size()))];
            PassUse u{.resource = t.key, .write = roll(5) < 2};
            u.keeps = u.write && roll(4) == 0;
            if (t.image) {
                if (!compute && u.write) u.stage = t.depth ? Stage::DepthTarget : Stage::ColorTarget;
                else u.stage = compute ? Stage::Compute : t.depth && roll(2) == 0 ? Stage::DepthTarget : Stage::Pixel;
                if (t.depth && compute) u.write = false;
                if (roll(2) == 0 || u.stage == Stage::DepthTarget || u.stage == Stage::ColorTarget) u.part.mip = roll(t.mips), u.part.mip_end = u.part.mip + 1, u.part.layer = roll(t.layers), u.part.layer_end = u.part.layer + 1;
                else u.part.mip_end = t.mips, u.part.layer_end = t.layers;
            } else {
                static constexpr Stage Reads[]{Stage::Vertex, Stage::Index, Stage::Indirect, Stage::Pixel};
                if (!compute && u.write) continue;
                u.stage = compute ? (!u.write && roll(4) == 0 ? Stage::Indirect : Stage::Compute) : Reads[roll(4)];
                u.part = {0, t.units * Unit};
                if (!o.plain && roll(2) == 0) u.part.begin = roll(static_cast<u32>(t.units)) * Unit, u.part.end = u.part.begin + (1 + roll(static_cast<u32>(t.units - u.part.begin / Unit))) * Unit;
            }
            if (o.both && u.write && u.stage == Stage::DepthTarget && (seed + 7 * p + k) % 2 == 0) u.keeps = true, u.also = Work(Stage::Pixel, false);
            const auto c = cells(u);
            const auto any = [&](const std::set<std::pair<u64, u64>>& s) { return std::any_of(c.begin(), c.end(), [&](const auto& x) { return s.contains(x); }); };
            if (any(written) || (u.write && any(read)) || (!o.loose && (!u.write || u.keeps) && !t.filled && !std::all_of(c.begin(), c.end(), [&](const auto& x) { return made.contains(x); }))) continue;
            if (o.loose && std::any_of(d.uses.begin(), d.uses.end(), [&](const PassUse& x) { return (x.write || u.write) && Meet(f, x, u); })) continue;
            (u.write ? written : read).insert(c.begin(), c.end());
            d.uses.push_back(u);
        }
        if (d.uses.empty()) continue;
        for (const PassUse& u : d.uses) if (u.write && !u.keeps) { const auto c = cells(u); made.insert(c.begin(), c.end()); }
        f.passes.push_back(std::move(d));
    }
    return f;
}

/// Every read finds contents, forward through the frame, name by name: which mips and layers of each image, which units of each buffer hold something
inline bool Contents(const Case& f) {
    // what somebody else is still writing: nobody may come near it, and a pass that does not say where it goes might
    for (const Thing& t : f.things) {
        if (!t.pending) continue;
        bool here = false;
        if (t.writer != 0 && t.writer <= f.passes.size()) for (const PassUse& u : f.passes[t.writer - 1].uses) here = here || (u.resource == t.key && u.write);
        if (here) continue;
        for (const PassDecl& p : f.passes) {
            if (p.unknown) return false;
            for (const PassUse& u : p.uses) if (u.resource == t.key || Meet(f, u, PassUse{.resource = t.key})) return false;
        }
    }
    std::vector<std::set<u64>> holds(f.things.size());
    const auto all = [](const Thing& t) { std::set<u64> c; if (t.image) { for (u32 m = 0; m < t.mips; ++m) for (u32 l = 0; l < t.layers; ++l) c.insert(m * 16 + l); } else for (u64 b = 0; b < t.units; ++b) c.insert(b); return c; };
    const auto of = [&](const PassUse& u) { std::set<u64> c; const Thing& t = f.Of(u.resource); for (const auto& x : Cells(f, u)) c.insert(t.image ? x.second : x.second - t.base); return c; };
    for (std::size_t i = 0; i < f.things.size(); ++i) if (f.things[i].filled && !f.things[i].pending) holds[i] = all(f.things[i]);
    for (const PassDecl& p : f.passes) {
        for (const PassUse& u : p.uses) if (!u.write || u.keeps) for (const u64 c : of(u)) if (!holds[u.resource.index - 1].contains(c)) return false;
        for (const PassUse& u : p.uses) if (u.write) {
            const Thing& t = f.Of(u.resource);
            const auto cells = of(u);
            if (!u.keeps) holds[u.resource.index - 1].insert(cells.begin(), cells.end());
            for (std::size_t i = 0; i < f.things.size(); ++i) {
                const Thing& o = f.things[i];
                if (o.key == t.key || o.allocation != t.allocation || o.base >= t.base + t.units || t.base >= o.base + o.units) continue;
                if (t.image) { if (o.image) holds[i].clear(); else for (u64 b = t.base; b < t.base + t.units; ++b) if (b >= o.base) holds[i].erase(b - o.base); }
                else for (const u64 c : cells) if (const u64 at = c + t.base; at >= o.base && at < o.base + o.units) { if (o.image) holds[i].clear(); else if (!u.keeps) holds[i].insert(at - o.base); }
            }
        }
    }
    return true;
}
/// What two parts of a thing share, no further than the thing goes
inline Part Both(const Case& f, const Key& k, const Part& a, const Part& b) {
    const Thing& t = f.Of(k);
    Part x{std::max(a.begin, b.begin), std::min(a.end, b.end), std::max(a.mip, b.mip), std::min(a.mip_end, b.mip_end), std::max(a.layer, b.layer), std::min(a.layer_end, b.layer_end)};
    if (t.image) x.begin = 0, x.end = ~0ull, x.mip_end = std::min(x.mip_end, t.mips), x.layer_end = std::min(x.layer_end, t.layers);
    else x.end = std::min(x.end, t.units * Unit);
    return x;
}
/// Walks the plan as the device would. Empty: every pair that has to be ordered is, and every write is visible where it is used
/// `known`: per step, the last step of each queue the device was done with when it went out: no read of those has to be waited for
inline std::string Judge(const Case& f, const FramePlan& plan, const std::vector<std::array<u32, 2>>* known = nullptr) {
    const auto stages = [](WorkMask m) { return (m | m >> 1) & 0x55555555u; };
    struct Seen { bool image; Key key; Part part; WorkMask to; };
    struct Done {
        u32 step, pass;
        const PassUse* use; ///< nothing: an unknown pass
        WorkMask work;
        std::array<WorkMask, 2> chain{}; ///< per queue: the stages of later work that come after it
        std::array<WorkMask, 2> chain_own{}; ///< the same through barriers for this resource or for all memory: the way its contents may take
        std::array<u32, 2> since{~0u, ~0u};
        bool flushed{};                  ///< its writes left the caches, all of them
        std::vector<std::pair<Key, Part>> flushed_parts; ///< or these
        std::vector<Seen> seen[2];
    };
    std::vector<Done> done;
    std::vector<int> count(f.passes.size());
    for (u32 s = 0; s < plan.steps.size(); ++s) {
        const PlanStep& step = plan.steps[s];
        const std::size_t here = static_cast<std::size_t>(step.lane), there = 1 - here;
        if (step.pass >= f.passes.size() || ++count[step.pass] != 1) return "a pass twice, or one that is not there";
        for (const u32 w : step.waits) {
            if (w >= s || plan.steps[w].lane == step.lane || !plan.steps[w].signals) return "a wait for nothing";
            for (Done& d : done) if (d.since[there] <= w) {
                d.chain[here] = d.chain_own[here] = stages(AllWork), d.since[here] = std::min(d.since[here], s), d.flushed = true;
                d.seen[here].push_back({false, {}, {}, AllWork});
            }
        }
        struct Add { Done* to; const PlannedBarrier* b; bool flush, shows; };
        std::vector<Add> add; // (one batch: no barrier of it sees another)
        for (const PlannedBarrier& b : step.before) for (Done& d : done) {
            const bool own = plan.steps[d.step].lane == step.lane && (stages(d.work) & stages(b.from)) != 0;
            if (own || (d.chain[here] & stages(b.from)) != 0) add.push_back({&d, &b, own && (d.work & b.from & AllWrites) != 0, own || (d.chain_own[here] & stages(b.from)) != 0});
        }
        for (const Add& a : add) {
            const bool named = a.b->resource.valid(), its = a.shows && (a.b->from & AllWrites) != 0 && (!named || (a.to->use != nullptr && a.to->use->resource == a.b->resource)); // (an undeclared pass may have written under any name)
            // (a barrier that only orders is not counted on to show anything, though Vulkan would let it)
            a.to->chain[here] |= stages(a.b->to);
            if (a.shows && (!named || (a.to->use != nullptr && a.to->use->resource == a.b->resource))) a.to->chain_own[here] |= stages(a.b->to);
            // (what left the caches before is shown by any later barrier over it: how a blend's untouched texels reach the next reader)
            if (its && (a.flush || a.to->flushed)) a.to->seen[here].push_back({named, a.b->resource, a.b->part, a.b->to});
            else if (its) for (const auto& x : a.to->flushed_parts) if (!named || (x.first == a.b->resource && x.second.Meets(a.b->part))) a.to->seen[here].push_back({true, x.first, named ? Both(f, x.first, x.second, a.b->part) : x.second, a.b->to});
            if (!named && a.flush) a.to->flushed = true;
            if (named && its && a.flush) a.to->flushed_parts.push_back({a.b->resource, a.b->part});
        }
        const PassDecl& p = f.passes[step.pass];
        std::vector<const PassUse*> uses;
        if (p.unknown) uses.push_back(nullptr);
        else for (const PassUse& u : p.uses) uses.push_back(&u);
        for (const PassUse* u : uses) {
            const WorkMask work = u != nullptr ? Work(u->stage, u->write) | (u->keeps ? Work(u->stage, false) : 0) | u->also : AllWork;
            for (const Done& d : done) {
                if (d.pass == step.pass || !((work | d.work) & AllWrites) || (u != nullptr && d.use != nullptr && !Meet(f, *u, *d.use))) continue;
                if (d.pass > step.pass) return f.passes[step.pass].name + " runs after " + f.passes[d.pass].name + ", which was declared later";
                const std::string who = p.name + " after " + f.passes[d.pass].name + (u != nullptr ? " on " + f.Of(u->resource).name : "");
                const std::size_t its_lane = static_cast<std::size_t>(plan.steps[d.step].lane);
                const bool over = known != nullptr && (*known)[s][its_lane] != ~0u && (*known)[s][its_lane] >= d.step;
                if (!(over && (d.work & AllWrites) == 0) && (stages(work) & ~d.chain[here]) != 0) return who + ": no order";
                if ((d.work & AllWrites) == 0) continue;
                if (u == nullptr && d.use == nullptr) {
                    WorkMask sees = 0;
                    for (const Seen& x : d.seen[here]) if (!x.image) sees |= x.to;
                    if ((work & ~sees) != 0) return who + ": the write is not visible";
                    continue;
                }
                // cell by cell: what was written again since needs an order only, nobody sees it
                const PassUse& one = u != nullptr ? *u : *d.use;
                std::set<std::pair<u64, u64>> both = Cells(f, one);
                if (u != nullptr && d.use != nullptr) { const auto b = Cells(f, *d.use); std::erase_if(both, [&](const auto& x) { return !b.contains(x); }); }
                for (u32 k = d.pass + 1; k < step.pass; ++k) for (const PassUse& w : f.passes[k].uses) if (w.write && !w.keeps) for (const auto& x : Cells(f, w)) both.erase(x);
                for (const auto& cell : both) {
                    WorkMask sees = 0; // (kind by kind: two barriers may each bring one)
                    for (const Seen& x : d.seen[here]) {
                        if (x.image && !(x.key == one.resource)) continue;
                        if (!x.image || Cells(f, {.resource = x.key, .part = x.part}).contains(cell)) sees |= x.to;
                    }
                    if ((work & ~sees) != 0) return who + ": the write is not visible";
                }
            }
        }
        for (const PassUse* u : uses) {
            Done d{s, step.pass, u, u != nullptr ? Work(u->stage, u->write) | (u->keeps ? Work(u->stage, false) : 0) : AllWork};
            d.since[here] = s;
            done.push_back(std::move(d));
            if (u != nullptr && u->also != 0) { // (the looking is work of its own: whoever writes next has to come after it as well)
                Done look{s, step.pass, u, u->also};
                look.since[here] = s;
                done.push_back(std::move(look));
            }
        }
    }
    for (const int c : count) if (c != 1) return "a pass is missing";
    return {};
}
/// Which pass has to come after which, straight from the cells: [later][earlier]
inline std::vector<std::vector<bool>> Must(const Case& f, bool closed) {
    const std::size_t n = f.passes.size();
    std::vector<std::vector<bool>> m(n, std::vector<bool>(n));
    for (std::size_t j = 0; j < n; ++j) for (std::size_t i = 0; i < j; ++i) {
        bool hit = f.passes[i].unknown || f.passes[j].unknown;
        for (const PassUse& a : f.passes[j].uses) for (const PassUse& b : f.passes[i].uses) hit = hit || ((a.write || b.write) && Meet(f, a, b));
        m[j][i] = hit;
    }
    if (closed) for (std::size_t j = 0; j < n; ++j) for (std::size_t i = j; i-- > 0;) if (m[j][i]) for (std::size_t k = 0; k < i; ++k) if (m[i][k]) m[j][k] = true;
    return m;
}
inline void Print(const Case& f, const FramePlan& p) {
    for (const PlanStep& s : p.steps) {
        std::printf("  %s level %u  %-22s", s.lane == Lane::Compute ? "queue 2" : "queue 1", s.level, f.passes[s.pass].name.c_str());
        for (const u32 w : s.waits) std::printf(" waits for '%s'", f.passes[p.steps[w].pass].name.c_str());
        if (!s.before.empty()) std::printf(" %zu barriers:", s.before.size());
        for (const PlannedBarrier& b : s.before) {
            std::printf(" [%s", b.resource.valid() ? f.Of(b.resource).name.c_str() : "all memory");
            for (const bool to : {false, true}) {
                std::printf(to ? " ->" : "");
                for (u32 i = 0; i < 16; ++i) if (((to ? b.to : b.from) >> i & 1) != 0) std::printf(" %s%s", StageName(static_cast<Stage>(i / 2)), i % 2 != 0 ? "*" : "");
            }
            std::printf("]");
        }
        std::puts("");
    }
}
/// The frame cut into several, planned one after the other, each knowing only what the last plan handed on, and joined again: a judge of the whole has to find nothing missing
struct Seams { u64 frames, handed, most; };
inline FramePlan Joined(const Case& f, const std::vector<std::size_t>& cut, const PlanRules& rules, bool hand_over, std::string& no, bool finished = false, Seams* seams = nullptr) {
    FramePlan whole;
    Carried left;
    std::map<std::pair<u64, Lane>, u32> last; // frame, queue -> the last step of it
    std::array<u32, 2> waited{~0u, ~0u}; // per queue, the last step of the other one it waited for
    std::size_t from = 0;
    for (std::size_t k = 0; k <= cut.size(); ++k) {
        const std::size_t to = k < cut.size() ? cut[k] : f.passes.size();
        ResourceTable t = f.table;
        t.Restamp({1, k + 1, 1});
        for (const Thing& x : f.things) if (k != 0) { auto s = *t.Find(x.key); s.content = 1, s.provenance = Provenance::PassOutput, t.Set(s); } // (what earlier frames made is published to the later ones)
        const auto made = PlanFrame(std::span{f.passes}.subspan(from, to - from), t, rules, hand_over ? left : Carried{});
        if (!ok(made)) { no = std::get<Refusal>(made).detail; return whole; }
        const FramePlan& p = std::get<FramePlan>(made);
        const u32 base = static_cast<u32>(whole.steps.size());
        for (PlanStep s : p.steps) {
            s.pass += static_cast<u32>(from), whole.barriers += static_cast<u32>(s.before.size());
            for (u32& w : s.waits) w += base;
            if (s.waits_frame != 0) { // all of that frame on the other queue, or of the last one before it that had work there
                u32 w = ~0u;
                for (const auto& [at, step] : last) if (at.first <= s.waits_frame && at.second != s.lane) w = step;
                if (w == ~0u) { no = "a wait for a frame that did nothing there"; return whole; }
                s.waits.push_back(w);
            }
            u32& had = waited[static_cast<std::size_t>(s.lane)];
            std::erase_if(s.waits, [&](u32 w) { return had != ~0u && had >= w; }); // (waited for already)
            for (const u32 w : s.waits) had = w, ++whole.cuts;
            whole.steps.push_back(std::move(s));
        }
        for (u32 s = base; s < whole.steps.size(); ++s) whole.steps[s].signals = false;
        for (const PlanStep& s : whole.steps) for (const u32 w : s.waits) whole.steps[w].signals = true;
        for (u32 s = base; s < whole.steps.size(); ++s) last[{k + 1, whole.steps[s].lane}] = s;
        left = p.after;
        if (finished) left.Finished(Lane::Graphics, k), left.Finished(Lane::Compute, k); // (the device is one frame behind)
        if (seams != nullptr) seams->most = std::max<u64>(seams->most, left.uses.size()), seams->handed += left.uses.size(), ++seams->frames;
        from = to;
    }
    return whole;
}
} // namespace cases
