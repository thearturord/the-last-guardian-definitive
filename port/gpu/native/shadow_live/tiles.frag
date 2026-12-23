// SPDX-License-Identifier: GPL-2.0-or-later
// The kept layer's depth, texel for texel (shadow_live/gpu.h: TileMarks). COMPARE: counts the texels in which the map is not the layer.
#version 450
layout(set = 0, binding = 9) uniform sampler2D layer;
#ifdef COMPARE
layout(set = 0, binding = 11) uniform sampler2D map;
layout(std430, set = 0, binding = 10) buffer Found { uint differ, looked; };
void main() {
    const ivec2 at = ivec2(gl_FragCoord.xy);
    if (floatBitsToUint(texelFetch(layer, at, 0).r) != floatBitsToUint(texelFetch(map, at, 0).r)) atomicAdd(differ, 1u);
    if (at == ivec2(0)) atomicAdd(looked, 1u);
}
#else
void main() { gl_FragDepth = texelFetch(layer, ivec2(gl_FragCoord.xy), 0).r; }
#endif
