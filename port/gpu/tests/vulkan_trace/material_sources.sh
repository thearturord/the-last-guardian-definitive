#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../.."
d="$(mktemp -d)"
trap 'rm -rf "$d"' EXIT
clang++ -std=c++23 -O1 -fPIE -pie -ffp-contract=off -ffunction-sections -Wl,--gc-sections -DSHADOW_READER_OFFLINE -Itests -Inative -I. -Ishadps4 tests/vulkan_trace/material_sources.cpp native/{geometry_live,shadow_live}/{facts,reader}.cpp native/scene_replay/{memory,pieces}.cpp native/geometry_scene/*.cpp native/render_core/*.cpp -lzstd -o "$d/reader"
"$d/reader" "$@"
