#!/usr/bin/env bash
# The display stage's offline tests (tlg-dev, from anywhere; under the shared heavy-work lock). Each run builds in its own folder.
#   run.sh --rules                 the planner, the command table and the interval contract (CPU only)
#   run.sh DATASET [DATASET ...]   the rules, then the connected GPU replay (display_replay.cpp) over recordings made with TLG_SCENE_CAPTURE_POST=1
#                                  and TLG_SCENE_CAPTURE_EFFECTS=1 (m4ref1, m4aoown1, s21cap2, s21cap3)
#   BLOOM=1 run.sh DATASET ...     first our bloom stage (tests/bloom/run.sh) over each dataset; Post 2 then reads its level zero (TLG_TEST_BLOOM_DIR)
#   DISPLAY_LIBRARY=/path/to/libtlggpu.so loads the post, bloom and display planners through live.sh. Use the same lock as native_replay.sh.
#   run.sh --gate DATASET [...]    the same, then the table spoiled on purpose (commands.h Fault 1, 2, 4, 8, 16) over the first dataset: each run has
#                                  to fail at the picture and nowhere else. Ends with "PASS display stage gate" or "FAIL ..."
set -euo pipefail
lib=""
if [[ -n ${DISPLAY_LIBRARY:-} ]]; then lib=$(realpath -e "$DISPLAY_LIBRARY"); fi
cd "$(dirname "$0")/../../.."
out=$(mktemp -d)
trap 'rm -rf -- "$out"' EXIT
clang++ -std=c++23 -O1 -Wall -Werror -Inative tests/m4/display_stage/rules.cpp native/render_core/frame_plan.cpp -o "$out/rules"
"$out/rules"
if [[ ${1:-} == --rules ]]; then exit 0; fi
gate=""; [[ ${1:-} == --gate ]] && { gate=1; shift; }
[ "$#" -gt 0 ] || { echo "usage: tests/m4/display_stage/run.sh --rules | [--gate] DATASET..." >&2; exit 2; }
if [[ -z "$lib" ]]; then
clang++ -std=c++23 -O1 -fPIE -pie -Wall -Wno-nullability-completeness -Wno-missing-designated-field-initializers -Itests -Itests/scene_replay -Inative -I. -Ishadps4 \
    tests/m4/display_stage/display_replay.cpp native/render_core/frame_plan.cpp native/scene_replay/{pieces,memory}.cpp native/render_gpu/host_buffer.cpp \
    shadps4/video_core/renderer_vulkan/vk_common.cpp -lzstd -lfmt -ldl -o "$out/display_replay"
fi
replay_display() {
    if [[ -n "$lib" ]]; then
        CASE=display_stage bash tests/scene_replay/live.sh "$1" "$lib"
    else
        "$out/display_replay" "$1"
    fi
}
replay_bloom() {
    if [[ -n "$lib" ]]; then
        CASE=bloom_stage bash tests/scene_replay/live.sh "$1" "$lib"
    else
        bash tests/bloom/run.sh "$1"
    fi
}
unset BUILT CORRUPT
export VK_LOADER_LAYERS_DISABLE='~implicit~'
rc=0
first_bloom=""
for dataset do
    echo "dataset $dataset"
    if [ -n "${BLOOM:-}" ]; then
        export TLG_TEST_BLOOM_DIR="$out/bloom-$(basename "$dataset")"
        mkdir -p "$TLG_TEST_BLOOM_DIR"
        [ -n "$first_bloom" ] || first_bloom="$TLG_TEST_BLOOM_DIR"
        if ! replay_bloom "$dataset" > "$out/bloom.txt" 2>&1; then
            cat "$out/bloom.txt" >&2
            exit 1
        fi
        echo "  bloom: $(grep -E '^(PASS|FAIL)' "$out/bloom.txt" | tail -1 | cut -c1-160)"
    fi
    replay_display "$dataset" | tee "$out/display.txt"
    if [[ -n "$lib" ]]; then
        grep -Fxq 'Library display planners: TlgDisplayStagesV1' "$out/display.txt"
        export BUILT=1
    fi
    if [[ -n "$gate" ]]; then
        case "$(basename "$dataset")" in
            m4ref1|m4aoown1) expected=5 ;;
            s21cap2) expected=3 ;;
            s21cap3) expected=4 ;;
            *) echo "No pinned coverage for $dataset" >&2; exit 1 ;;
        esac
        grep -q "^PASS the display stage .* $expected displays connected byte for byte (T links $expected)," "$out/display.txt" ||
            { echo "FAIL incomplete display coverage: $dataset" >&2; exit 1; }
    fi
done
[ -n "$gate" ] || exit "$rc"
[ "$rc" = 0 ] || { echo "FAIL display stage gate: the replay itself failed"; exit 1; }
unset CORRUPT
# (the spoiled runs replay the first dataset: its own bloom, never the last dataset's)
if [ -n "$first_bloom" ]; then export TLG_TEST_BLOOM_DIR="$first_bloom"; else unset TLG_TEST_BLOOM_DIR; fi
declare -A expect=([1]='SMAA blend \(S\)' [2]='SMAA blend \(S\)' [4]='HDR conversion \(display\)' [8]='HDR conversion \(display\)' [16]='post 2 \(T\)')
declare -A earlier=([1]='SMAA (edges|weights)' [2]='SMAA (edges|weights)' [4]='SMAA|post 2' [8]='SMAA|post 2' [16]='SMAA')
for spoil in 1 2 4 8 16; do
    src=0; CORRUPT=$spoil replay_display "$1" > "$out/spoiled-$spoil.txt" 2>&1 || src=$?
    at="$(grep -E "^FAIL the picture, .*, ${expect[$spoil]}: " "$out/spoiled-$spoil.txt" | head -1 || true)"
    other="$(grep -E '^FAIL ' "$out/spoiled-$spoil.txt" | grep -vE '^FAIL the picture, |^FAIL with the display stage over ' || true)"
    other+="$(grep -E "^FAIL the picture, .*, (${earlier[$spoil]})" "$out/spoiled-$spoil.txt" || true)"
    if [ "$src" = 1 ] && [ -n "$at" ] && [ -z "$other" ]; then
        echo "ok    spoiled ($spoil) is refused: ${at#FAIL } ($(grep -c '^FAIL the picture, ' "$out/spoiled-$spoil.txt") pictures)"
    else
        echo "FAIL  spoiled ($spoil) was not refused for its picture alone (rc $src): $(echo "$other" | head -3 | tr '\n' ';')"; rc=1
    fi
done
[ "$rc" = 0 ] && echo "PASS display stage gate" || echo "FAIL display stage gate"
exit "$rc"
