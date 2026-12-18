// SPDX-License-Identifier: GPL-2.0-or-later
// survivors: the texels of the scene colour the lighting leaves as it found them: the picture of the frame before. A consumer that is handed the wrong picture there has to show it.
// "Came out as it went in" is not enough to call a texel one of them: a lit one may happen to get the value it had. The G-buffer says which surfaces are left alone: those whose normal
// has an alpha other than 0 (light1, all 691,200 texels of its 12 frames: 20,074 are, and those are left; the stencil class 0xa0 holds them all and 3,986 lit ones besides).
#pragma once
#include <cstring>
#include <utility>
#include <vector>
#include "dataset.h"

namespace dataset {
constexpr u32 NormalsFormat = 64; ///< VK_FORMAT_A2B10G10R10_UNORM_PACK32: the alpha is the word's upper two bits
struct Survivors {
    u64 left{}, followed{};   ///< changed beforehand; of them, found changed behind it
    u64 lit{}, lit_changed{}; ///< lit, and got the value they had; of them, changed all the same: they are not lit then
    u64 elsewhere{};          ///< changed though nothing was done to them
    [[nodiscard]] bool Good() const { return left != 0 && followed == left && lit_changed == 0 && elsewhere == 0; }
    void operator+=(const Survivors& o) { left += o.left, followed += o.followed, lit += o.lit, lit_changed += o.lit_changed, elsewhere += o.elsewhere; }
};
/// `before` with another value wherever `after` has the same
inline std::vector<u8> OtherBefore(const std::vector<u8>& before, const std::vector<u8>& after, std::size_t texel) {
    auto other = before;
    for (std::size_t b = 0; b + texel <= after.size(); b += texel) if (std::memcmp(&before[b], &after[b], texel) == 0) other[b] ^= 0x10;
    return other;
}
/// `got`: what the consumer left when it started from OtherBefore. `normals`: NormalsFormat
inline Survivors Follow(const std::vector<u8>& before, const std::vector<u8>& after, const std::vector<u8>& got, const std::vector<u8>& normals, std::size_t texel) {
    Survivors s;
    if (got.size() != after.size() || normals.size() / 4 != after.size() / texel) return s;
    for (std::size_t b = 0; b < after.size(); b += texel) {
        const bool changed = std::memcmp(&got[b], &after[b], texel) != 0;
        if (std::memcmp(&before[b], &after[b], texel) != 0) s.elsewhere += changed;
        else if (normals[b / texel * 4 + 3] >> 6 != 0) ++s.left, s.followed += changed;
        else ++s.lit, s.lit_changed += changed;
    }
    return s;
}
} // namespace dataset
