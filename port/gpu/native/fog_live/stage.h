// SPDX-License-Identifier: GPL-2.0-or-later
// The fog stage as three commands over named resources: which program, how many groups, which resource in which slot. Pure:
// no engine, no device. The running game's path (own.cpp) and the offline replay (tests/scene_replay/fog_live.cpp) both take
// their commands from StageFor, so what is proved offline is the table the game runs with.
#pragma once
#include <array>
#include <cstdint>
#include <optional>
#include "frame_passes/fog.h"

namespace Core::FogOwn {
using u8 = std::uint8_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
/// What a slot holds
enum class Role : u8 { None, Shaft0, Shaft1, Shaft2, Shaft3, Shadow0, Shadow1, Shadow2, Shadow3, Spots, Gobos, Unread, History, Volume, Depth, Raster, Aberrated };
/// Faults of the table, for the deliberate failures of the replay gate and of the live check's controls
namespace Fault {
enum : u32 {
    ShortVolume = 1,    ///< the volume's groups in y halved: part of the volume is not written
    SwappedShadows = 2, ///< the volume reads shadow maps 3 and 4 in each other's slots
    OldVolume = 4,      ///< the rasterize lays the previous frame's volume over the depth
};
}
enum : u32 { VolumeStep, Rasterize, Aberration, Commands };
inline constexpr std::array<const char*, Commands> Names{"volume", "rasterize", "aberration"};
inline constexpr std::array<u32, Commands> Programs{0x572b61b9u, 0x8bcef68bu, 0x8d146043u};
/// The constant blocks of the async context a command reads (bits of Command::blocks), by slot: 0 view (688), 6 lights (192),
/// 7 post (608), 12 the volume constants (16)
namespace Block {
enum : u32 { View = 1u << 0, Lights = 1u << 6, Post = 1u << 7, Constants = 1u << 12 };
}
struct Command {
    u32 step{};
    u32 program{};
    std::array<u32, 3> groups{};
    std::array<Role, 12> srvs{}; ///< SRV slots 0..11 as the game sets them (a slot the program does not read is set as the game sets it)
    u32 srv_count{};
    Role uav{};                  ///< UAV 0
    u32 blocks{};                ///< the blocks the program reads (Block)
};
struct Stage {
    frame_passes::FogPlan plan;
    std::array<Command, Commands> commands;
    u32 count{};
};
/// The frame's stage, or why not (a static text). `fault` (Fault) makes it wrong on purpose, after planning.
std::optional<Stage> StageFor(const frame_passes::FogFacts& f, const char*& why, u32 fault = 0);
/// The storage a role stands for in the frame's facts (0: none)
u64 StorageOf(const frame_passes::FogFacts& f, Role role);
/// Whether the program reads SRV `srv_slot` (the game's reflection; the game sets some slots it does not read)
bool Reads(u32 program, u32 srv_slot);
} // namespace Core::FogOwn
