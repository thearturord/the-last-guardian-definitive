// SPDX-License-Identifier: GPL-2.0-or-later
// exp-shadow-scene: the wetness pass's force step, left out when no force can act (rule.h has the rule and why it is exact). Default off.
//   TLG_WET_SKIP=1, /wet?skip=1   such dispatches are not recorded
//   /wet?watch=1                  the rule is asked and counted, everything runs (the census holds its answers against what the GPU wrote)
//   TLG_WET_CENSUS=<new folder>, /wet?census=1|0, /wet?finish=1   what the pass's programs wrote, dispatch by dispatch (scene_replay/recorder.h). Slow: never for timing
// Asked where a dispatch is resolved: about the bytes it would be given, whoever recorded it. What cannot be judged runs.
#pragma once
#include <atomic>
#include <span>
#include <utility>
#include "common/types.h"
#include "native/shadps4/video_core/renderer_vulkan/vk_common.h"

namespace Core::Vkb::Wet {
constexpr u64 Elapse = 0xcdb2ad36, Intersect = 0x07d8296d, Force = 0x08d09057, ForcePaint = 0x3cc5f11c;
extern std::atomic<u32> g_mode; ///< 0 off, 1 watch, 2 skip
[[nodiscard]] inline bool Asked(u64 program) {
    return (program == Force || program == ForcePaint) && g_mode.load(std::memory_order_relaxed) != 0;
}
/// A dispatch of a force program (more than that: indirect, or it sets counters): its buffers in the game's memory and as the device gets them. True: leave it out
[[nodiscard]] bool LeaveOut(bool more_than_a_dispatch, u32 groups, std::span<const std::pair<u64, u64>> guest, std::span<const vk::DescriptorBufferInfo> device, std::span<const u32> offsets);
void Register(); ///< the endpoint, at the first flip
} // namespace Core::Vkb::Wet
