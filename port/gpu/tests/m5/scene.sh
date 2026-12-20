#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# The upstream half of a combined cave recording. Compare the original
# and native S16 commands again on the colour actually emitted by S14.
set -euo pipefail
: "${TLG_HEAVY_HELD:?run through tlg-heavy}"
here=$(cd "$(dirname "$0")" && pwd)
data=$(realpath -e "${1:?combined capture}")
lib=$(realpath -e "${2:?GPU library}")
tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT
sha256sum "$data"/{dataset.json,dispatches.jsonl,frames.jsonl,pieces} "$lib" >"$tmp/id"
cat "$tmp/id"
unset KEPT BUILT CASE CORRUPT TLG_REPLAY_CHAIN
python3 -B "$here/coverage_m5.py" "$data" --layers
if [[ $# != 2 && $# != 3 ]]; then exit 2; fi
if [[ $# == 3 ]]; then
    mkdir "$3"
    tmpout=$(realpath -e "$3")
else
    tmpout="$tmp"
fi
export TLG_M5_FORWARD_CHAIN=1 TLG_M5_SCENE_OUT="$tmpout/scene"
TLG_M5_TAIL_REFERENCE=1 TLG_PUBLISHED_REFERENCE=1 bash "$here/../lighting/connected.sh" "$data" "$lib" --extended
export TLG_REPLAY_CHAIN="$TLG_M5_SCENE_OUT"
bash "$here/../lighting/forward_draws.sh" "$data" --leading-scene
bash "$here/../lighting/forward_draws.sh" "$data"
sha256sum --check "$tmp/id"
if [[ $# == 3 ]]; then
    cp "$tmp/id" "$TLG_REPLAY_CHAIN/inputs"
fi
echo "PASS through both forward lists. The subsequent combined scene remains imported."
