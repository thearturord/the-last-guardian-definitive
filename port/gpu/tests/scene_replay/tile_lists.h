// SPDX-License-Identifier: GPL-2.0-or-later
// tile_lists: the one difference of a lighting dispatch that is not a wrong value. The tile cull appends each tile to one of two lists with an atomic counter, so the order in a list is
// whichever group came first: the same program with the same inputs leaves another order each time. Everything else has to be the game's. This alone accepts nothing: the passes that read
// the lists have to leave the game's picture with OUR lists (lighting.cpp).
#pragma once
#include <algorithm>
#include <cstring>
#include <string>
#include <vector>
#include "common/types.h"

namespace tile_lists {
/// `args`: the two indirect dispatches, 3 words each, whose first is the length of its list. The lists start at the first and at the middle word. Empty: the same but for the order
inline std::string ButForOrder(const std::vector<u8>& args, const std::vector<u8>& game, const std::vector<u8>& ours) {
    const auto words = [](const std::vector<u8>& b) { std::vector<u32> w(b.size() / 4); std::memcpy(w.data(), b.data(), w.size() * 4); return w; };
    const auto a = words(args), g = words(game), o = words(ours);
    if (args.size() != 24 || game.size() != ours.size() || game.size() % 8 != 0 || game.empty()) return "not two lists";
    const std::size_t half = g.size() / 2;
    if (std::size_t{a[0]} + a[3] != half) return "the two lists do not hold every tile between them";
    for (int list = 0; list < 2; ++list) {
        const auto sorted = [&](const std::vector<u32>& w) { std::vector<u32> s(w.begin() + list * half, w.begin() + list * half + a[list * 3]); std::ranges::sort(s); return s; };
        const auto x = sorted(g), y = sorted(o);
        if (std::ranges::adjacent_find(x) != x.end()) return "the game's list " + std::to_string(list) + " names a tile twice";
        if (x != y) return "list " + std::to_string(list) + " holds other tiles";
        for (std::size_t i = list * half + a[list * 3]; i < (list + 1) * half; ++i) if (g[i] != o[i]) return "word " + std::to_string(i) + ", behind list " + std::to_string(list) + ", is another";
    }
    return {};
}
} // namespace tile_lists
