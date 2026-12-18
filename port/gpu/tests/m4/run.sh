#!/usr/bin/env bash
# Run in tlg-dev. Each run builds in its own directory, so an earlier executable cannot mask a bad build.
set -euo pipefail
cd "$(dirname "$0")/../.."
out=$(mktemp -d)
trap 'rm -f "$out/replay" "$out/rules"; rmdir "$out"' EXIT
clang++ -std=c++23 -O1 -Wall -Inative tests/m4/rules.cpp native/render_core/frame_plan.cpp -o "$out/rules"
"$out/rules"
if [[ ${1:-} == --rules ]]; then exit 0; fi
clang++ -std=c++23 -O1 -fPIE -pie -Wall -Wno-nullability-completeness -Wno-missing-designated-field-initializers -Itests -Inative -I. -Ishadps4 tests/m4/replay.cpp native/render_core/frame_plan.cpp native/scene_replay/{pieces,memory}.cpp native/render_gpu/host_buffer.cpp shadps4/video_core/renderer_vulkan/vk_common.cpp -lzstd -lfmt -ldl -o "$out/replay"
export VK_LOADER_LAYERS_DISABLE='~implicit~'
[ "$#" -gt 0 ] || { echo "usage: tests/m4/run.sh DATASET [DATASET ...]" >&2; exit 2; }
for dataset do
    echo "fixture $dataset"
    python3 tests/m4/consumer.py "$out/replay" "$dataset"
done
