#!/usr/bin/env bash
# The final regression of an M4 change (tlg-dev): the permanent replay gate and tests/m4/run.sh over every accepted recording, side by side.
#   regression.sh [FIXTURE[:live][:facing][:ao][:post] ...]
# :live requires the recording's sphere dispatches and SMAA plans to be ours (M4_REQUIRE_LIVE=1), :facing its facing dispatches too
# (M4_REQUIRE_FACING=1), :ao the occlusion's tile cull in every frame (M4_REQUIRE_AO=1),
# :post the ten post and blur programs whole in every frame (M4_REQUIRE_POST=1, tests/m4/post.md). Without arguments: the seven recordings below
# (m4live5 and m4ao1 ran the facing cull as a group of 1,024, m4live2 and 3 its first version; m4ao1 holds the occlusion's tile cull). It only compares pictures and bytes and measures no speed.
#   JOBS=4       recordings at a time (1 to 8). The gate runs beside them and is not counted.
#   GATE=0       without tests/native_replay.sh (then no launch stamp is made)
#   M4_LIBRARY   the library, default ../out/gpu-shadow/libtlggpu.so
#   FIXTURES     the folder of the recordings, default testdata/scene-replay
#   LOGS, TAG    one log each: LOGS/TAG-<fixture>.log and LOGS/TAG-gate.log, each ending in its own "exit N"
# What the runs share. Every run.sh builds and works in its own mktemp folder with its own TLG_USER_DIR, consumer.py in its own folder
# under out/scene-replay, and the recordings are only read. Shared and written: out/scene-replay/gbuffer, which gbuffer.sh removes and
# builds again when a source is newer. It is built here once, before anything starts, so no run finds it stale. The gate writes fixed
# names under out/scene-replay and out/native-replay: one gate at a time, so never two of these scripts on one checkout at once.
# Under load the gate's own time limits are nearer (live.sh 400 s and tap.sh 200 s a program): where the gate fails here for time alone,
# run tests/native_replay.sh by itself. Every run opens its own Vulkan device and holds a recording's pieces: lower JOBS if memory is short.
set -uo pipefail
cd "$(dirname "$0")/../.."
lib="${M4_LIBRARY:-../out/gpu-shadow/libtlggpu.so}"; fixtures="${FIXTURES:-../../../../testdata/scene-replay}"
logs="${LOGS:-../../../../testdata/graph-boundaries}"; tag="${TAG:-m4-regression}"; jobs="${JOBS:-4}"
[ "$#" -gt 0 ] || set -- m4groups4 m4groups5 m4live1:live m4live2:live:facing m4live3:live:facing m4live5:live:facing m4ao1:live:facing:ao m4ref1:ao:post m4fog1
[[ "$jobs" =~ ^[1-8]$ ]] || { echo "JOBS is 1 to 8" >&2; exit 2; }
[ -f "$lib" ] || { echo "no library: $lib" >&2; exit 2; }
[ -d "$logs" ] || { echo "no folder for the logs: $logs" >&2; exit 2; }
declare -A seen=()
for item do
    name="${item%%:*}"
    [[ "$name" =~ ^[A-Za-z0-9_.-]+$ ]] && [ -f "$fixtures/$name/dataset.json" ] || { echo "no recording: $name" >&2; exit 2; }
    [ -z "${seen[$name]:-}" ] || { echo "twice: $name (one log each)" >&2; exit 2; }
    seen[$name]=1
    for scope in $(tr ':' ' ' <<< "${item#"$name"}"); do
        [ "$scope" = live ] || [ "$scope" = facing ] || [ "$scope" = ao ] || [ "$scope" = post ] || { echo "$name: unknown scope $scope" >&2; exit 2; }
    done
done
# The one program all of them share: made now, alone.
bash tests/scene_replay/gbuffer.sh --build || { echo "FAIL the G-buffer replay does not build" >&2; exit 1; }

declare -A what=() # pid -> name
active=0; failed=()
trap 'kill "${!what[@]}" 2>/dev/null; exit 130' INT TERM
finish() { # one of them has ended
    local pid rc=0
    wait -n -p pid "${!what[@]}" || rc=$?
    [ -n "${pid:-}" ] || return 0
    local name="${what[$pid]}"; unset "what[$pid]"
    [ "$name" = gate ] || active=$((active - 1))
    if [ "$rc" = 0 ]; then echo "ok    $name"; else failed+=("$name"); echo "FAIL  $name (exit $rc): $logs/$tag-$name.log"; fi
}
if [ "${GATE:-1}" != 0 ]; then
    ( rc=0; bash tests/native_replay.sh "$lib" > "$logs/$tag-gate.log" 2>&1 || rc=$?; echo "exit $rc" >> "$logs/$tag-gate.log"; exit "$rc" ) &
    what[$!]=gate
fi
for item do
    name="${item%%:*}"; scopes=":${item#"$name"}:"; log="$logs/$tag-$name.log"
    while [ "$active" -ge "$jobs" ]; do finish; done
    require=()
    [[ "$scopes" == *:live:* || "$scopes" == *:facing:* ]] && require+=(M4_REQUIRE_LIVE=1)
    [[ "$scopes" == *:facing:* ]] && require+=(M4_REQUIRE_FACING=1)
    [[ "$scopes" == *:ao:* ]] && require+=(M4_REQUIRE_AO=1)
    [[ "$scopes" == *:post:* ]] && require+=(M4_REQUIRE_POST=1)
    ( rc=0
      env -u M4_REQUIRE_LIVE -u M4_REQUIRE_FACING -u M4_REQUIRE_AO -u M4_REQUIRE_POST -u M4_LIVE_ONLY M4_LIBRARY="$lib" "${require[@]}" bash tests/m4/run.sh "$fixtures/$name" > "$log" 2>&1 || rc=$?
      echo "exit $rc" >> "$log"; exit "$rc" ) &
    what[$!]="$name"; active=$((active + 1))
done
while [ "${#what[@]}" -gt 0 ]; do finish; done
if [ "${#failed[@]}" = 0 ]; then echo "PASS M4 regression: $# recordings$([ "${GATE:-1}" != 0 ] && echo ' and the gate')"; exit 0; fi
echo "FAIL M4 regression: ${failed[*]}"; exit 1
