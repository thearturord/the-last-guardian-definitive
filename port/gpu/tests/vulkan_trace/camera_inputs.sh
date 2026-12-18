#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Run after check.sh + indexed.sh. Use modules extracted from the same
# GFXReconstruct capture. Host overwrite attempts and completions are simulated.
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
out="${1:?indexed capture directory}"
module_dir="${2:?matching extracted shader directory}"
python3 -B "$here/camera_inputs.py" "$out"
python3 -B "$here/table_shaders.py" "$out" "$module_dir" camera-draws.txt
cat "$out/bounds.txt" "$out/indexed.txt" "$out/sources.txt" "$out/camera-inputs.txt" |
    "$out/leases" "$out/copies.txt"
