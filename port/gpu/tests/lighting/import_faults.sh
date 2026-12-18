#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# A connected replay must not synthesize missing table data. Keep the original
# dataset immutable. The existing replay executable is built by deferred.sh.
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
data="$(realpath "${1:?whole lighting dataset}")"
export TLG_REPLAY_CHAIN="$(realpath "${2:?chain directory}")"
temp="$(mktemp -d)"
trap 'rm -rf "$temp"' EXIT
for file in frames.jsonl dataset.json pieces; do ln -s "$data/$file" "$temp/$file"; done
for test in missing truncated; do
    python3 - "$data" "$temp" "$test" <<'PY'
import json
import sys
from pathlib import Path
src,dst=map(Path,sys.argv[1:3])
found=False
with (dst/'dispatches.jsonl').open('w') as stream:
    for line in (src/'dispatches.jsonl').open():
        d=json.loads(line)
        if not found and 'whole' in d and d['program'].endswith('63375a84'):
            found=True
            if sys.argv[3]=='missing':
                continue
            d['bindings'][2][1]-=4
            line=json.dumps(d)+'\n'
        stream.write(line)
if not found:
    raise ValueError('no list producer')
PY
    rc=0
    "$here/../../.."/out/scene-replay/deferred "$temp" > "$temp/log" 2>&1 || rc=$?
    if [[ $rc != 1 ]]; then echo "FAIL $test producer, unexpected status $rc"; exit 1; fi
    if [[ $test == missing ]]; then
        grep -q '^FAIL frame 0 missing tile stage' "$temp/log"
    else
        grep -q "^FAIL frame 0 tiles, lists: lights: another buffer than the game's" "$temp/log"
    fi
    echo "PASS $test table producer rejected before GPU work"
done
