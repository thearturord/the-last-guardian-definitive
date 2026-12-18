#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Test the recorded S16 forward lists on a private GPU target. Run in tlg-dev.
set -euo pipefail
dataset="$(realpath "${1:?expected a scene replay directory}")"
cd "$(dirname "$0")/../.."
work="$(mktemp -d)"
trap 'rm -f -- "$work/forward"; rmdir "$work"' EXIT
clang++ -std=c++23 -O1 -Wall -Wno-nullability-completeness -Wno-missing-designated-field-initializers \
    -Itests -Inative -I. -Ishadps4 -DSHADOW_READER_OFFLINE -ffp-contract=off -fPIE -pie \
    tests/lighting/forward_draws.cpp native/render_gpu/host_buffer.cpp native/geometry_live/{facts,reader,gpu}.cpp \
    native/geometry_scene/*.cpp native/shadow_live/{facts,reader}.cpp native/shadow_scene/*.cpp \
    native/render_core/*.cpp native/scene_replay/memory.cpp \
    native/scene_replay/pieces.cpp shadps4/video_core/renderer_vulkan/vk_common.cpp -lzstd -lfmt -ldl -o "$work/forward"
VK_LOADER_LAYERS_DISABLE='~implicit~' "$work/forward" "$dataset" "${@:2}"
