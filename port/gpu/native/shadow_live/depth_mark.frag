// SPDX-License-Identifier: GPL-2.0-or-later
// Opaque depth that also says which tiles of the map it reached (shadow_live/gpu.h: TileMarks). The depth itself is the rasterizer's, as without a pixel stage.
#version 450
layout(early_fragment_tests) in; // (only what passes the depth test: that is what changes the map)
layout(std430, set = 0, binding = 10) buffer Marks { uint marks[]; };
void main() {
    const uint at = (uint(gl_FragCoord.y) >> 5) * 64u + (uint(gl_FragCoord.x) >> 5);
    if (marks[at] == 0u) marks[at] = 1u;
}
