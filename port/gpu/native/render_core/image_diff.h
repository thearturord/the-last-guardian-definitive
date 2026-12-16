// SPDX-License-Identifier: GPL-2.0-or-later
// image_diff: two images (one layer) compared texel by texel. No tolerance: equal means the same bits.
#pragma once
#include <optional>
#include <span>
#include "render_core/core.h"

namespace render {
struct DepthDiff {
    u64 texels{}, differing{};
    u64 closer{}, farther{};       ///< of those: ours in front of, behind the reference
    u64 only_ours{}, only_theirs{}; ///< of those: one side still holds the clear value
    u64 drawn_ours{}, drawn_theirs{}; ///< texels not at the clear value
    float max_abs{};
    u32 max_steps{}; ///< the largest distance in representable floats, where both drew
    u32 x0{}, y0{}, x1{}, y1{}; ///< the differing texels' box
};
/// Any other format, by its texels' bytes
struct TexelDiff {
    u64 texels{}, differing{};
    u32 x0{}, y0{}, x1{}, y1{};
};
/// Nothing: the two are not images of the same size
std::optional<TexelDiff> CompareTexels(std::span<const u8> ours, std::span<const u8> theirs, u32 width, u32 texel_bytes);
DepthDiff CompareDepth(std::span<const float> ours, std::span<const float> theirs, u32 width, float clear);
} // namespace render
