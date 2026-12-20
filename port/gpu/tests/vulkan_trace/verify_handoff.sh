#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# After check.sh + indexed.sh. Use a connected deferred.sh log from the same
# dataset, with TLG_TEST_TABLE_WRITES=1. Never silently accept a partial run.
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
data="${1:?dataset}"
out="${2:?indexed.sh output directory}"
log="${3:?connected deferred log}"
modules="${4:?matching modules from gfxrecon-extract}"
grep -q '^PASS deferred lighting as passes of our own: 12 frames, 0 failures$' "$log"
grep -q '^private constant updates 48$' "$log"
grep -Eq '^GPU submissions fenced [1-9][0-9]*, still pending after claim checks [1-9][0-9]*$' "$log"
tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT
# Require the exact reference identities, even if different runs reused
# addresses and produced identical bytes. Refuse an incomplete private trace.
if grep -Fq '"upload_versions":[[' "$data/dispatches.jsonl" || [[ -s "$out/inline.bin" ]]; then
    for part in dataset.json frames.jsonl dispatches.jsonl; do
        digest="$(sha256sum "$data/$part" | cut -d' ' -f1)"
        if [[ "$(grep -c "^$part " "$log")" != 1 ]] || ! grep -Fxq "$part $digest" "$log"; then
            echo "FAIL reference mismatch for $part"
            exit 1
        fi
    done
    [[ -s "$out/inline.bin" ]] || { echo "FAIL missing private upload stream"; exit 1; }
    python3 -B "$here/../lighting/upload_versions.py" "$data" --frozen
    python3 -B "$here/../lighting/borrow.py" "$data"
    python3 -B "$here/timeline.py" "$data" "$out"
    python3 -B "$here/host_access.py" "$data" "$out"
    gpu="$here/../.."
    g++ -std=c++20 -O1 -I"$gpu/native" "$gpu/native/scene_replay/pieces.cpp" "$here/inline.cpp" -lzstd -o "$tmp/compare"
fi
python3 -B "$here/handoffs.py" "$out/resolved.jsonl" "$log"
python3 -B "$here/compare_tables.py" "$data" "$out" "$log" "$tmp/compare"
python3 -B "$here/table_shaders.py" "$out" "$modules"
for fault in missing shifted duplicate; do
    awk -v mode="$fault" '/^table-write / && !done {
        done=1
        if(mode=="missing") next
        if(mode=="shifted") $3=sprintf("%.0f",$3+4)
        if(mode=="duplicate") print
    } {print}' "$log" > "$tmp/spoiled"
    if python3 -B "$here/compare_tables.py" "$data" "$out" "$tmp/spoiled" > "$tmp/result" 2>&1; then
        echo "FAIL $fault table upload accepted"
        exit 1
    fi
    grep -q 'ValueError: .*missing or extra declarations' "$tmp/result"
done
echo "PASS missing, shifted and duplicate table writes rejected"
