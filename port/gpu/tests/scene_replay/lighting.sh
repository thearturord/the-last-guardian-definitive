#!/usr/bin/env bash
# The lighting dispatches of a cave dataset, run again without the game (tlg-dev distrobox): lighting.sh DATASET [--cpu]
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"; gpu="$(cd "$here/../.." && pwd)"; out="$gpu/../out/scene-replay"; bin="$out/lighting"; mkdir -p "$out"
if [ ! -x "$bin" ] || [ -n "$(find "$gpu/native/render_gpu" "$gpu/native/scene_replay" "$gpu/tests/common" "$here" -newer "$bin" -type f | head -1)" ]; then
    rm -f "$bin"
    clang++ -std=c++23 -O2 -g -fPIE -pie -Wall -Wno-nullability-completeness -Wno-missing-designated-field-initializers -I"$gpu/tests" -I"$gpu/native" -I"$gpu" -I"$gpu/shadps4" \
        "$here/lighting.cpp" "$gpu"/native/scene_replay/{pieces,memory}.cpp "$gpu"/native/render_gpu/host_buffer.cpp "$gpu/shadps4/video_core/renderer_vulkan/vk_common.cpp" -lzstd -lfmt -ldl -o "$bin"
fi
[ "${1:-}" = --build ] && exit 0
export VK_LOADER_LAYERS_DISABLE='~implicit~'
"$bin" "$@"
