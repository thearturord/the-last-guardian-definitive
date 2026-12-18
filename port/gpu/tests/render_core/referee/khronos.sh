#!/usr/bin/env bash
# Our frame plans as real commands under Khronos' synchronization validation. Offline; uses the GPU for about a minute. Needs the tlg-dev distrobox. khronos.sh [FRAMES] [FRAMES TO SPOIL]
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"; gpu="$here/../../.."; out="$(mktemp -d)"; trap 'rm -rf "$out"' EXIT
cat > "$out/s.glsl" <<'G'
#version 460
#if defined(BUFR)
layout(set = 0, binding = 0, std430) readonly buffer B { uint v[]; } b;
#elif defined(BUFW)
layout(set = 0, binding = 0, std430) writeonly buffer B { uint v[]; } b;
#elif defined(BUFO)
layout(set = 0, binding = 0, std430) buffer B { uint v[]; } b;
#elif defined(IMGR)
layout(set = 0, binding = 1) uniform sampler2DArray t;
#elif defined(IMGW)
layout(set = 0, binding = 2, rgba16f) writeonly uniform image2DArray i;
#elif defined(IMGO)
layout(set = 0, binding = 2, rgba16f) uniform image2DArray i;
#endif
#if defined(COMP)
layout(local_size_x = 1) in;
shared uint sink;
#elif defined(FRAG) && defined(COLOR)
layout(location = 0) out vec4 o;
#endif
void main() {
    uint x = 0;
#if defined(BUFR)
    x = b.v[0];
#elif defined(BUFW)
    b.v[0] = 0;
#elif defined(BUFO)
    b.v[0] = b.v[0] & 0;
#elif defined(IMGR)
    x = texelFetch(t, ivec3(0), 0).x > 0.5 ? 1 : 0;
#elif defined(IMGW)
    imageStore(i, ivec3(0), vec4(0));
#elif defined(IMGO)
    imageStore(i, ivec3(0), imageLoad(i, ivec3(0)) * 0);
#endif
#if defined(COMP)
    sink = x;
#elif defined(VERT)
    gl_Position = vec4(float((gl_VertexIndex & 1) * 4) - 1, float((gl_VertexIndex & 2) * 2) - 1, 0.5 + float(x) * 0.0, 1);
#elif defined(COLOR)
    o = vec4(0);
#else
    if (x == 77) discard;
#endif
}
G
: > "$out/programs.h"
shader() { local stage="$1" name="$2"; shift 2; glslangValidator -V --quiet --target-env vulkan1.3 -S "$stage" "$@" --vn "$name" "$out/s.glsl" -o "$out/$name.h" > /dev/null; cat "$out/$name.h" >> "$out/programs.h"; }
shader comp none_comp -DCOMP; shader comp bufr_comp -DCOMP -DBUFR; shader comp bufw_comp -DCOMP -DBUFW; shader comp bufo_comp -DCOMP -DBUFO; shader comp imgr_comp -DCOMP -DIMGR; shader comp imgw_comp -DCOMP -DIMGW; shader comp imgo_comp -DCOMP -DIMGO
shader vert plain_vert -DVERT; shader vert bufr_vert -DVERT -DBUFR; shader frag none_frag -DFRAG; shader frag bufr_frag -DFRAG -DBUFR; shader frag imgr_frag -DFRAG -DIMGR; shader frag color_frag -DFRAG -DCOLOR
sed -i 's/#pragma once//' "$out/programs.h"
clang++ -std=c++23 -O1 -g -w -I"$gpu/native" -I"$gpu" -I"$gpu/shadps4" -I"$out" "$here/khronos.cpp" "$gpu"/native/render_core/*.cpp "$gpu/shadps4/video_core/renderer_vulkan/vk_common.cpp" -ldl -o "$out/khronos"
VK_LOADER_LAYERS_DISABLE='~implicit~' "$out/khronos" "$@"
