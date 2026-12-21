#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# In tlg-dev under tlg-heavy. Private cave dataset, then optional path for the generated module.
set -euo pipefail
[[ $# == 1 || $# == 2 ]]
gpu="$(cd "$(dirname "$0")/../.." && pwd)"
out=$(mktemp -d)
trap 'rm -rf -- "$out"' EXIT
clang++ -std=c++23 -O2 -Wno-nullability-completeness -I"$gpu/tests" -I"$gpu/native" -I"$gpu" -I"$gpu/shadps4" \
    "$gpu/tests/m5/feathers.cpp" "$gpu"/native/scene_replay/{pieces,memory}.cpp \
    "$gpu/native/render_gpu/host_buffer.cpp" "$gpu/shadps4/video_core/renderer_vulkan/vk_common.cpp" \
    -lzstd -lfmt -ldl -o "$out/check"
"$out/check" "$1" "$out/program.spv"
spirv-val --target-env vulkan1.3 "$out/program.spv"
if [[ $# == 2 ]]; then
    [[ ! -e "$2" ]]
    cp "$out/program.spv" "$2"
fi
