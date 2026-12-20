// SPDX-License-Identifier: GPL-2.0-or-later
#include "occlusion_live/stage.h"

namespace Core::OcclusionOwn {
std::optional<Stage> StageFor(const frame_passes::OcclusionFacts& facts, const char*& why, u32 fault) {
    auto plan = frame_passes::PlanOcclusion(facts, why);
    if (!plan) {
        return {};
    }
    using R = Role;
    Stage s;
    const auto& compute = plan->stage.compute;
    constexpr std::array<u32, 4> program{0xb3400085u, 0x1930bb5eu, 0xa78f138eu, 0x3face583u}; // (tile cull, capsule occlusion, blur x, blur y: the planner's order)
    const auto add = [&](Command c) { s.commands[s.count++] = c; };
    add({.step = HalfDepthDraw, .draw = true, .reads = {R::Depth}, .read_count = 1, .depth_target = R::HalfDepth});
    add({.step = TileCull, .program = program[0], .groups = compute[0].groups, .reads = {R::HalfDepth, R::Normals, R::Table0, R::Table1, R::None}, .read_count = 5,
         .writes = {R::Capsules, R::Tiles}, .write_count = 2, .constants = true});
    add({.step = Capsules, .program = program[1], .groups = compute[1].groups, .reads = {R::HalfDepth, R::Normals, R::Table0, R::Table1, R::Tiles}, .read_count = 5,
         .writes = {R::Capsules, R::None}, .write_count = 2, .constants = true});
    add({.step = Screen, .draw = true, .reads = {R::HalfDepth, R::Normals, R::Capsules, R::Other0, R::Other1, R::Other2, R::Other3, R::None, R::Other4}, .read_count = 9,
         .target = R::BlurA, .constants = true});
    add({.step = BlurX, .program = program[2], .groups = compute[2].groups, .reads = {R::BlurA, R::BlurA}, .read_count = 2, .writes = {R::BlurB}, .write_count = 1});
    add({.step = BlurY, .program = program[3], .groups = compute[3].groups, .reads = {R::BlurB, R::BlurB}, .read_count = 2, .writes = {R::BlurA}, .write_count = 1});
    add({.step = Lighting, .draw = true, .reads = {R::HalfDepth, R::Normals, R::Capsules, R::Other0, R::Other1, R::Other2, R::Other3, R::BlurA, R::Other4}, .read_count = 9,
         .target = R::Lit, .constants = true});
    if ((fault & Fault::ShortCapsules) != 0) {
        s.commands[Capsules].groups[0] /= 2;
    }
    if ((fault & Fault::HalfBlurred) != 0) {
        s.commands[Lighting].reads[7] = R::BlurB;
    }
    if ((fault & Fault::NoBlurY) != 0) {
        s.commands[BlurY] = s.commands[Lighting];
        --s.count;
    }
    if (!facts.occluders) {
        if (fault & Fault::ShortCapsules) {
            why = "missing_fault_target";
            return {};
        }
        // Keep site IDs (and the slot numbers) stable. Only compact the
        // live commands, after applying any test control by site.
        for (u32 i = Screen; i < s.count; ++i) s.commands[i - 2] = s.commands[i];
        s.count -= 2;
    }
    s.plan = std::move(*plan);
    return s;
}

u64 StorageOf(const frame_passes::OcclusionFacts& f, Role role) {
    switch (role) {
    case Role::Depth: return f.depth.storage;
    case Role::HalfDepth: return f.halfDepth.storage;
    case Role::Normals: return f.normals.storage;
    case Role::Table0: return f.tables[0].storage;
    case Role::Table1: return f.tables[1].storage;
    case Role::Tiles: return f.tiles;
    case Role::Capsules: return f.capsules.storage;
    case Role::BlurA: return f.blur[0].storage;
    case Role::BlurB: return f.blur[1].storage;
    case Role::Lit: return f.lit.storage;
    case Role::None: return 0;
    default: {
        const size_t i = static_cast<size_t>(role) - static_cast<size_t>(Role::Other0);
        return i < f.lighting.size() ? f.lighting[i] : 0;
    }
    }
}
} // namespace Core::OcclusionOwn
