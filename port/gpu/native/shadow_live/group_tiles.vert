// SPDX-License-Identifier: GPL-2.0-or-later
// Which tiles of the map the copies of an instance group can reach (shadow_live/gpu.h: TileMarks): one vertex a copy, nothing is drawn. The mesh's box goes through the copy's own
// matrices as depth.vert does it, as a centre and an extent; the tiles under it are marked, two texels wider: never one too few. (A pixel stage that both discards and writes would lose
// the early depth test; solid draws say themselves where they are: depth_mark.frag.)
#version 460
layout(push_constant, row_major) uniform Constants {
    mat4 clip_from_world;
    vec4 centre, extent; // of the mesh's box; w: least and greatest blend weight
    uint flags;          // 1: copy i is records[list[i]], 2: how many is in the draw's arguments, 4: blended between two matrices
    uint args_word;
    uint side;           // tiles in a row
    float near;          // what is nearer than this (in clip w) is cut off
} pc;
struct Record { vec4 row[8]; };
layout(std430, set = 0, binding = 0) readonly buffer Records { Record records[]; };
layout(std430, set = 0, binding = 1) readonly buffer Kept { uint kept[]; };
layout(std430, set = 0, binding = 6) readonly buffer Arguments { uint arguments[]; };
layout(std430, set = 0, binding = 10) buffer Marks { uint marks[]; };
void reach(const mat3 rows, const vec3 at, inout vec4 lo, inout vec4 hi) { // rows: world = rows[i] . v + at[i]
    const vec4 c = pc.clip_from_world * vec4(vec3(dot(rows[0], pc.centre.xyz), dot(rows[1], pc.centre.xyz), dot(rows[2], pc.centre.xyz)) + at, 1.0);
    vec4 e = vec4(0.0);
    for (int j = 0; j < 3; ++j) e += abs(pc.clip_from_world * vec4(rows[0][j], rows[1][j], rows[2][j], 0.0)) * pc.extent[j];
    lo = min(lo, c - e), hi = max(hi, c + e);
}
void main() {
    gl_Position = vec4(0.0, 0.0, 0.0, 1.0);
    gl_PointSize = 1.0;
    const uint n = uint(gl_VertexIndex);
    if ((pc.flags & 2u) != 0u && n >= arguments[pc.args_word + 1u]) return;
    const uint id = (pc.flags & 1u) != 0u ? kept[n] : n;
    const vec3 at = vec3(records[id].row[0].w, records[id].row[1].w, records[id].row[2].w);
    const mat3 a = mat3(records[id].row[0].xyz, records[id].row[1].xyz, records[id].row[2].xyz);
    vec4 lo = vec4(1e30), hi = vec4(-1e30);
    if ((pc.flags & 4u) != 0u) { // (a vertex lies between its places by the two matrices: the ends of the weights' range hold all of them)
        const mat3 b = mat3(records[id].row[3].xyz, records[id].row[4].xyz, records[id].row[5].xyz);
        const float s = records[id].row[7].w;
        reach((b * (1.0 - pc.centre.w) + a * pc.centre.w) * s, at, lo, hi);
        reach((b * (1.0 - pc.extent.w) + a * pc.extent.w) * s, at, lo, hi);
    } else {
        const vec3 s = records[id].row[4].xxy;
        reach(mat3(a[0] * s, a[1] * s, a[2] * s), at, lo, hi);
    }
    const float slack = 1e-4 * max(abs(lo.w), abs(hi.w));
    if (hi.z < -slack || hi.w <= 0.0) return; // (behind the near plane)
    const vec2 w = vec2(max(lo.w - slack, pc.near), hi.w + slack);
    const float texels = float(pc.side * 32u);
    const vec2 least = vec2(lo.x / (lo.x < 0.0 ? w.x : w.y), lo.y / (lo.y < 0.0 ? w.x : w.y)), most = vec2(hi.x / (hi.x > 0.0 ? w.x : w.y), hi.y / (hi.y > 0.0 ? w.x : w.y));
    const vec2 from = vec2(least.x * 0.5 + 0.5, 0.5 - most.y * 0.5) * texels - 2.0, to = vec2(most.x * 0.5 + 0.5, 0.5 - least.y * 0.5) * texels + 2.0;
    if (to.x < 0.0 || to.y < 0.0 || from.x >= texels || from.y >= texels) return; // (what is not a number goes on)
    const ivec2 first = ivec2(clamp(from, vec2(0.0), vec2(texels - 1.0))) >> 5, last = ivec2(clamp(to, vec2(0.0), vec2(texels - 1.0))) >> 5;
    for (int y = first.y; y <= last.y; ++y) for (int x = first.x; x <= last.x; ++x) {
        const uint tile = uint(y) * 64u + uint(x);
        if (marks[tile] == 0u) marks[tile] = 1u;
    }
}
