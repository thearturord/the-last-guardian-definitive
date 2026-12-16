// SPDX-License-Identifier: GPL-2.0-or-later
// depth_diff: two depth images (float32, one layer) compared texel by texel. No tolerance: equal means the same bits.
#pragma once
#include <span>
#include "shadow_scene/shadow_core.h"

namespace shadow::live {
struct DepthDiff {
    u64 texels{}, differing{};
    u64 closer{}, farther{};       ///< of those: ours in front of, behind the reference
    u64 only_ours{}, only_theirs{}; ///< of those: one side still holds the clear value
    u64 drawn_ours{}, drawn_theirs{}; ///< texels not at the clear value
    float max_abs{};
    u32 max_steps{}; ///< the largest distance in representable floats, where both drew
    u32 x0{}, y0{}, x1{}, y1{}; ///< the differing texels' box
};
DepthDiff CompareDepth(std::span<const float> ours, std::span<const float> theirs, u32 width, float clear);
} // namespace shadow::live
