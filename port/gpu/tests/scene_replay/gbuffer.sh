#!/usr/bin/env bash
# The G-buffer of a cave dataset, drawn again without the game (tlg-dev distrobox): gbuffer.sh DATASET [--cpu] [--frames A-B]. SANITIZE=1: with undefined-behaviour and container checks (the address sanitizer's own memory lies where the game's was: geometry_scene and render_core have it in their unit tests).
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"; gpu="$(cd "$here/../.." && pwd)"; out="$gpu/../out/scene-replay"; bin="$out/gbuffer${SANITIZE:+-sanitized}"
mkdir -p "$out"
if [ ! -x "$bin" ] || [ -n "$(find "$gpu/native/render_core" "$gpu/native/render_gpu" "$gpu/native/scene_replay" "$gpu/native/geometry_scene" "$gpu/native/geometry_live" "$gpu/native/shadow_live" "$gpu/tests/common" "$here" -newer "$bin" -type f | head -1)" ]; then
    rm -f "$bin"
    live=(); for f in "$gpu"/native/geometry_live/*.cpp; do [ "$(basename "$f")" = capture.cpp ] || [ "$(basename "$f")" = own.cpp ] || live+=("$f"); done
    clang++ -std=c++23 -O2 -g -fPIE -pie -ffp-contract=off -Wall -Wno-nullability-completeness ${SANITIZE:+-fsanitize=undefined -fno-sanitize=vptr -fno-sanitize-recover=all -D_GLIBCXX_ASSERTIONS} -DSHADOW_READER_OFFLINE -I"$gpu/tests" -I"$gpu/native" -I"$gpu" -I"$gpu/shadps4" \
        "$here/gbuffer.cpp" "${live[@]}" "$gpu"/native/shadow_live/{facts,reader}.cpp "$gpu"/native/shadow_scene/*.cpp "$gpu"/native/scene_replay/{pieces,memory}.cpp "$gpu"/native/geometry_scene/*.cpp "$gpu"/native/render_core/*.cpp "$gpu"/native/render_gpu/*.cpp \
        "$gpu/shadps4/video_core/renderer_vulkan/vk_common.cpp" -lzstd -lfmt -ldl -o "$bin"
fi
[ "${1:-}" = --build ] && exit 0
export VK_LOADER_LAYERS_DISABLE='~implicit~'
"$bin" "$@"
