#!/usr/bin/env bash
# The wetness census over a cave dataset (tlg-dev distrobox): wet.sh DATASET [--raw]
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"; gpu="$(cd "$here/../.." && pwd)"; out="$gpu/../out/scene-replay"; bin="$out/wet"; mkdir -p "$out"
[ "$bin" -nt "$here/wet.cpp" ] || clang++ -std=c++23 -O2 -g -I"$gpu/tests" -I"$gpu/native" -I"$gpu" -I"$gpu/shadps4" "$here/wet.cpp" "$gpu"/native/scene_replay/{pieces,memory}.cpp -lzstd -lfmt -o "$bin"
"$bin" "$@"
