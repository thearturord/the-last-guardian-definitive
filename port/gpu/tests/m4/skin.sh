#!/usr/bin/env bash
# From tlg-dev under tlg-heavy. No game, global build or shared scratch.
set -euo pipefail
cd "$(dirname "$0")/../.."
d="$(mktemp -d)"
trap 'rm -rf -- "$d"' EXIT
clang++ -std=c++20 -Wall -Wextra -Werror -fsanitize=undefined,address -I. tests/m4/skin.cpp -o "$d/skin"
"$d/skin"
python3 -B tests/m4/test_skin_report.py
python3 -B tests/vulkan_trace/skin_lifetime.py --controls
clang++ -std=c++23 -O1 -Wall -Wextra -Wno-missing-field-initializers -I. -Inative -Ishadps4 \
  tests/m4/skin_recorded.cpp native/scene_replay/pieces.cpp -lzstd -o "$d/recorded"
"$d/recorded" "${1:-../../../../testdata/scene-replay/m4ref1}"
