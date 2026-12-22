// SPDX-License-Identifier: GPL-2.0-or-later
// The bloom of one view as a stage the renderer plans and builds itself: the bright pass followed by eleven blur and add steps.
// Header-only and engine-free: no device, no guest memory. The offline case (tests/bloom/bloom_replay.cpp) runs exactly these commands
// against recordings; the live hook takes its commands from the same functions.
//
// What the game does (recordings m4ref1, six intervals; KB gpu_shader_resources, layouts 03ac8394 bright pass, 01f64238 both blurs,
// 1b8c3d4d add filter), all on its async compute context, in this order, once a picture:
//   bright 1bc04615   InputTexture0 (scene colour 320x180, fmt 122), GBufParams (320x180, 37), InputTexture2 (320x180, 122)
//                     -> four one-level views of one 160x90 pyramid B, mips 0..3. BlurConstBuf {Width, Height, MipLevel0, MipLevel1}
//                     (Width, Height read) and BloomParams (a float4 of the game's settings)
//   for m = 3, 2, 1, 0:
//     add 9ec12df2    (m < 3) Y at mip m + 1 and B at mip m -> A mip m
//     blur x 01a5ccff B (m = 3) or A at mip m -> X mip m
//     blur y 4a263042 X at mip m -> Y mip m
// Each blur and add reads its inputs through five-level views and writes one level; its 16-byte BlurConstBuf names the level it
// samples (MipLevel0; the add's second input MipLevel1) and the output level's size. B, X, A and Y are four textures of 160x90 with five
// levels; mip 4 of none of them is written by anybody (light11, m4ref1). Y is the bloom: the game's Post 2 reads it in the NEXT
// recorded interval (tests/m4/post_links.h), so Y has to survive the frame mark untouched until then.
#pragma once
#include <array>
#include <optional>
#include <vector>
#include "frame_passes/work.h"
#include "render_core/frame_plan.h"
#include "render_core/resources.h"

namespace bloom {
using frame_passes::Image;
using frame_passes::u32;
using frame_passes::u64;
inline constexpr u64 Bright = 0x1bc04615, BlurX = 0x01a5ccff, BlurY = 0x4a263042, Add = 0x9ec12df2;

/// The four textures of the chain and the three inputs of the bright pass
enum class Tex : std::uint8_t { None, B, X, A, Y, Scene, Params, Input2 };
inline constexpr std::array<const char*, 8> TexNames{"none", "bright", "blur x", "add", "bloom", "scene", "gbuf params", "input 2"};

/// One dispatch: which program, which level it writes, what it samples at which level, the groups and its 16-byte block
struct Step {
    u64 program{};
    Tex out{};
    u32 out_mip{};        ///< the bright pass: mips 0..3 of `out`, through four views
    std::array<std::pair<Tex, u32>, 3> reads{}; ///< (texture, the level it samples); the bright pass: its three inputs, level 0
    u32 read_count{};
    std::array<u32, 3> groups{};
    std::array<u32, 4> constants{}; ///< BlurConstBuf: Width, Height, MipLevel0, MipLevel1 (the game's: the output level m and m + 1; the add samples
                                    ///< its first input (Y) at MipLevel1 and its second (B) at MipLevel0; the blurs read MipLevel0 only)
};
inline constexpr u32 Steps = 12;

/// One frame's facts, as the renderer finds them (shape and storage of each texture; storage: a backend identity, never a guest address)
struct Facts {
    struct Picture {
        Image shape;
        u32 mips{1};
        u64 storage{};
    };
    std::array<Picture, 8> tex; ///< by Tex
    std::array<u64, 2> brightBytes{}; ///< the bright pass's two blocks (16, 16)
    std::array<u64, 11> blurBytes{};  ///< each blur and add block (16)
};

/// Faults of the table, for the deliberate failures of the offline case
namespace Fault {
enum : u32 {
    AddSameLevel = 1, ///< every add samples Y at its own level m instead of m + 1
    SkipBlurY2 = 2,   ///< the vertical blur of mip 2 is left out
    BlurYFromAdd = 4, ///< the vertical blur of mip 1 samples the add's output instead of the horizontal blur's
};
}

/// The fixed order of the game, built from the size of B's first level (160x90 in the cave)
inline std::array<Step, Steps> Table(u32 width, u32 height, u32 fault = 0) {
    std::array<Step, Steps> s{};
    const auto level = [&](u32 m) { return std::pair{std::max(width >> m, 1u), std::max(height >> m, 1u)}; };
    const auto tiles = [](u32 n, u32 t) { return (n + t - 1) / t; };
    s[0] = {.program = Bright, .out = Tex::B, .out_mip = 0, .reads = {{{Tex::Input2, 0}, {Tex::Scene, 0}, {Tex::Params, 0}}}, .read_count = 3,
            .groups = {tiles(width, 16), tiles(height, 16), 1}, .constants = {width, height, 0, 0}};
    u32 n = 1;
    for (u32 m = 4; m-- > 0;) {
        const auto [w, h] = level(m);
        const std::array<u32, 3> g{tiles(w, 8), tiles(h, 8), 1};
        if (m < 3) {
            const u32 from = (fault & Fault::AddSameLevel) != 0 ? m : m + 1;
            s[n++] = {.program = Add, .out = Tex::A, .out_mip = m, .reads = {{{Tex::Y, from}, {Tex::B, m}}}, .read_count = 2, .groups = g,
                      .constants = {w, h, m, from}};
        }
        s[n++] = {.program = BlurX, .out = Tex::X, .out_mip = m, .reads = {{{m == 3 ? Tex::B : Tex::A, m}}}, .read_count = 1, .groups = g,
                  .constants = {w, h, m, m + 1}};
        s[n++] = {.program = BlurY, .out = Tex::Y, .out_mip = m, .reads = {{{(fault & Fault::BlurYFromAdd) != 0 && m == 1 ? Tex::A : Tex::X, m}}},
                  .read_count = 1, .groups = g, .constants = {w, h, m, m + 1}};
    }
    if ((fault & Fault::SkipBlurY2) != 0) {
        for (auto& step : s) {
            if (step.program == BlurY && step.out_mip == 2) {
                step.program = 0; // (left out: the caller skips a step without a program)
            }
        }
    }
    return s;
}

/// The game's slots of one step, for building the command live (the translated RenderDev_PostFilterDriver 0x01c6ccb0, native_post_effects.cpp
/// PostFilterBody, the bloom block): SRVs in slot order, UAV 0, CB 0 (BlurConstBuf, ours) and for the bright pass CB 1 (BloomParams, the game's
/// 16 bytes at render device + 0x3270). The recordings list images in the program's binding order, which for bright is slots 4, 0, 2. For the add:
/// slot 0 is the bright pyramid (sampled at MipLevel0), slot 1 the bloom (at MipLevel1). Engine fields of the post object P (the driver's
/// `post`): pyramid views B P + 0x118, Y P + 0x180, X P + 0x1e8, A P + 0x250; level views: B P + 0x148 [4], and for the level m written at loop
/// step s (m = 3 - s): A at P + 0x298 - 8 s, X at that - 0x68, Y at that - 0xd0. The bright pass's inputs: slot 0 the colour (device + 0x2e8,
/// else + 0x2e0), slot 2 the env set's + 0x38 -> + 0x48, slot 4 device + 0x4080 (else the colour); slot 3 (device + 0x4060) is set and not read.
struct Slots {
    std::array<Tex, 5> srv{}; ///< by SRV slot (None: nothing the program reads)
    Tex uav{};
    u32 uav_mip{}, uav_count{1};
};
inline Slots SlotsOf(const Step& s) {
    Slots out{.uav = s.out, .uav_mip = s.out_mip};
    if (s.program == Bright) {
        out.srv = {Tex::Scene, Tex::None, Tex::Params, Tex::None, Tex::Input2};
        out.uav_count = 4;
    } else if (s.program == Add) {
        out.srv = {s.reads[1].first, s.reads[0].first}; // (slot 0 the bright pyramid, slot 1 the bloom)
    } else {
        out.srv = {s.reads[0].first};
    }
    return out;
}

/// The stage planned for one frame: the table and the frame planner's verdict on the declared uses
struct Plan {
    std::array<Step, Steps> steps;
    u32 barriers{};
    render::Carried after; ///< what this frame leaves for the next one's plan (Y, read by the next interval's Post 2)
};

/// Declarations: every use names the one level it touches. A five-level view the game binds is declared as the levels the program
/// samples (MipLevel0 / MipLevel1), which the offline case proves (tests/bloom/bloom_replay.cpp: each other level scrambled changes
/// nothing). Declaring the five levels would read mip 4, which nobody writes: the planner refuses that (tests/m4/post.md).
inline std::vector<render::PassDecl> Declare(const std::array<Step, Steps>& steps, const std::array<render::Key, 8>& keys) {
    using render::PassUse;
    using render::Part;
    const auto lvl = [](u32 m) { return Part{.mip = m, .mip_end = m + 1, .layer = 0, .layer_end = 1}; };
    std::vector<render::PassDecl> out;
    for (const Step& s : steps) {
        if (s.program == 0) {
            continue;
        }
        render::PassDecl d{s.program == Bright ? "bloom bright pass" : s.program == Add ? "bloom add" : s.program == BlurX ? "bloom blur x" : "bloom blur y", {}};
        for (u32 i = 0; i < s.read_count; ++i) {
            const auto [t, m] = s.reads[i];
            d.uses.push_back(PassUse{.resource = keys[static_cast<u32>(t)], .stage = render::Stage::Compute, .part = lvl(m)});
        }
        const u32 levels = s.program == Bright ? 4 : 1;
        for (u32 j = 0; j < levels; ++j) {
            d.uses.push_back(PassUse{.resource = keys[static_cast<u32>(s.out)], .stage = render::Stage::Compute, .write = true, .part = lvl(s.out_mip + j)});
        }
        out.push_back(std::move(d));
    }
    return out;
}

/// The stage for one frame, or why not (a static text). Refused: shapes other than the census's, block sizes, a texture with fewer
/// than four levels, two roles that share storage, a target that is an input, and whatever the frame planner refuses (a level read
/// before this frame writes it; the planner knows of no write of mip 4). `before`: what the previous frame's plan left.
/// `wide`: the env set's + 0x2f4 (the driver then runs five levels and another bright-pass program: not this stage's)
inline std::optional<Plan> PlanBloom(const Facts& f, const char*& why, u32 fault = 0, const render::Carried& before = {}, bool wide = false) {
    using namespace render;
    const auto refuse = [&](const char* text) -> std::optional<Plan> { why = text; return {}; };
    if (wide) return refuse("five_levels");
    const auto& t = f.tex;
    const auto pic = [&](Tex x) -> const Facts::Picture& { return t[static_cast<u32>(x)]; };
    const Image base = pic(Tex::B).shape;
    if (!base.width || !base.height || base.format != 122 || base.depth != 1) return refuse("pyramid_shape");
    for (Tex x : {Tex::B, Tex::X, Tex::A, Tex::Y}) {
        if (pic(x).shape != base) return refuse("pyramid_shape");
        if (pic(x).mips != 5) return refuse("pyramid_levels");
    }
    const Image scene = pic(Tex::Scene).shape;
    if (scene.width / 2 != base.width || scene.height / 2 != base.height || scene.format != 122 || scene.depth != 1 || pic(Tex::Scene).mips != 1) return refuse("scene_shape");
    if (pic(Tex::Params).mips != 1 || pic(Tex::Input2).mips != 1 || pic(Tex::Input2).shape != scene || pic(Tex::Params).shape != Image{scene.width, scene.height, 37}) return refuse("input_shape");
    if (f.brightBytes != std::array<u64, 2>{16, 16}) return refuse("block_size");
    for (u64 b : f.blurBytes) if (b != 16) return refuse("block_size");
    // what the stage writes is its own: the four textures distinct, none of them an input
    for (u32 i = 1; i < 8; ++i) {
        if (t[i].storage == 0) return refuse("storage_unknown");
        for (u32 j = 1; j < i; ++j) {
            if (t[i].storage == t[j].storage) return refuse(i <= 4 && j <= 4 ? "targets_share_storage" : "target_is_an_input");
        }
    }
    // Inject negative controls only after planning. No scratch level can
    // satisfy a read on the strength of the preceding frame's contents.
    auto steps = Table(base.width, base.height);
    // First declaring pass numbers for B, X, A and Y, one-based.
    constexpr std::array<u32, 8> first{0, 1, 2, 4, 3, 0, 0, 0};
    ResourceTable table({1, 1, 1});
    std::array<Key, 8> keys{};
    for (u32 i = 1; i < 8; ++i) {
        keys[i] = Key{1, i, 1, Kind::Resource};
        const auto& p = t[i];
        table.Set({keys[i], 1, 1, std::make_shared<Backing>(Backing{p.storage, 0, u64{p.shape.width} * p.shape.height * 8, 1}), first[i] ? Readiness::Pending : Readiness::Ready, first[i], true,
                   Provenance::Fixture, Owner::Borrowed, p.shape.width, p.shape.height, p.shape.format, p.mips, 1});
    }
    const auto passes = Declare(steps, keys);
    const auto plan = PlanFrame(passes, table, {}, before);
    if (!ok(plan)) return refuse("frame_plan_refused");
    const auto& made = std::get<FramePlan>(plan);
    for (u32 i = 0; i < made.steps.size(); ++i) {
        if (made.steps[i].pass != i || made.steps[i].lane != Lane::Graphics) return refuse("frame_plan_order");
    }
    return Plan{fault ? Table(base.width, base.height, fault) : steps, made.barriers, made.after};
}
} // namespace bloom
