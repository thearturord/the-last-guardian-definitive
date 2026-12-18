#!/usr/bin/env bash
# The recorded chain from skinning to the G-buffer, declared against observed, planned and judged (chain.cpp; tlg-dev distrobox): chain.sh DATASET [LIB]. No GPU work of its own; the replays and the
# library's passes it listens to need the device
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"; gpu="$(cd "$here/../.." && pwd)"; out="$gpu/../out/scene-replay"; mkdir -p "$out"; lib="${2:-$gpu/../out/gpu/libtlggpu.so}"
$([ -n "${SANITIZE:-}" ] && echo clang++ || echo g++) -std=c++23 -O2 -Wall -Wextra -Wno-missing-field-initializers ${SANITIZE:+-fsanitize=address,undefined -g} -I"$gpu/native" -I"$gpu" -I"$gpu/shadps4" "$here/chain.cpp" "$gpu"/native/render_core/*.cpp "$gpu"/native/scene_replay/{pieces,memory}.cpp -lzstd -o "$out/chain"
if [ -z "${KEPT:-}" ]; then # (KEPT=1: the lists of the call before)
    rm -f "$out"/{uses,asked}-*.txt
    for n in 1 2; do bash "$here/run.sh" "$1" --light $n --uses "$out/uses-$n.txt" > "$out/uses-$n.log" 2>&1 || { echo "FAIL the replay of light $n"; exit 1; }; done
    bash "$here/gbuffer.sh" "$1" --uses "$out/uses-g.txt" > "$out/uses-g.log" 2>&1 || { echo "FAIL the replay of the G-buffer"; exit 1; }
    ASKED="$out/asked-lights.txt" bash "$here/live.sh" "$1" "$lib" > "$out/asked-lights.log" 2>&1 || { echo "FAIL the lights in the library"; exit 1; }
    CASE=gbuffer_live ASKED="$out/asked-g.txt" bash "$here/live.sh" "$1" "$lib" > "$out/asked-g.log" 2>&1 || { echo "FAIL the G-buffer in the library"; exit 1; }
fi
"$out/chain" "$1" "$out"/uses-{1,2,g}.txt -- "$out"/asked-{lights,g}.txt
