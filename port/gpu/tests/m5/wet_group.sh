#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# In tlg-dev, under tlg-heavy. Private inputs: force lists, plain and paint modules.
set -euo pipefail
[[ $# == 3 ]]
gpu="$(cd "$(dirname "$0")/../.." && pwd)"
out=$(mktemp -d)
trap 'rm -rf -- "$out"' EXIT
cp -- "$2" "$out/plain.spv"
cp -- "$3" "$out/paint.spv"
clang++ -std=c++23 -I"$gpu" "$gpu/tests/m5/wet_patch.cpp" -o "$out/patch"
"$out/patch" "$out/plain.spv" "$out/paint.spv"
for shader in "$out"/*.spv{,.new,.deferred}; do spirv-val --target-env vulkan1.3 "$shader"; done
clang++ -O2 -std=c++23 -I"$gpu" "$gpu/tests/m5/wet_group.cpp" -lvulkan -o "$out/check"
"$out/check" "$1" "$out/plain.spv" "$out/paint.spv" "$out/plain.spv.new" "$out/paint.spv.new"
echo "iGPU deferred position reads"
"$out/check" "$1" "$out/plain.spv" "$out/paint.spv" "$out/plain.spv.deferred" "$out/paint.spv.deferred"
