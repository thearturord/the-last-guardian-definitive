// SPDX-License-Identifier: GPL-2.0-or-later
// Three compute families of the cave declared as stages for the frame planner (render_core/frame_plan.h), from their lifetimes in the
// light11 capture (tests/m4/compute_extra/compute_lifetime.py; native plan/opus-m4-compute.md):
//   vertex clusters  c47e2cf0 simulation -> cda6fb39 animation -> 54b67dbe apply, all in one frame; the applied vertices go to draws.
//                    Nothing of the frame before is read: every stage output is written anew before it is read.
//   fur              ee29a0b1 update: reads the instance state the update of the frame before wrote, writes the other one of a pair
//                    (each is written every second frame), and the instances the fur's indirect draws read; the fur cull (a3c4525b,
//                    work.h) reads the new state in the same frame.
//   grass            1d99a308 update: the same pattern, its pair read by the instance cull (eb218825, work.h) in the same frame.
// Roles are keys; storage and sizes are the caller's. Header-only, no device.
#pragma once
#include <memory>
#include <string>
#include <vector>
#include "render_core/frame_plan.h"
#include "render_core/resources.h"

namespace compute_extra::stages {
using u32 = std::uint32_t;
using u64 = std::uint64_t;
struct Role {
    const char* name;
    bool history{};  ///< published by an earlier frame: the stage reads it before writing anything of it
    bool external{}; ///< made or used outside the stage (its readiness is the caller's; this stage never writes it)
};
struct Use { u32 role; bool write{}; };
struct Step { u32 program; const char* name; std::vector<Use> uses; };
struct Chain { const char* name; std::vector<Role> roles; std::vector<Step> steps; };

/// One frame of a stage. `frame` picks the halves of a history pair (frame f reads pair[(f + 1) % 2], writes pair[f % 2]).
inline Chain VertexClusters() {
    return {"vertex clusters",
            {{"cluster constants", false, true}, {"cluster pool", false, true}, {"cluster state"}, {"animated clusters"}, {"applied vertices"}},
            {{0xc47e2cf0, "simulation", {{0}, {1}, {2, true}}},
             {0xcda6fb39, "animation", {{0}, {2}, {3, true}}},
             {0x54b67dbe, "apply", {{0}, {1}, {2}, {3}, {4, true}}}}};
}
inline Chain Fur(u64 frame) {
    const u32 read = 3 + u32((frame + 1) % 2), write = 3 + u32(frame % 2);
    return {"fur",
            {{"fur constants", false, true}, {"skinned vertices", false, true}, {"wetness", false, true}, {"fur state A", true}, {"fur state B", true},
             {"fur instances"}},
            {{0xee29a0b1, "update", {{0}, {1}, {2}, {read}, {write, true}, {5, true}}}}};
}
inline Chain Grass(u64 frame) {
    const u32 read = 2 + u32((frame + 1) % 2), write = 2 + u32(frame % 2);
    return {"grass",
            {{"grass constants", false, true}, {"grass tables", false, true}, {"grass state A", true}, {"grass state B", true}, {"grass instances"}},
            {{0x1d99a308, "update", {{0}, {1}, {read}, {write, true}, {4, true}}}}};
}

/// The declarations of a stage in a given order of its steps (the game's: 0, 1, 2 ...), keys {1, base + role, 1}
inline std::vector<render::PassDecl> Declare(const Chain& s, const std::vector<u32>& order, u32 base) {
    std::vector<render::PassDecl> out;
    for (u32 i : order) {
        render::PassDecl d{std::string(s.name) + " " + s.steps[i].name, {}};
        for (const Use& u : s.steps[i].uses) d.uses.push_back({.resource = render::Key{1, base + u.role, 1, render::Kind::Resource}, .stage = render::Stage::Compute, .write = u.write});
        out.push_back(std::move(d));
    }
    return out;
}
/// The frame's table for the stage: external and history roles published (Ready); the stage's own roles not yet (Pending, their
/// writer the first declared pass that writes them). `unpublished`: a history role the caller says was not published (a control).
inline render::ResourceTable TableFor(const Chain& s, const std::vector<u32>& order, u32 base, u64 frame, int unpublished = -1) {
    using namespace render;
    ResourceTable t({1, frame + 1, 1});
    for (u32 r = 0; r < s.roles.size(); ++r) {
        u32 writer = 0;
        for (u32 p = 0; p < order.size() && writer == 0; ++p)
            for (const Use& u : s.steps[order[p]].uses) if (u.role == r && u.write) writer = p + 1;
        const bool ready = (s.roles[r].external || s.roles[r].history) && int(r) != unpublished;
        t.Set({Key{1, base + r, 1, Kind::Resource}, 1, 1, std::make_shared<Backing>(Backing{base + r, 0, 4096, 1}), ready ? Readiness::Ready : Readiness::Pending,
               ready ? 0u : writer, false, Provenance::Fixture, Owner::Borrowed, 0, 0, 0, 1, 1});
    }
    return t;
}
} // namespace compute_extra::stages
