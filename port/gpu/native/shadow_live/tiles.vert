// SPDX-License-Identifier: GPL-2.0-or-later
// The marked tiles of a shadow map as quads (shadow_live/gpu.h: TileMarks); WHOLE: one triangle over all of it.
#version 460
#ifdef WHOLE
void main() { gl_Position = vec4(gl_VertexIndex == 1 ? 3.0 : -1.0, gl_VertexIndex == 2 ? 3.0 : -1.0, 0.5, 1.0); }
#else
layout(push_constant) uniform Constants { uint side, spoil; } pc; // tiles in a row; 1: some are left out on purpose (the check must see it)
layout(std430, set = 0, binding = 10) readonly buffer Marks { uint marks[]; };
void main() {
    const uint x = uint(gl_InstanceIndex) % pc.side, y = uint(gl_InstanceIndex) / pc.side;
    const bool drawn = marks[y * 64u + x] != 0u && !(pc.spoil != 0u && (x + y) % 5u == 2u);
    const vec2 corner = vec2(float(x + (uint(gl_VertexIndex) & 1u)), float(y + (uint(gl_VertexIndex) >> 1))) / float(pc.side);
    gl_Position = drawn ? vec4(corner * 2.0 - 1.0, 0.5, 1.0) : vec4(-2.0, -2.0, 0.5, 1.0);
}
#endif
