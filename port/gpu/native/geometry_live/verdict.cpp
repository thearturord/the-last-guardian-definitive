// SPDX-License-Identifier: GPL-2.0-or-later
#include "geometry_live/verdict.h"
#include <algorithm>
#include <bit>
#include <cstring>

namespace geometry::live {
namespace {
/// The targets in which two pictures differ at a texel, by bit
u32 Differs(const Picture& a, const Picture& b, std::size_t i) {
    u32 bits = 0;
    for (u32 t = 0; t < Colours; ++t) bits |= static_cast<u32>(std::memcmp(a.colour[t] + 4 * i, b.colour[t] + 4 * i, 4) != 0) << t;
    bits |= static_cast<u32>(std::memcmp(a.depth + 4 * i, b.depth + 4 * i, 4) != 0) << Colours;
    return bits | static_cast<u32>(a.stencil[i] != b.stencil[i]) << (Colours + 1);
}
u32 Value(const Picture& p, u32 target, std::size_t i) {
    if (target > Colours) return p.stencil[i];
    u32 v;
    std::memcpy(&v, (target == Colours ? p.depth : p.colour[target]) + 4 * i, 4);
    return v;
}
} // namespace
Comparison Judge(const Picture& game, const Picture& ours, std::span<const Picture> causes, u32 width, u32 height) {
    Comparison c;
    c.explained.resize(causes.size());
    c.texels = u64{width} * height;
    for (u32 y = 0; y < height; ++y) for (u32 x = 0; x < width; ++x) {
        const std::size_t i = std::size_t{y} * width + x;
        const u32 bits = Differs(game, ours, i);
        if (bits == 0) continue;
        ++c.raw;
        for (u32 t = 0; t < c.by_target.size(); ++t) c.by_target[t] += bits >> t & 1;
        const auto cause = std::find_if(causes.begin(), causes.end(), [&](const Picture& p) { return Differs(game, p, i) == 0; });
        if (cause != causes.end()) { ++c.explained[static_cast<std::size_t>(cause - causes.begin())]; continue; }
        ++c.unexplained;
        c.box = {std::min(c.box[0], x), std::min(c.box[1], y), std::max(c.box[2], x), std::max(c.box[3], y)};
        const u32 first = static_cast<u32>(std::countr_zero(bits));
        if (c.where.size() < 16) c.where.push_back({x, y, bits, {Value(game, first, i), Value(ours, first, i)}});
    }
    return c;
}
} // namespace geometry::live
