// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstdint>
#include <cstring>

namespace packed_check {
// Inclusive, fixed cave bounds from rope1 and rope4. Check the recorded
// projection before attributing a result. Never changes the image verdict.
struct Counts {
    unsigned inside{}, outside{};
    bool available{};
};
inline Counts Compare(const std::uint8_t* reference, const std::uint8_t* candidate,
                      unsigned width, unsigned height, unsigned layers, unsigned bytes) {
    if (!reference || !candidate || width != 2048 || height != 2048 || layers != 1 || bytes != 4) return {};
    Counts result{0, 0, true};
    for (unsigned y = 0; y < height; ++y) {
        const auto row = y * width * bytes;
        if (!std::memcmp(reference + row, candidate + row, width * bytes)) continue;
        for (unsigned x = 0; x < width; ++x) {
            const auto offset = row + x * bytes;
            if (std::memcmp(reference + offset, candidate + offset, bytes)) {
                if (332 <= x && x <= 408 && 502 <= y && y <= 571) ++result.inside;
                else ++result.outside;
            }
        }
    }
    return result;
}
} // namespace packed_check
