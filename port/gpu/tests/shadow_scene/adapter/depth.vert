// SPDX-License-Identifier: GPL-2.0-or-later
// The port's own depth vertex stage for every DepthVariant (GROUP, CUTOUT defined or not). The same arithmetic, in the same order, as the engine's
// shared depth shader as the port translated it (programs 1368e5e0 plain, f2a5da62 alpha test, e8d59226 instance group): `precise` keeps it.
#version 450
layout(push_constant, row_major) uniform Constants {
    mat4 clip_from_object; // Packet::clip_from_object, rows first
    vec4 uv_transform;     // scale xy, offset xy
    float alpha_reference;
    uint use_list;         // 1: instance i is records[list[i]] (the facing cull's kept instances)
} pc;
layout(location = 0) in vec3 position;
#ifdef CUTOUT
layout(location = 1) in vec2 uv;
layout(location = 0) out vec2 alpha_uv;
#endif
#ifdef GROUP
struct Record { vec4 row[8]; }; // 0-2 world from instance, 4 scale (x: xy, y: z), 7.w the culling sphere's radius
layout(std430, set = 0, binding = 0) readonly buffer Records { Record records[]; };
layout(std430, set = 0, binding = 1) readonly buffer Kept { uint kept[]; };
#endif
precise gl_Position;
void main() {
    precise vec3 p = position;
#ifdef GROUP
    const uint id = pc.use_list != 0 ? kept[gl_InstanceIndex] : uint(gl_InstanceIndex);
    const Record r = records[id];
    const vec3 s = r.row[4].xxy;
    for (int i = 0; i < 3; ++i) {
        p[i] = (((r.row[i].z * s.z) * position.z) + (((r.row[i].y * s.y) * position.y) + ((r.row[i].x * s.x) * position.x))) + r.row[i].w;
    }
#endif
    const mat4 m = pc.clip_from_object; // (GLSL columns: what each of x, y, z, 1 adds)
    gl_Position = m[3] + (m[2] * p.z + (m[1] * p.y + m[0] * p.x));
#ifdef CUTOUT
    alpha_uv = uv * pc.uv_transform.xy + pc.uv_transform.zw;
#ifdef GROUP
    // each instance takes one of eight columns of its texture, from a hash of its id
    alpha_uv.x = floor(8.0 * fract(52.9829178 * fract(fma(0.0671105608, float(id), 0.00583714992)))) * 0.125 + alpha_uv.x;
#endif
#endif
}
