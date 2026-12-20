#!/usr/bin/env bash
# The permanent check of the native passes (tlg-dev distrobox): native_replay.sh [LIBRARY]. Runs the built library itself over recorded cave data, with the GPU and without the game:
# takeover, the GPU's own count, every injected failure and the return from it, contents that arrive late, the picture against the game's. Where it passes it leaves
# out/native-replay/<sha256 of the library>; testdata/gbuffer-own/run.sh starts no game with a library that has none.
# A native pass is a folder native/*_live with an own.cpp. Each needs a case here. One without a case is OPEN, and then there is no stamp: what was not tried has not passed.
# Display shares the post library. It has a separate required replay over m4ref1, with no claim about live presentation.
# native_replay.sh --accepted LIBRARY (anywhere, at once): may a launch load it? Only with a stamp of these very tests that says PASS for every pass and the recorder and `refused` for every
# picture spoiled on purpose. An older gate's stamp does not count: until ac9adba5 it let pictures pass that were not the game's.
# DATASET: another dataset than scene-replay/two1 (proprietary data: it stays in testdata, outside the repository).
set -euo pipefail
# No externally supplied alternate pictures may serve as a launch stamp.
unset TLG_M5_POST_MATCH TLG_M5_FORWARD_CHAIN TLG_M5_SCENE_OUT TLG_M5_MATCHED
unset TLG_M5_TAIL_REFERENCE TLG_REPLAY_CHAIN TLG_PUBLISHED_REFERENCE
accepted=""; [ "${1:-}" = --accepted ] && { accepted=1; shift; }
here="$(cd "$(dirname "$0")" && pwd)"; gpu="$(cd "$here/.." && pwd)"; lib="${1:-$gpu/../out/gpu/libtlggpu.so}"; out="$gpu/../out/native-replay"; mkdir -p "$out"
data="${DATASET:-$(cd "$gpu/../../../.." && pwd)/testdata/scene-replay/two1}"
declare -A cases=([shadow_live]="live" [geometry_live]="gbuffer_live" [lighting_live]="lighting_live" [occlusion_live]="occlusion_live" [fog_live]="fog_live" [post_live]="post_live")
declare -A spoils=([shadow_live]="1 2" [geometry_live]="1 2 4 8" [lighting_live]="1" [occlusion_live]="1 2" [fog_live]="1 2 4" [post_live]="1 2 4 8 16 32 64") # (what CORRUPT means is the case's: a light; the faults of geometry_live/plan.h, which reach all seven targets between them)
sum="$(sha256sum "$lib" | cut -d' ' -f1)"; mark="$out/$sum"
tests="$(cd "$here" && cat native_replay.sh m5/published.h m4/post_links.h m4/{finish.h,replay.cpp,run.sh,temporal_report.py,test_temporal_report.py} ../native/frame_passes/{fullscreen,temporal,depth_stage}.h ../native/geometry_live/{leading_scene.h,forward_scene.h,forward_gpu.h} ../native/fog_live/issue.h ../native/frame_passes/private_issue.h scene_replay/* common/* bloom/bloom_replay.cpp m4/post_own/post_stage.cpp m4/display_stage/{run.sh,rules.cpp,display_replay.cpp,gpu.h} m4/sweep.h ../native/display_stage/*.h ../native/post_live/{api,stage,plan}.h ../native/render_gpu/plan_barriers.h lighting/{port.cpp,deferred.cpp,access_check.h,shots.h,forward_draws.cpp,forward_scene.h,leading_scene.h,forward_draws.sh} vulkan_trace/lighting_push.h | sha256sum | cut -d' ' -f1)"
display_spoils=(1 2 4 8 16)
wanted() { # the stamp's lines, each at its start
    echo "tests $tests"; echo "recorder PASS"; echo "fog_connected PASS"; echo "private_issue PASS"
    echo "display_stage PASS TlgDisplayStagesV1 m4ref1 5"
    echo "temporal PASS m4ref1 6 history 5"
    for s in "${display_spoils[@]}"; do echo "display_stage spoiled $s refused"; done
    if [[ "${TLG_FORWARD_COLOUR:-0}" == 1 || "${TLG_FORWARD_COLOUR:-0}" == check ]]; then echo "sorted_colour PASS"; fi
    if [[ "${TLG_FORWARD_LEADING:-0}" == 1 || "${TLG_FORWARD_LEADING:-0}" == check ]]; then echo "leading_colour PASS"; fi
    for own in "$gpu"/native/*_live/own.cpp; do
        p="$(basename "$(dirname "$own")")"; echo "$p PASS"
        [ -n "${spoils[$p]:-}" ] || echo "$p has nothing spoiled on purpose"
        for s in ${spoils[$p]:-}; do echo "$p spoiled $s refused"; done
    done
}
if [ -n "$accepted" ]; then
    [ -s "$mark" ] || { echo "library ${sum:0:8} has not passed the offline replay: tests/native_replay.sh in tlg-dev first"; exit 1; }
    while read -r line; do grep -q "^$line" "$mark" || { echo "library ${sum:0:8}: its offline replay does not say \"$line\" (older tests, or something not covered): tests/native_replay.sh in tlg-dev again"; exit 1; }; done < <(wanted)
    exit 0
fi
rm -f "$mark"; bad=0; open=0; said="tests $tests"$'\n'"dataset $(basename "$data") $(cat "$data"/{dataset.json,frames.jsonl,dispatches.jsonl} | sha256sum | cut -d' ' -f1)"$'\n'
for own in "$gpu"/native/*_live/own.cpp; do
    pass="$(basename "$(dirname "$own")")"
    if [ -n "${cases[$pass]:-}" ]; then
        case_data="$data"
        if [ "$pass" = lighting_live ]; then
            case_data="${LIGHT_DATASET:-$(dirname "$data")/light11}"
            said+="lighting_dataset $(basename "$case_data") $(cat "$case_data"/{dataset.json,frames.jsonl,dispatches.jsonl} | sha256sum | cut -d' ' -f1)"$'\n'
        elif [ "$pass" = post_live ]; then
            case_data="$(dirname "$data")/m4ref1"
            said+="post_dataset $(basename "$case_data") $(cat "$case_data"/{dataset.json,frames.jsonl,dispatches.jsonl} | sha256sum | cut -d' ' -f1)"$'\n'
        elif [ "$pass" = occlusion_live ]; then # (a recording that holds the stage's four dispatches whole, with both blurs)
            case_data="${OCCLUSION_DATASET:-$(dirname "$data")/m4ref1}"
            said+="occlusion_dataset $(basename "$case_data") $(cat "$case_data"/{dataset.json,frames.jsonl,dispatches.jsonl} | sha256sum | cut -d' ' -f1)"$'\n'
        elif [ "$pass" = fog_live ]; then # (a recording that holds the fog volume and its two followers whole: m4fog1; m4ref1 has the volume only)
            case_data="${FOG_DATASET:-$(dirname "$data")/m4fog1}"
            said+="fog_dataset $(basename "$case_data") $(cat "$case_data"/{dataset.json,frames.jsonl,dispatches.jsonl} | sha256sum | cut -d' ' -f1)"$'\n'
        fi
        rc=0; CASE="${cases[$pass]}" bash "$here/scene_replay/live.sh" "$case_data" "$lib" > "$out/$pass.txt" 2>&1 || rc=$?
        last="$(grep -E '^(PASS|FAIL) ' "$out/$pass.txt" | tail -1)"
        if [ "$rc" = 0 ] && [[ "$last" == PASS* ]]; then echo "ok    $pass: $last"; else bad=1; echo "FAIL  $pass (rc $rc): $(grep -m5 '^FAIL' "$out/$pass.txt" | tr '\n' ';')"; fi
        said+="$pass $last"$'\n'
        if [ "$pass" = fog_live ]; then
            if grep -Fxq 'private issue: graphics draw, graphics dispatch and async dispatch rollback passed' "$out/$pass.txt"; then
                said+="private_issue PASS"$'\n'
            else
                echo "FAIL  missing graphics and async rollback proof"
                bad=1
            fi
            if grep -Eq '^connected fog: ([6-9]|[1-9][0-9]+) frames, 3 private discards recovered, 3 omitted barriers detected$' "$out/$pass.txt"; then
                said+="fog_connected PASS"$'\n'
            else
                echo "FAIL  fog_live needs the complete chain, rollback and three barrier controls"
                bad=1
            fi
        fi
        # and is this check able to say no: each picture spoiled on purpose has to end it, at the picture and nowhere else
        for spoil in ${spoils[$pass]:-}; do
            rc=0; CASE="${cases[$pass]}" BUILT=1 CORRUPT=$spoil bash "$here/scene_replay/live.sh" "$case_data" "$lib" > "$out/$pass-spoiled-$spoil.txt" 2>&1 || rc=$?
            # Read the first mismatch without a pipe that can kill grep on a long diagnostic.
            report="$out/$pass-spoiled-$spoil.txt"
            at="$(grep -m1 -E '^FAIL the picture, ' "$report" || test "$?" = 1)"
            other="$(awk '/^FAIL / && !/^FAIL (the picture, |with )/ {n++} END {print n+0}' "$report")"
            if [ "$rc" = 1 ] && [ -n "$at" ] && [ "$other" = 0 ]; then echo "ok    $pass spoiled ($spoil) is refused: ${at#FAIL }"; said+="$pass spoiled $spoil refused"$'\n'
            else bad=1; echo "FAIL  $pass spoiled ($spoil) was not refused for its picture (rc $rc, other failures $other)"; fi
        done
    else open=1; echo "OPEN  $pass is a native pass without a case: write one over scene_replay/library.h"; fi
done
# Exercise the exact library that is being stamped. Refuse an incomplete
# report even if the driver returned success.
display_log="$out/display_stage.txt"
if DISPLAY_LIBRARY="$(realpath -e "$lib")" BLOOM=1 bash "$here/m4/display_stage/run.sh" --gate "$(dirname "$data")/m4ref1" > "$display_log" 2>&1 &&
    grep -Fxq 'Library display planners: TlgDisplayStagesV1' "$display_log" &&
    grep -q '^PASS the display stage .* 5 displays connected byte for byte (T links 5),' "$display_log" &&
    grep -Fxq 'PASS display stage gate' "$display_log"; then
    said+="display_stage PASS TlgDisplayStagesV1 m4ref1 5"$'\n'
    echo 'ok    display_stage: 5 connected displays using the library planners'
    for spoil in "${display_spoils[@]}"; do
        if grep -q "^ok    spoiled ($spoil) is refused: the picture," "$display_log"; then
            said+="display_stage spoiled $spoil refused"$'\n'
            echo "ok    display_stage spoiled ($spoil) is refused"
        else
            echo "FAIL  display_stage missing control $spoil"
            bad=1
        fi
    done
else
    echo 'FAIL  display_stage needs the complete library replay and all five controls'
    tail -10 "$display_log"
    bad=1
fi
# the recorder of whole dispatches, through this library: a launch that is to bring the lighting home must not find out then that it does not work
rc=0; bash "$here/scene_replay/tap.sh" "$data" "$lib" > "$out/tap.txt" 2>&1 || rc=$?
last="$(grep -E '^(PASS|FAIL) whole' "$out/tap.txt" | tail -1)"; said+="recorder $last"$'\n'
if [ "$rc" = 0 ] && [[ "$last" == PASS* ]]; then echo "ok    recorder: $last"; else bad=1; echo "FAIL  recorder (rc $rc): $(grep -m5 -E '^FAIL|error:' "$out/tap.txt" | tr '\n' ';')"; fi
[ "$bad" = 0 ] || { echo "FAIL native replay of ${sum:0:8}"; exit 1; }
[ "$open" = 0 ] || { echo "OPEN native replay of ${sum:0:8}: not everything is covered, no stamp"; exit 3; }
# S16 shares the geometry module. Additionally require the dynamic native
# encoder, 8 output planes, real shader keys and draw veto over the S16 set.
if [[ "${TLG_FORWARD_COLOUR:-0}" == 1 || "${TLG_FORWARD_COLOUR:-0}" == check ]]; then
    sorted_data="${FORWARD_DATASET:-$(dirname "$data")/m4s16inputs}"
    bash "$here/lighting/forward_draws.sh" "$sorted_data" > "$out/sorted_colour.txt" 2>&1 || { tail -12 "$out/sorted_colour.txt"; exit 1; }
    last="$(grep '^PASS S16 reference and private scene 12 frames, omitted 12, wrong blend 12, stale scene 11$' "$out/sorted_colour.txt")"
    echo "ok    sorted_colour: $last"
    said+="sorted_colour PASS $last"$'\n'
fi
if [[ "${TLG_FORWARD_LEADING:-0}" == 1 || "${TLG_FORWARD_LEADING:-0}" == check ]]; then
    leading_data="${LEADING_DATASET:-$(dirname "$data")/m4s16leading}"
    bash "$here/lighting/forward_draws.sh" "$leading_data" --leading-scene > "$out/leading_colour.txt" 2>&1 || { tail -12 "$out/leading_colour.txt"; exit 1; }
    grep -Fxq 'leading S16 reference 12 frames, omitted 12, stale scene 11' "$out/leading_colour.txt"
    grep -q '^PASS S16 leading scene pixels only,' "$out/leading_colour.txt"
    echo "ok    leading_colour: 12 frames, 12 omissions and 11 stale controls (pixels only)"
    said+="leading_colour PASS pixels only"$'\n'
fi
# S20 shares the post client. Supplement the library gate with the
# independent GPU replay of recorded colour, history and alias vetoes.
python3 -B "$here/m4/test_temporal_report.py"
bash "$here/m4/run.sh" "$(dirname "$data")/m4ref1" > "$out/temporal.txt" 2>&1 || { tail -12 "$out/temporal.txt"; exit 1; }
grep -q '^SMAA 6 frames, temporal colour exact, history links 5,' "$out/temporal.txt"
said+="temporal PASS m4ref1 6 history 5"$'\n'
echo 'ok    temporal: 6 exact, 5 history links, input/output alias refused'
printf '%s' "$said" > "$mark"; echo "PASS native replay of ${sum:0:8}"
