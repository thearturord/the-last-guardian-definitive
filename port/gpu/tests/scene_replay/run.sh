#!/usr/bin/env bash
# Replays a cave dataset without the game (tlg-dev distrobox): run.sh DATASET [--cpu] [--frames A-B] [--json FILE]. --cpu: Mesa's software driver instead of the GPU.
# TWICE=1: two runs, which must print the same. The binary is kept in port/out/scene-replay and made again when a source is newer.
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"; gpu="$(cd "$here/../.." && pwd)"; live="$gpu/native/shadow_live"; out="$gpu/../out/scene-replay"; bin="$out/replay"
mkdir -p "$out/include/video_core/host_shaders"
if [ ! -x "$bin" ] || [ -n "$(find "$gpu/native/render_core" "$gpu/native/render_gpu" "$gpu/native/scene_replay" "$gpu/native/shadow_scene" "$live" "$gpu/tests/common" "$here" "$gpu"/native/native_skin* -newer "$bin" -type f | head -1)" ]; then
    shader() { local f="$1" n="$2"; shift 2; glslangValidator -V --quiet --target-env vulkan1.3 "$@" --vn "${n^^}" "$live/$f" -o "$out/include/video_core/host_shaders/$n.h" > /dev/null; }
    shader depth.vert shadow_rigid_vert; shader depth.vert shadow_cutout_vert -DCUTOUT; shader depth.vert shadow_group_vert -DGROUP
    shader depth.vert shadow_group_cutout_vert -DGROUP -DCUTOUT; shader depth.vert shadow_packed_vert -DPACKED
    shader depth.vert shadow_group_blend_vert -DGROUP -DBLEND -DCUTOUT; shader depth.vert shadow_cells_vert -DCELLS -DCUTOUT; shader depth_cutout.frag shadow_cutout_frag
    rm -f "$bin"
    clang++ -std=c++23 -O2 -g -fPIE -pie -ffp-contract=off -Wno-nullability-completeness -DSHADOW_READER_OFFLINE -I"$gpu/tests" -I"$gpu/native" -I"$gpu" -I"$gpu/shadps4" -I"$out/include" \
        "$here/replay.cpp" "$live"/{gpu,encode,facts,facts_text,offline,reader}.cpp "$gpu"/native/scene_replay/{pieces,memory}.cpp "$gpu"/native/shadow_scene/*.cpp "$gpu"/native/render_core/*.cpp \
        "$gpu"/native/render_gpu/*.cpp "$gpu/native/native_skin_cpu.cpp" "$gpu/shadps4/video_core/renderer_vulkan/vk_common.cpp" -lzstd -lfmt -ldl -o "$bin"
fi
[ "${1:-}" = --build ] && exit 0
export VK_LOADER_LAYERS_DISABLE='~implicit~'
if [ -n "${TWICE:-}" ]; then
    a=0; "$bin" "$@" > "$out/first.txt" || a=$?
    "$bin" "$@" > "$out/second.txt" || true
    cat "$out/first.txt"
    cmp "$out/first.txt" "$out/second.txt" && echo "two runs: the same output" || { echo "FAIL two runs differ"; exit 1; }
    exit $a
fi
"$bin" "$@"
