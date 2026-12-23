// SPDX-License-Identifier: GPL-2.0-or-later
// Alpha-tested depth (programs 268b7235 shared; 3d3f374d, 3d9b374e one other constant; 678e1591 two references; 8fd8eb89, 6f14820b the first one dithered):
// discarded where the texture's alpha is below a reference; equal stays. No colour output.
#version 450
layout(push_constant, row_major) uniform Constants {
    mat4 clip_from_object;
    vec4 uv_transform;
    float alpha_reference;
    uint use_list;
    float alpha_floor;
    uint alpha_dither;
    uint cells;
    uint vertex_words;
    uint position_word;
    uint uv_word, uv_words;
} pc;
layout(location = 0) in vec2 alpha_uv;
layout(set = 0, binding = 9) uniform sampler2D albedo;
#ifdef MARK
layout(std430, set = 0, binding = 10) buffer Marks { uint marks[]; }; // (shadow_live/gpu.h: TileMarks)
#endif
void main() {
    precise float reference = pc.alpha_reference;
    if (pc.alpha_dither != 0 && reference < 1.0) {
        reference *= fma(0.899999976, fract(52.9829178 * fract(gl_FragCoord.y * 0.00583714992 + 0.0671105608 * gl_FragCoord.x)), 0.100000001);
    }
    // The engine's programs put the sample's number into the lowest bit of u (0 here: one sample). Written the same way, so that the uv is also interpolated
    // the same way. (Live run 2 without it: texels closer than the game's in all 12 views; run 3 with it: none.)
    const float u = uintBitsToFloat((floatBitsToUint(alpha_uv.x) & 0xfffffffeu) | (uint(gl_SampleID) & 1u));
    const float a = texture(albedo, vec2(u, alpha_uv.y)).a;
    if (reference > a || pc.alpha_floor > a) discard;
#ifdef MARK
    const uint at = (uint(gl_FragCoord.y) >> 5) * 64u + (uint(gl_FragCoord.x) >> 5); // (before the depth test: a tile too many, never one too few)
    if (marks[at] == 0u) marks[at] = 1u;
#endif
}
