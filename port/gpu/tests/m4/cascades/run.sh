#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
set -euo pipefail
cd "$(dirname "$0")/../../.."
out=$(mktemp -d)
trap 'rm -rf -- "$out"' EXIT
"${CXX:-clang++}" -std=c++23 -Wall -Wextra -O1 -Inative -pthread \
    -fsanitize=address,undefined -fno-sanitize-recover=all \
    tests/m4/cascades/rules.cpp native/render_core/{frame_plan,flights}.cpp -o "$out/check"
"$out/check"
"${CXX:-clang++}" -std=c++23 -Wall -Wextra -O1 -Inative -pthread -ffp-contract=off \
    -fsanitize=address,undefined -fno-sanitize-recover=all \
    tests/m4/cascades/sun_casters.cpp native/shadow_scene/{visibility,depth_planner}.cpp \
    native/shadow_live/facts.cpp native/render_core/{cull,graph}.cpp -o "$out/sun-casters"
"$out/sun-casters"
python3 -B tests/vulkan_trace/test_shadow_lifetime.py
if [[ $# -gt 0 ]]; then
    python3 -B tests/vulkan_trace/shadow_lifetime.py "$1" --export "$out/accesses"
    "$out/check" "$out/accesses"
fi
