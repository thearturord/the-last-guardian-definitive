#!/usr/bin/env bash
# From the project root in tlg-dev, under the normal heavy-work lock.
set -euo pipefail
data=$(realpath -e "${1:?supply m4ref1}")
extra=()
if [[ $# == 2 ]]; then extra+=("$(realpath -e "$2")"); fi
[[ $# == 1 || $# == 2 ]] || exit 2
cd "$(dirname "$0")/../.."
out=$(mktemp -d)
trap 'rm -rf -- "$out"' EXIT
clang++ -std=c++23 -O1 -fPIE -pie -Wall -Wno-nullability-completeness -Wno-missing-designated-field-initializers \
    -Itests -Itests/scene_replay -Inative -I. -Ishadps4 tests/m5/picture.cpp native/scene_replay/{pieces,memory}.cpp \
    native/render_gpu/host_buffer.cpp shadps4/video_core/renderer_vulkan/vk_common.cpp -lzstd -lfmt -ldl -o "$out/picture"
VK_LOADER_LAYERS_DISABLE='~implicit~' "$out/picture" "$data" "${extra[@]}"
