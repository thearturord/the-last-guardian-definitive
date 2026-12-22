// SPDX-License-Identifier: GPL-2.0-or-later
// An object's place in the picture between two game steps (/test_delay?extra_frames=1&xobj=2): the step's matrix moved on by `f` of what it moved since the step before.
// The game's constant blocks (native_scene_draw.cpp RefillObjects) and our camera pass (geometry_live/own.cpp BeginExtra) both ask here: one object, one place.
#pragma once
#include <cmath>
namespace render {
/// False, and `out` is the step's own matrix: it did not move, or it jumped (3 m or more in a step) and is not thrown further
inline bool MovedOn(const float* now, const float* before, float f, float* out) {
    const auto far = [&](int a, int b, int c) {
        const float x = now[a] - before[a], y = now[b] - before[b], z = now[c] - before[c];
        return !(std::sqrt(x * x + y * y + z * z) < 3.0f); // (not a number: far as well)
    };
    bool any = false;
    for (int k = 0; k < 16; ++k) any |= now[k] != before[k];
    const bool move = any && !far(3, 7, 11) && !far(12, 13, 14);
    for (int k = 0; k < 16; ++k) out[k] = move ? now[k] + f * (now[k] - before[k]) : now[k];
    return move;
}
} // namespace render
