// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
namespace render {
/// Kill experiment only (/test_delay?empty_gpu=N, live; 0 = off): the CPU does everything it does for a draw or a dispatch and only the last command is left out.
/// Bit 0: draws (not those inside an occlusion query, whose answer decides what the CPU does next). Bit 1: dispatches (not the physics queries the game reads
/// back). Bit 2: the game does not wait for the physics queries: an answer that is late is lost and gameplay is wrong. Bit 3: the sound mixer is not run
/// (the buffers keep what they held, the output thread keeps its pace). Bit 4: vkb:Recorder sleeps at once on an empty queue (correct, only the waiting differs). Bit 5: the game worker
/// that watches parked jobs sleeps 50 us between looks instead of 32 pauses (correct, a parked job can start that much later). Bit 6: SceneDraw does not wait for the shadow plans' yes or no (a refused plan: no shadow of that light in that frame;
/// the pass itself still waits for its plan). Bit 7: the same for the geometry plan (a refused plan: missing geometry). Bit 8: a texture the
/// game reads back is the newest copy the GPU has finished, without a wait (up to a frame or two older). Bit 9: the render
/// thread does not skin the characters for the picture (they stand still in it; the physics' own skinning stays), for which the game's ComputeFrame task waits. Bit 10: the
/// physics world gets a step of no time and leaves by the game's own way out for that (nothing in it moves). Bit 11: only the first of its two rounds runs
/// (needs TLG_HAVOK_PROBE=1; the world moves half the time). Clears, copies and barriers stay. The picture is wrong.
inline std::atomic<std::uint64_t> empty_gpu{0};
/// Bit 12: no instance groups (the creature's feathers, plants) in our spotlight passes; bit 13: none in our camera passes
[[nodiscard]] inline bool NoGroups(bool light) {
    return (empty_gpu.load(std::memory_order_relaxed) & (light ? 4096u : 8192u)) != 0;
}
[[nodiscard]] inline bool NoDraws(bool in_query = false) {
    return (empty_gpu.load(std::memory_order_relaxed) & 1) != 0 && !in_query;
}
[[nodiscard]] inline bool NoDispatches(std::uint64_t program = 0) {
    constexpr std::array<std::uint64_t, 6> physics{0xe15f3156, 0x9369a7f3, 0x950403da, 0xb664417a, 0xb5a91460, 0xbdcd8c92}; // (skip_keep's own list)
    return (empty_gpu.load(std::memory_order_relaxed) & 2) != 0 && std::ranges::find(physics, program) == physics.end();
}
[[nodiscard]] inline bool NoQueryWait() {
    return (empty_gpu.load(std::memory_order_relaxed) & 4) != 0;
}
[[nodiscard]] inline bool NoSoundMix() {
    return (empty_gpu.load(std::memory_order_relaxed) & 8) != 0;
}
[[nodiscard]] inline bool NoShadowPlanWait() {
    return (empty_gpu.load(std::memory_order_relaxed) & 64) != 0;
}
[[nodiscard]] inline bool NoGeometryPlanWait() {
    return (empty_gpu.load(std::memory_order_relaxed) & 128) != 0;
}
[[nodiscard]] inline bool NoReadbackWait() {
    return (empty_gpu.load(std::memory_order_relaxed) & 256) != 0;
}
[[nodiscard]] inline bool NoPictureSkin() {
    return (empty_gpu.load(std::memory_order_relaxed) & 512) != 0;
}
[[nodiscard]] inline bool NoWorldStep() {
    return (empty_gpu.load(std::memory_order_relaxed) & 1024) != 0;
}
[[nodiscard]] inline bool OneWorldRound() {
    return (empty_gpu.load(std::memory_order_relaxed) & 2048) != 0;
}
[[nodiscard]] inline bool WatcherNaps() {
    return (empty_gpu.load(std::memory_order_relaxed) & 32) != 0;
}
[[nodiscard]] inline bool NoRecorderSpin() {
    return (empty_gpu.load(std::memory_order_relaxed) & 16) != 0;
}
} // namespace render
