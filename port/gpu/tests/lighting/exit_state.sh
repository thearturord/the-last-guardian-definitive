#!/usr/bin/env bash
# Independent camera-list oracle. Offline only.
set -euo pipefail
cd "$(dirname "$0")/../.."
out=../out/scene-replay
mkdir -p "$out"
clang++ -std=c++23 -O1 -Wall -ffunction-sections -fdata-sections -Wl,--gc-sections \
  -DSHADOW_READER_OFFLINE -Itests -Inative -I. -Ishadps4 -Wno-nullability-completeness \
  tests/lighting/exit_state.cpp native/geometry_live/{facts,reader}.cpp native/geometry_scene/gbuffer.cpp native/render_core/cull.cpp \
  native/shadow_live/{facts,reader}.cpp native/scene_replay/{memory,pieces}.cpp -lzstd -lfmt -o "$out/exit_state"
"$out/exit_state" "${1:?dataset}"
