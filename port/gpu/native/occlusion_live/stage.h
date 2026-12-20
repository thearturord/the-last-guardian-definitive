// SPDX-License-Identifier: GPL-2.0-or-later
// The occlusion stage as seven commands over named resources: which program, how many groups, which resource in which slot, which target.
// No engine object and no device here: own.cpp gives each name the frame's engine object and issues the commands; the offline case
// (tests/scene_replay/occlusion_live.cpp) gives each name a recording's contents and runs the same table. The table is the game's order of S17a / S17b.
#pragma once
#include <array>
#include <cstdint>
#include <optional>
#include "frame_passes/occlusion.h"

namespace Core::OcclusionOwn {
using u8 = std::uint8_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
/// What a slot holds. Tiles: the tile list (a buffer); Other0..4: the last draw's five other inputs (OcclusionFacts::lighting, in its order)
enum class Role : u8 { None, Depth, HalfDepth, Normals, Table0, Table1, Tiles, Capsules, BlurA, BlurB, Lit, Other0, Other1, Other2, Other3, Other4 };
/// A stage wrong on purpose (the live control and the offline case's spoiled runs): bits
namespace Fault {
constexpr u32 ShortCapsules = 1; ///< the capsule occlusion runs half its groups across
constexpr u32 NoBlurY = 2;       ///< the second blur is left out
constexpr u32 HalfBlurred = 4;   ///< the last draw reads the first blur's output
} // namespace Fault
enum : u32 { HalfDepthDraw, TileCull, Capsules, Screen, BlurX, BlurY, Lighting, Commands };
inline constexpr std::array<const char*, Commands> Names{"half_depth", "tile_cull", "capsules", "screen", "blur_x", "blur_y", "lighting"};
struct Command {
    u32 step{};                   ///< which of the seven
    bool draw{};
    u32 program{};                ///< a dispatch: its program (low half of the hash); a draw: 0 (the pass's pixel shader is own.cpp's)
    std::array<u32, 3> groups{};  ///< a dispatch
    std::array<Role, 9> reads{};  ///< by resource slot from 0 (a draw: of the pixel stage)
    u32 read_count{};
    std::array<Role, 2> writes{}; ///< a dispatch: by unordered access slot from 0
    u32 write_count{};
    Role target{}, depth_target{}; ///< a draw
    bool constants{};             ///< the stage's block in constant slot 2 (a draw: of both stages)
};
struct Stage {
    frame_passes::OcclusionPlan plan;
    std::array<Command, Commands> commands{};
    u32 count{};
};
/// The frame's stage from its facts, or why not (PlanOcclusion's reasons). `fault`: wrong on purpose.
[[nodiscard]] std::optional<Stage> StageFor(const frame_passes::OcclusionFacts& facts, const char*& why, u32 fault = 0);
/// The storage a name stands for in these facts (0: none)
[[nodiscard]] u64 StorageOf(const frame_passes::OcclusionFacts& facts, Role role);
} // namespace Core::OcclusionOwn
