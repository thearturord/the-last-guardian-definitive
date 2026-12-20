#!/usr/bin/env bash
# Instances of one indirect draw that meet at one depth (tlg-dev, from port/gpu). The recording stays read-only.
#   ties.sh census DATASET [FIRST-LAST]          every instance list of every frame drawn backwards: which texels depend on its order
#   ties.sh texel DATASET FRAME X,Y ADDRESS      who writes that texel last, who else reaches its depth, each alone and in both orders
set -euo pipefail
cd "$(dirname "$0")/../.."
out=$(mktemp -d)
trap 'rm -rf -- "$out"' EXIT
clang++ -std=c++23 -O1 -Wall -Inative tests/m4/pieces_tool.cpp native/scene_replay/pieces.cpp -lzstd -o "$out/pieces_tool"
bash tests/scene_replay/gbuffer.sh --build
python3 -B tests/m4/ties.py "$out/pieces_tool" "$@"
