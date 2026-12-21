#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# In tlg-dev under tlg-heavy. No game inputs required.
set -euo pipefail
gpu="$(cd "$(dirname "$0")/../.." && pwd)"
out=$(mktemp -d)
trap 'rm -rf -- "$out"' EXIT
clang++ -O2 -std=c++23 -I"$gpu" "$gpu/tests/m5/sphere_ballot.cpp" -lvulkan -o "$out/check"
for option in "" "-DBALLOT_WIDTH=512"; do
    glslangValidator --target-env vulkan1.3 ${option:+"$option"} -o "$out/sphere.spv" "$gpu/native/frame_passes/sphere.comp"
    spirv-val --target-env vulkan1.3 "$out/sphere.spv"
    "$out/check" "$out/sphere.spv"
done
