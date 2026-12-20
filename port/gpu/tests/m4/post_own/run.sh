#!/usr/bin/env bash
# The post stage's offline tests (tlg-dev, from anywhere; under the shared heavy-work lock). Each run builds in its own folder.
#   run.sh --rules                 the planner, the stage table and the interval declaration (CPU only)
#   run.sh DATASET [DATASET ...]   the rules, then the GPU replay of depth of field, Post 1 and Post 2 from the stage table over recordings made
#                                  with TLG_SCENE_CAPTURE_POST=1 (m4ref1, m4aoown1, s21cap2, s21cap3)
#   run.sh --gate DATASET [...]    the same, then the table spoiled on purpose (stage.h Fault 1, 2, 4, 8) over the first dataset: each run has to
#                                  fail at the picture and nowhere else. Ends with "PASS post stage gate" or "FAIL ..."
#   CORRUPT=1|2|4|8 run.sh DATASET one spoiled run by hand
set -euo pipefail
cd "$(dirname "$0")/../../.."
out=$(mktemp -d)
trap 'rm -rf -- "$out"' EXIT
clang++ -std=c++23 -O1 -Wall -Werror -Inative tests/m4/post_own/rules.cpp native/render_core/frame_plan.cpp -o "$out/rules"
"$out/rules"
if [[ ${1:-} == --rules ]]; then exit 0; fi
gate=""; [[ ${1:-} == --gate ]] && { gate=1; shift; }
[ "$#" -gt 0 ] || { echo "usage: tests/m4/post_own/run.sh --rules | [--gate] DATASET..." >&2; exit 2; }
clang++ -std=c++23 -O1 -fPIE -pie -Wall -Wno-nullability-completeness -Wno-missing-designated-field-initializers -Itests -Itests/scene_replay -Inative -I. -Ishadps4 \
    tests/m4/post_own/post_stage.cpp native/render_core/frame_plan.cpp native/scene_replay/{pieces,memory}.cpp native/render_gpu/host_buffer.cpp \
    shadps4/video_core/renderer_vulkan/vk_common.cpp -lzstd -lfmt -ldl -o "$out/post_stage"
export VK_LOADER_LAYERS_DISABLE='~implicit~'
rc=0
for dataset do
    echo "dataset $dataset"
    "$out/post_stage" "$dataset" || rc=$?
done
[ -n "$gate" ] || exit "$rc"
[ "$rc" = 0 ] || { echo "FAIL post stage gate: the replay itself failed"; exit 1; }
unset CORRUPT
for spoil in 1 2 4 8; do
    src=0; CORRUPT=$spoil "$out/post_stage" "$1" > "$out/spoiled-$spoil.txt" 2>&1 || src=$?
    at="$(grep -E '^FAIL the picture, ' "$out/spoiled-$spoil.txt" | head -1)"
    other="$(grep -E '^FAIL ' "$out/spoiled-$spoil.txt" | grep -vE '^FAIL the picture, |^FAIL with the post stage over ' || true)"
    if [ "$src" = 1 ] && [ -n "$at" ] && [ -z "$other" ]; then
        echo "ok    spoiled ($spoil) is refused: ${at#FAIL } ($(grep -c '^FAIL the picture, ' "$out/spoiled-$spoil.txt") pictures)"
    else
        echo "FAIL  spoiled ($spoil) was not refused for its picture alone (rc $src): $(echo "$other" | head -3 | tr '\n' ';')"; rc=1
    fi
done
[ "$rc" = 0 ] && echo "PASS post stage gate" || echo "FAIL post stage gate"
exit "$rc"
