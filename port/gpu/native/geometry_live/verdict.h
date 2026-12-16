// SPDX-License-Identifier: GPL-2.0-or-later
// verdict: the game's picture of one frame against ours, texel by texel and bit by bit. Nothing is tolerated and nothing is left out: the raw count is what it
// is. Beside it, each differing texel is looked up in pictures drawn with what the game leaves to chance taken from the game; one found there, in all targets at
// once, has that cause. What is found in none stays unexplained.
#pragma once
#include <array>
#include <span>
#include <vector>
#include "geometry_scene/pass.h"

namespace geometry::live {
struct Picture {
    std::array<const u8*, Colours> colour{}; ///< four bytes a texel
    const u8* depth{};                       ///< four bytes
    const u8* stencil{};                     ///< one byte
};
struct Comparison {
    u64 texels{}, raw{};                              ///< `raw`: those in which any target differs from ours as it is
    std::array<u64, Colours + 2> by_target{};         ///< ... then depth, stencil
    std::vector<u64> explained;                       ///< by the picture that has the texel as the game has it, the first one counts
    u64 unexplained{};
    struct Place { u32 x{}, y{}; u32 targets{}; std::array<u32, 2> first{}; }; ///< which targets (bits), the game's and our value in the first of them
    std::vector<Place> where;                         ///< the first unexplained ones
    std::array<u32, 4> box{~0u, ~0u, 0, 0};           ///< of the unexplained ones
};
Comparison Judge(const Picture& game, const Picture& ours, std::span<const Picture> causes, u32 width, u32 height);
} // namespace geometry::live
