// SPDX-License-Identifier: GPL-2.0-or-later
#include "shadow_live/packed_check.h"
#include <vector>
int main() {
    std::vector<std::uint8_t> reference(2048 * 2048 * 4), candidate(reference);
    auto compare = [&](unsigned width = 2048, unsigned layers = 1, unsigned bytes = 4) {
        return packed_check::Compare(reference.data(), candidate.data(), width, 2048, layers, bytes);
    };
    if (compare(1024).available || compare(2048, 2).available || compare(2048, 1, 1).available) return 1;
    auto c = compare();
    if (!c.available || c.inside || c.outside) return 2;
    auto flip = [&](unsigned x, unsigned y) { candidate[(y * 2048 + x) * 4 + 3] ^= 1; };
    flip(332,502); flip(408,571); flip(387,519);
    flip(331,502); flip(409,571); flip(398,125); flip(2047,2047);
    c = compare();
    if (c.inside != 3 || c.outside != 4) return 3;
    flip(332,502); flip(408,571); flip(387,519);
    c = compare();
    if (c.inside || c.outside != 4) return 4;
}
