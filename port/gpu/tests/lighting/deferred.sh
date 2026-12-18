#!/usr/bin/env bash
# The deferred lighting as a pass of our own, over a cave dataset that holds the lighting (tlg-dev distrobox): deferred.sh DATASET
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"; gpu="$(cd "$here/../.." && pwd)"; out="$gpu/../out/scene-replay"; bin="$out/deferred"; mkdir -p "$out"
if [ ! -x "$bin" ] || [ -n "$(find "$gpu"/native/{render_core,render_gpu,scene_replay,lighting,shadow_live,shadow_scene} "$gpu"/tests/{common,scene_replay} "$here" "$gpu/tests/vulkan_trace/lighting_push.h" -newer "$bin" -type f | head -1)" ]; then
    rm -f "$bin"
    clang++ -std=c++23 -O2 -g -fPIE -pie -Wall -Wno-nullability-completeness -Wno-missing-designated-field-initializers ${SANITIZE:+-fsanitize=undefined -fno-sanitize=vptr -fno-sanitize-recover=all -D_GLIBCXX_ASSERTIONS} \
        -DSHADOW_READER_OFFLINE -I"$gpu/tests" -I"$gpu/native" -I"$gpu" -I"$gpu/shadps4" "$here/deferred.cpp" "$gpu"/native/lighting/*.cpp "$gpu"/native/shadow_live/{facts,reader}.cpp "$gpu"/native/shadow_scene/*.cpp \
        "$gpu"/native/render_core/*.cpp "$gpu"/native/render_gpu/*.cpp "$gpu"/native/scene_replay/{pieces,memory}.cpp "$gpu/shadps4/video_core/renderer_vulkan/vk_common.cpp" -lzstd -lfmt -ldl -o "$bin"
fi
[ "${1:-}" = --build ] && exit 0
export VK_LOADER_LAYERS_DISABLE='~implicit~'
"$bin" "$@"
