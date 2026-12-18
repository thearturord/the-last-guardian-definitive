#!/usr/bin/env bash
# The spotlight views of a cave dataset (tlg-dev distrobox): lights.sh DATASET
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"; gpu="$(cd "$here/../.." && pwd)"; out="$gpu/../out/scene-replay"; bin="$out/lights"; mkdir -p "$out/include"
[ "$bin" -nt "$here/lights.cpp" ] || clang++ -std=c++23 -O2 -ffp-contract=off -Wno-nullability-completeness -DSHADOW_READER_OFFLINE -I"$gpu/tests" -I"$gpu/native" -I"$gpu" -I"$gpu/shadps4" -I"$out/include" \
    "$here/lights.cpp" "$gpu"/native/shadow_live/{facts,facts_text,offline,reader}.cpp "$gpu"/native/scene_replay/{pieces,memory}.cpp "$gpu"/native/shadow_scene/*.cpp "$gpu"/native/render_core/*.cpp -lzstd -lfmt -ldl -o "$bin"
"$bin" "$@"
