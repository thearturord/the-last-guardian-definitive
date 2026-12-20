#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Run in tlg-dev under tlg-heavy. A is the captured game commands on the
# recorded post inputs. B uses the native library on that same recording.
# Both must equal each HDR reference, including its position in the burst.
set -euo pipefail
: "${TLG_HEAVY_HELD:?run through tlg-heavy}"
here=$(cd "$(dirname "$0")" && pwd)
data=$(realpath -e "${1:?m4ref1}")
lib=$(realpath -e "${2:?libtlggpu.so}")
out=$(mktemp -d)
trap 'rm -rf -- "$out"' EXIT
unset CORRUPT BUILT TLG_TEST_BLOOM_DIR
sha256sum "$data"/{dataset.json,dispatches.jsonl,frames.jsonl,pieces} "$lib" >"$out/identity"
cat "$out/identity"
python3 -B "$here/coverage_m5.py" "$data"
bash "$here/picture.sh" "$data" | tee "$out/a"
grep -Fxq 'PASS five recorded reference pairs from S21 exit to HDR' "$out/a"
DISPLAY_LIBRARY="$lib" BLOOM=1 bash "$here/../m4/display_stage/run.sh" "$data" | tee "$out/b"
grep -Fxq 'Library display planners: TlgDisplayStagesV1' "$out/b"
grep -Fxq 'M5 HDR: 5 reference, 5 repeat, 5 separate submissions, 57600 texels each' "$out/b"
grep -q '^PASS the display stage .* 5 displays connected byte for byte (T links 5), 5 connected .* 0 failed$' "$out/b"
sha256sum --check "$out/identity"
echo 'PASS five shared post inputs through HDR. Preceding scene, nonempty UI and scanout excluded.'
