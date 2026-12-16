// SPDX-License-Identifier: GPL-2.0-or-later
#include <algorithm>
#include <bit>
#include <cstring>
#include "render_core/image_diff.h"

namespace render {
DepthDiff CompareDepth(std::span<const float> ours, std::span<const float> theirs, u32 width, float clear) {
    DepthDiff d;
    d.texels = std::max(ours.size(), theirs.size());
    if (ours.size() != theirs.size() || width == 0) { // (nothing to compare with: everything differs)
        d.differing = d.texels;
        return d;
    }
    const auto order = [](u32 bits) { return (bits & 0x80000000u) != 0 ? 0x80000000u - (bits & 0x7fffffffu) : 0x80000000u + bits; };
    u32 x0 = ~0u, y0 = ~0u, x1 = 0, y1 = 0;
    for (std::size_t i = 0; i < ours.size(); ++i) {
        const float a = ours[i], b = theirs[i];
        d.drawn_ours += a != clear, d.drawn_theirs += b != clear;
        const u32 ba = std::bit_cast<u32>(a), bb = std::bit_cast<u32>(b);
        if (ba == bb) continue;
        ++d.differing;
        d.closer += a < b, d.farther += a > b;
        d.only_ours += a != clear && b == clear, d.only_theirs += a == clear && b != clear;
        if (const float gap = std::fabs(a - b); !(gap <= d.max_abs)) d.max_abs = gap; // (a NaN shows)
        if (a != clear && b != clear) d.max_steps = std::max(d.max_steps, order(ba) > order(bb) ? order(ba) - order(bb) : order(bb) - order(ba));
        const u32 x = static_cast<u32>(i % width), y = static_cast<u32>(i / width);
        x0 = std::min(x0, x), y0 = std::min(y0, y), x1 = std::max(x1, x), y1 = std::max(y1, y);
    }
    if (d.differing != 0) d.x0 = x0, d.y0 = y0, d.x1 = x1, d.y1 = y1;
    return d;
}
std::optional<TexelDiff> CompareTexels(std::span<const u8> ours, std::span<const u8> theirs, u32 width, u32 texel_bytes) {
    const std::size_t row = std::size_t{width} * texel_bytes;
    if (row == 0 || ours.size() != theirs.size() || ours.size() % row != 0) return std::nullopt;
    TexelDiff d{.texels = ours.size() / texel_bytes};
    u32 x0 = ~0u, y0 = ~0u;
    for (std::size_t i = 0; i < d.texels; ++i) {
        if (std::memcmp(&ours[i * texel_bytes], &theirs[i * texel_bytes], texel_bytes) == 0) continue;
        ++d.differing;
        const u32 x = static_cast<u32>(i % width), y = static_cast<u32>(i / width);
        x0 = std::min(x0, x), y0 = std::min(y0, y), d.x1 = std::max(d.x1, x), d.y1 = std::max(d.y1, y);
    }
    if (d.differing != 0) d.x0 = x0, d.y0 = y0;
    return d;
}
} // namespace render
