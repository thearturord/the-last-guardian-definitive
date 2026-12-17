#!/usr/bin/env bash
# The permanent check of the native passes (tlg-dev distrobox): native_replay.sh [LIBRARY]. Runs the built library itself over recorded cave data, with the GPU and without the game:
# takeover, the GPU's own count, every injected failure and the return from it, contents that arrive late, the picture against the game's. Where it passes it leaves
# out/native-replay/<sha256 of the library>; testdata/gbuffer-own/run.sh starts no game with a library that has none.
# A native pass is a folder native/*_live with an own.cpp. Each needs a case here, or stands in `missing` with what is not covered. A new pass without either fails.
# DATASET: another dataset than scene-replay/two1 (proprietary data: it stays in testdata, outside the repository).
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"; gpu="$(cd "$here/.." && pwd)"; lib="${1:-$gpu/../out/gpu/libtlggpu.so}"; out="$gpu/../out/native-replay"; mkdir -p "$out"
data="${DATASET:-$(cd "$gpu/../../../.." && pwd)/testdata/scene-replay/two1}"
declare -A cases=([shadow_live]="scene_replay/live.sh") spoils=([shadow_live]="1 2") missing=([geometry_live]="the G-buffer: picture and plan offline (scene_replay/gbuffer.sh), its path in the library only in a launch")
sum="$(sha256sum "$lib" | cut -d' ' -f1)"; mark="$out/$sum"; rm -f "$mark"; bad=0; said=""
for own in "$gpu"/native/*_live/own.cpp; do
    pass="$(basename "$(dirname "$own")")"
    if [ -n "${cases[$pass]:-}" ]; then
        rc=0; bash "$here/${cases[$pass]}" "$data" "$lib" > "$out/$pass.txt" 2>&1 || rc=$?
        last="$(grep -E '^(PASS|FAIL) ' "$out/$pass.txt" | tail -1)"
        if [ "$rc" = 0 ] && [[ "$last" == PASS* ]]; then echo "ok    $pass: $last"; else bad=1; echo "FAIL  $pass (rc $rc): $(grep -m5 '^FAIL' "$out/$pass.txt" | tr '\n' ';')"; fi
        said+="$pass $last"$'\n'
        # and is this check able to say no: each picture spoiled on purpose has to end it, at the picture and nowhere else
        for spoil in ${spoils[$pass]:-}; do
            rc=0; CORRUPT=$spoil bash "$here/${cases[$pass]}" "$data" "$lib" > "$out/$pass-spoiled-$spoil.txt" 2>&1 || rc=$?
            at="$(grep -E '^FAIL the picture, ' "$out/$pass-spoiled-$spoil.txt" | head -1)"; other="$(grep -E '^FAIL ' "$out/$pass-spoiled-$spoil.txt" | grep -vcE '^FAIL (the picture, |with )' || true)"
            if [ "$rc" = 1 ] && [ -n "$at" ] && [ "$other" = 0 ]; then echo "ok    $pass spoiled ($spoil) is refused: ${at#FAIL }"; said+="$pass spoiled $spoil refused"$'\n'
            else bad=1; echo "FAIL  $pass spoiled ($spoil) was not refused for its picture (rc $rc, other failures $other)"; fi
        done
    elif [ -n "${missing[$pass]:-}" ]; then echo "OPEN  $pass has no case: ${missing[$pass]}"; said+="$pass OPEN ${missing[$pass]}"$'\n'
    else bad=1; echo "FAIL  $pass is a native pass without a case: write one over scene_replay/library.h"; fi
done
# the recorder of whole dispatches, through this library: a launch that is to bring the lighting home must not find out then that it does not work
rc=0; bash "$here/scene_replay/tap.sh" "$data" "$lib" > "$out/tap.txt" 2>&1 || rc=$?
last="$(grep -E '^(PASS|FAIL) whole' "$out/tap.txt" | tail -1)"; said+="recorder $last"$'\n'
if [ "$rc" = 0 ] && [[ "$last" == PASS* ]]; then echo "ok    recorder: $last"; else bad=1; echo "FAIL  recorder (rc $rc): $(grep -m5 -E '^FAIL|error:' "$out/tap.txt" | tr '\n' ';')"; fi
[ "$bad" = 0 ] || { echo "FAIL native replay of ${sum:0:8}"; exit 1; }
printf '%s' "$said" > "$mark"; echo "PASS native replay of ${sum:0:8}"
