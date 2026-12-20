#!/usr/bin/env bash
# What every recording holds of each compute program (tlg-dev, under tlg-heavy): tests/m4/compute_extra/census.sh OUT.jsonl [DATASET...]
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"; gpu="$(cd "$here/../../.." && pwd)"; out="$(mktemp -d)"; trap 'rm -rf -- "$out"' EXIT
cd "$gpu"
flags() { grep -A8 'shadow_live/own.cpp.o:' "$gpu/../out/gpu/build.ninja" | sed -n "s/^  $1 = //p" | head -1 | sed 's/\$ / /g'; }
# shellcheck disable=SC2294
eval "clang++ -std=c++23 -O1 -w -I\"$gpu/native\" -I\"$gpu/tests\" $(flags INCLUDES)" '"$here/census.cpp" "$gpu"/native/scene_replay/{pieces,memory}.cpp -lzstd -o "$out/census"'
target="$1"; shift
if [ $# -eq 0 ]; then set -- "$gpu"/../../../../testdata/scene-replay/*/; fi
"$out/census" "${@%/}" > "$target"
