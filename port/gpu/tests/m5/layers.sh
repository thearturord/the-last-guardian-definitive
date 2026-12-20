#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Produce adjacent temporal-to-transparency outputs in a fresh directory.
set -euo pipefail
: "${TLG_HEAVY_HELD:?run through tlg-heavy}"
data=$(realpath -e "${1:?combined cave capture}")
lib=$(realpath -e "${2:?built GPU library}")
dest=$(realpath -m "${3:?output folder}")
mkdir "$dest"
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
cd "$(dirname "$0")/../.."
S21_LIBRARY="$lib" S21_PLAN_FILE="$work/plans" bash tests/m4/transparency.sh "$data"
clang++ -std=c++23 -O1 -fPIE -pie -Wall -Wno-nullability-completeness -Wno-missing-designated-field-initializers \
    -Itests -Itests/scene_replay -Inative -I. -Ishadps4 tests/m5/layers.cpp native/render_core/frame_plan.cpp native/scene_replay/{pieces,memory}.cpp \
    native/render_gpu/host_buffer.cpp shadps4/video_core/renderer_vulkan/vk_common.cpp -lzstd -lfmt -ldl -o "$work/layers"
VK_LOADER_LAYERS_DISABLE='~implicit~' "$work/layers" "$data" "$work/plans" "$dest"
