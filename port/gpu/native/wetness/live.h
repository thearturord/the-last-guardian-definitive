// SPDX-License-Identifier: GPL-2.0-or-later
// exp-shadow-scene: the wetness pass's force step, left out when no force can act (rule.h has the rule and why it is exact). Default off.
//   TLG_WET_SKIP=1, /wet?skip=1   such dispatches are not recorded
//   /wet?watch=1                  the rule is asked and counted, everything runs (the census holds its answers against what the GPU wrote)
//   TLG_WET_CENSUS=<new folder>, /wet?census=1|0, /wet?finish=1   what the pass's programs wrote, dispatch by dispatch (scene_replay/recorder.h). Slow: never for timing
//   /wet?decisions=1              the last lists judged: count, whether none can act, a hash of the records (the census has what the GPU read of the same list)
// Asked where the pass is made (GenerateWet, phase 3), about the engine's own copy of the list, beside the engine's own question whether the list is empty.
// (Not where a dispatch is recorded: the guest address bound there does not hold what the GPU reads, run wet1: it answered from bytes left in one of the two buffers.)
#pragma once
#include <atomic>
#include "common/types.h"

namespace Core::Vkb::Wet {
constexpr u64 Elapse = 0xcdb2ad36, Intersect = 0x07d8296d, Force = 0x08d09057, ForcePaint = 0x3cc5f11c;
extern std::atomic<u32> g_mode; ///< 0 off, 1 watch, 2 skip
/// Once a pass: `records` the list's 64 byte records. True: none of them can act (false when off, or when it cannot be judged)
[[nodiscard]] bool Idle(u64 records, u32 count);
/// Once a dispatch of the step: true: leave it out
[[nodiscard]] bool LeaveOut(bool idle, u32 groups);
void Register(); ///< the endpoint, at the first flip
} // namespace Core::Vkb::Wet
