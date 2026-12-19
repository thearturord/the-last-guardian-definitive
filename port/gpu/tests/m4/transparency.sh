#!/usr/bin/env bash
# Run in tlg-dev under the shared heavy-work lock. Only reads finished captures.
set -euo pipefail
cd "$(dirname "$0")/../.."
out=$(mktemp -d)
trap 'rm -rf -- "$out"' EXIT
base=../../../../testdata
clang++ -std=c++23 -O1 -Wall -ffp-contract=off -ffunction-sections -fdata-sections -Wl,--gc-sections \
  -DSHADOW_READER_OFFLINE -Itests -Inative -I. -Ishadps4 -Wno-nullability-completeness \
  tests/m4/transparency.cpp native/geometry_live/facts.cpp native/geometry_scene/gbuffer.cpp native/render_core/cull.cpp \
  native/shadow_live/reader.cpp native/scene_replay/{memory,pieces}.cpp -lzstd -lfmt -o "$out/transparency"
"$out/transparency" "$base/scene-replay/light11" >"$out/plans.jsonl"
python3 -B tests/m4/transparency_trace.py "$base/graph-boundaries/layouts11" \
    "$base/graph-boundaries/check-11/modules" "$out/plans.jsonl"
"$out/transparency" "$base/scene-replay/m4ref1" --colour >/dev/null
for dataset in "$@"; do
    "$out/transparency" "$dataset" >/dev/null
done
