#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# After camera_inputs.sh. Compute accesses come from shader declarations
# and actual pushes. The overwrite and completion timeline is simulated.
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
out="${1:?indexed capture directory}"
modules="${2:?matching extracted modules}"
python3 -B "$here/camera_compute.py" "$out" "$modules"
cat "$out/bounds.txt" "$out/indexed.txt" "$out/sources.txt" "$out/camera-inputs.txt" "$out/compute-inputs.txt" |
    "$out/leases" "$out/compute-writes.txt"
