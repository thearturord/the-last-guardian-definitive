#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# In tlg-dev under tlg-heavy. Pass the original cdb2ad36 SPIR-V.
set -euo pipefail
[[ $# == 1 ]]
gpu="$(cd "$(dirname "$0")/../.." && pwd)"
out=$(mktemp -d)
trap 'rm -rf -- "$out"' EXIT
clang++ -O2 -std=c++23 -I"$gpu" "$gpu/tests/m5/wet_elapse.cpp" -lvulkan -o "$out/check"
"$out/check" "$1" "$out/dry.spv"
spirv-val --target-env vulkan1.3 "$out/dry.spv"
