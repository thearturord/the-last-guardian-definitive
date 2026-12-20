#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Run in tlg-dev under tlg-heavy. A is the captured game commands on the
# recorded post inputs. B uses the native library on that same recording.
# Both must equal each HDR reference, including its position in the burst.
set -euo pipefail
: "${TLG_HEAVY_HELD:?run through tlg-heavy}"
here=$(cd "$(dirname "$0")" && pwd)
data=$(realpath -e "${1:?dataset}")
unset TLG_REPLAY_CHAIN TLG_M5_MATCHED TLG_M5_POST_MATCH
if [[ $# != 2 && !( ( $# == 3 || $# == 4 ) && $3 == --layers ) ]]; then exit 2; fi
pairs=$(python3 - "$data/dataset.json" <<'PY3'
import json,sys
d=json.load(open(sys.argv[1]))
print(d['bursts']*(d['frames_a_burst']-1))
PY3
)
lib=$(realpath -e "${2:?libtlggpu.so}")
out=$(mktemp -d)
trap 'rm -rf -- "$out"' EXIT
unset CORRUPT BUILT TLG_TEST_BLOOM_DIR
sha256sum "$data"/{dataset.json,dispatches.jsonl,frames.jsonl,pieces} "$lib" >"$out/identity"
cat "$out/identity"
extra=()
if [[ $# -ge 3 ]]; then
    python3 -B "$here/coverage_m5.py" "$data" --layers
    if [[ $# == 4 ]]; then
        handoff=$(realpath -e "$4")
        cmp "$out/identity" "$handoff/inputs"
        export TLG_M5_MATCHED=1
        TLG_REPLAY_CHAIN="$handoff" bash "$here/layers.sh" "$data" "$lib" "$out/layers"
    else
        bash "$here/layers.sh" "$data" "$lib" "$out/layers"
    fi
    extra=("$out/layers")
else
    python3 -B "$here/coverage_m5.py" "$data"
fi
bash "$here/picture.sh" "$data" "${extra[@]}" | tee "$out/a"
grep -Fxq "PASS $pairs recorded reference pairs from S21 exit to HDR" "$out/a"
DISPLAY_LIBRARY="$lib" BLOOM=1 bash "$here/../m4/display_stage/run.sh" "$data" | tee "$out/b"
grep -Fxq 'Library display planners: TlgDisplayStagesV1' "$out/b"
grep -Fxq "M5 HDR: $pairs reference, $pairs repeat, $pairs separate submissions, 57600 texels each" "$out/b"
grep -q "^PASS the display stage .* $pairs displays connected byte for byte (T links $pairs), $pairs connected .* 0 failed$" "$out/b"
if [[ $# == 4 ]]; then
    export TLG_M5_POST_MATCH="$out/layers"
    DISPLAY_LIBRARY="$lib" BLOOM=1 bash "$here/../m4/display_stage/run.sh" "$data" | tee "$out/matched"
    grep -Fxq 'Library display planners: TlgDisplayStagesV1' "$out/matched"
    grep -Fxq "M5 HDR: $pairs reference, $pairs repeat, $pairs separate submissions, 57600 texels each" "$out/matched"
    grep -q "^PASS the display stage .* $pairs displays connected byte for byte (T links $pairs), $pairs connected .* 0 failed$" "$out/matched"
    # The replay directory is private. Change only the expected HDR of the
    # first pair. A refusal, missing file or other failure must not qualify.
    python3 - "$out/layers/hdr-0" <<'PY3'
import sys
with open(sys.argv[1],"r+b") as f:
    bit=f.read(1)[0]^1
    f.seek(0)
    f.write(bytes([bit]))
PY3
    export TLG_TEST_BLOOM_DIR="$out/pyramid" BUILT=1
    mkdir "$TLG_TEST_BLOOM_DIR"
    CASE=bloom_stage bash "$here/../scene_replay/live.sh" "$data" "$lib" >"$out/bloom"
    rc=0
    CASE=display_stage bash "$here/../scene_replay/live.sh" "$data" "$lib" >"$out/spoiled" 2>&1 || rc=$?
    python3 - "$rc" "$out/spoiled" <<'PY3'
from pathlib import Path
import sys
tags=['',' (connected from Post 1 of frame 0)',' (repeat)',' (separate submissions)']
bad=[line for line in Path(sys.argv[2]).read_text().splitlines() if line.startswith("FAIL ")]
want=[f"FAIL the picture, frame 1{tag}, HDR conversion (display): 1 texels differ from the reference" for tag in tags]
want.append('FAIL with display coverage')
if (sys.argv[1]!='1' or bad[:-1]!=want or not bad[-1].startswith('FAIL with the display stage over ')):
    raise SystemExit(f'wrong failure in matched HDR control {bad[:8]}')
PY3
    echo "PASS one-bit matched HDR control"
fi
sha256sum --check "$out/identity"
echo "PASS $pairs matched display outputs through HDR. Upstream imports, active UI and scanout excluded."
