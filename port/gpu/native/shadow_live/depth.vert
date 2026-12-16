// SPDX-License-Identifier: GPL-2.0-or-later
// The port's own depth vertex stage for every DepthVariant (GROUP, BLEND, PACKED, CELLS, CUTOUT). The same arithmetic, in the same order, as the engine's
// programs as the port translated them (1368e5e0 plain, f2a5da62 / 88d4f2fa alpha test, e8d59226 instance group, 10494634 blended group, ea6c07aa packed
// mesh, 5c9208f2 cells; the materials' own fa5b2213, cf160a2c, 068633c9 place a vertex as 1368e5e0 does): `precise` keeps it.
#version 460
layout(push_constant, row_major) uniform Constants { // encode.h: PushConstants
    mat4 clip_from_object; // Packet::clip_from_object, rows first
    vec4 uv_transform;     // scale xy, offset xy
    float alpha_reference;
    uint use_list;         // 1: instance i is records[list[i]] (the facing cull's kept instances)
    float alpha_floor;     // a second reference, never dithered (0: none)
    uint alpha_dither;
    uint cells;            // columns of the texture (CELLS)
    uint vertex_words;     // vertex stride / 4
    uint position_word;
    uint uv_word, uv_words; // the uv's place and stride in `uvs` (the vertices themselves, or the second uv set's own stream)
} pc;
// The vertices are fetched here, from storage buffers (the game's buffers are not made for vertex input). Vulkan's vertex index includes the base vertex.
layout(std430, set = 0, binding = 2) readonly buffer Vertices { float vertices[]; };
#ifdef PACKED
layout(std430, set = 0, binding = 4) readonly buffer Ids { uint ids[]; };       // low 22 bits the vertex, high 10 the matrix
layout(std430, set = 0, binding = 5) readonly buffer Placed { vec4 placed[]; }; // four rows each, row vector * matrix
#endif
#ifdef BLEND
layout(std430, set = 0, binding = 6) readonly buffer Weights { vec4 weights[]; };
#endif
#ifdef CELLS
layout(std430, set = 0, binding = 7) readonly buffer CellIds { vec4 cell_ids[]; };
layout(std430, set = 0, binding = 8) readonly buffer CellTable { float cell_table[]; };
#endif
#ifdef CUTOUT
layout(std430, set = 0, binding = 3) readonly buffer Uvs { float uvs[]; };
layout(location = 0) out vec2 alpha_uv;
#endif
#ifdef GROUP
struct Record { vec4 row[8]; }; // scene_store.h: GroupRec
layout(std430, set = 0, binding = 0) readonly buffer Records { Record records[]; };
layout(std430, set = 0, binding = 1) readonly buffer Kept { uint kept[]; };
#endif
vec3 position_of(uint vertex) {
    const uint at = vertex * pc.vertex_words + pc.position_word;
    return vec3(vertices[at], vertices[at + 1u], vertices[at + 2u]);
}
precise gl_Position;
#ifdef CUTOUT
precise alpha_uv;
#endif
void main() {
    precise float w = 1.0;
#ifdef PACKED
    const uint id = ids[gl_VertexIndex], row = (id >> 22) * 4u;
    const vec3 v = position_of(id & 0x3fffffu);
    precise vec4 q = ((placed[row + 2u] * v.z) + ((placed[row + 1u] * v.y) + (placed[row] * v.x))) + placed[row + 3u];
    precise vec3 p = q.xyz;
    w = q.w;
#else
    const vec3 position = position_of(uint(gl_VertexIndex));
    precise vec3 p = position;
#endif
#ifdef GROUP
    const uint nth = uint(gl_InstanceIndex - gl_BaseInstance); // (Vulkan's index includes the first instance)
    const uint id = pc.use_list != 0 ? kept[nth] : nth;
    const Record r = records[id];
#ifdef BLEND
    const float s = r.row[7].w, k = weights[gl_VertexIndex].x;
    for (int i = 0; i < 3; ++i) {
        precise float a = ((position.z * (r.row[i].z * s)) + ((position.y * (r.row[i].y * s)) + ((r.row[i].x * s) * position.x))) + r.row[i].w;
        precise float b = ((position.z * (r.row[i + 3].z * s)) + ((position.y * (r.row[i + 3].y * s)) + ((r.row[i + 3].x * s) * position.x))) + r.row[i].w; // (the first matrix's position here too)
        p[i] = ((1.0 - k) * b) + (a * k);
    }
#else
    const vec3 s = r.row[4].xxy;
    for (int i = 0; i < 3; ++i) {
        p[i] = (((r.row[i].z * s.z) * position.z) + (((r.row[i].y * s.y) * position.y) + ((r.row[i].x * s.x) * position.x))) + r.row[i].w;
    }
#endif
#endif
    const mat4 m = pc.clip_from_object; // (GLSL columns: what each of x, y, z, 1 adds)
#ifdef PACKED
    gl_Position = (m[3] * w) + (m[2] * p.z + (m[1] * p.y + m[0] * p.x));
#else
    gl_Position = m[3] + (m[2] * p.z + (m[1] * p.y + m[0] * p.x));
#endif
#ifdef CUTOUT
    const uint uv_at = uint(gl_VertexIndex) * pc.uv_words + pc.uv_word;
    const vec2 uv = vec2(uvs[uv_at], uvs[uv_at + 1u]);
    vec2 from = uv;
#ifdef CELLS
    from.x = (1.0 / float(pc.cells)) * (float(uint(float(pc.cells) * cell_table[uint(cell_ids[gl_VertexIndex].x)])) + uv.x);
#endif
    alpha_uv = from * pc.uv_transform.xy + pc.uv_transform.zw;
#if defined(BLEND)
    const float a = r.row[6].w, part = 0.03125 * fract(abs(32.0 * a)); // the instance's offset, cut to 32nds towards zero
    alpha_uv.x = (uv.x * pc.uv_transform.x + (pc.uv_transform.z + a)) - (0.0 > a ? -part : part);
#elif defined(GROUP)
    // each instance takes one of eight columns of its texture, from a hash of its id
    alpha_uv.x = floor(8.0 * fract(52.9829178 * fract(fma(0.0671105608, float(id), 0.00583714992)))) * 0.125 + alpha_uv.x;
#endif
#endif
}
