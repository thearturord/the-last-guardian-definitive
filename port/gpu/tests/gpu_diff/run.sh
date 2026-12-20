#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../.."
d="$(mktemp -d)"
trap 'rm -rf "$d"' EXIT
glslangValidator -V --quiet --target-env vulkan1.3 --vn DEPTH_DIFF native/render_gpu/depth_diff.comp -o "$d/compare.h"
clang++ -std=c++23 -O1 -Wno-nullability-completeness -Itests -Inative -I. -Ishadps4 -I"$d" \
 tests/gpu_diff/main.cpp native/render_gpu/host_buffer.cpp native/render_core/image_diff.cpp \
 shadps4/video_core/renderer_vulkan/vk_common.cpp -ldl -o "$d/test"
VK_LOADER_LAYERS_DISABLE='~implicit~' "$d/test" "$@"
