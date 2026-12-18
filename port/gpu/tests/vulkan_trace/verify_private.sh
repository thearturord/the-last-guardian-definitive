#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Narrow offline evidence. No live graph approval or launch stamp.
# After connected.sh with TLG_TEST_PRIVATE_LIGHTING=1 TLG_TEST_TABLE_WRITES=1
# TLG_PUBLISHED_REFERENCE=1, use the same arguments as verify_handoff.sh.
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
log="${3:?connected log}"
for expected in \
    'private constant updates 48' \
    'private table updates 84' \
    'private destinations 156' \
    'private descriptors matched to recorded bytes 204' \
    'private L3 bindings 156, L4 bindings 204, 96 substitutions checked' \
    'private spot copies 24' \
    'private table separated from alias, missing transfer barrier caught' \
    'PASS recorded chain, skinning to G-buffer: 12 frames, 17065 checks, 0 failed' \
    'mask removal correctly rejected in deferred' \
    'shadow removal correctly rejected in light_mask'; do
    if [[ "$(grep -Fxc "$expected" "$log")" != 1 ]]; then
        echo "FAIL missing or duplicate evidence: $expected"
        exit 1
    fi
done
bash "$here/verify_handoff.sh" "$@"
python3 -B "$here/lighting_ranges.py" "$1" "$2"
echo 'PASS private offline transfers only. Live sources and retirement remain separate.'
