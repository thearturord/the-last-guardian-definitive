#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Run after check.sh with the same launch's TLG_SCENE_INDEXED_ROWS file.
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
out="${1:?check.sh output directory}"
rows="${2:?indexed row log}"
python3 -B "$here/test_rows.py"
python3 -B "$here/rows.py" "$out" "$rows" "$out/resolved.jsonl"
if grep -q '^+' "$rows"; then
    python3 -B "$here/camera_roles.py" "$out"
else
    echo "OPEN camera attachment roles need TLG_SCENE_INDEXED_ALL"
fi
python3 -B "$here/groups.py" "$out/resolved.jsonl"
python3 -B "$here/row_memory.py" "$out/resolved.jsonl" "$out/indexed.txt"
python3 -B "$here/uploads.py" "$out"
python3 -B "$here/tables.py" "$out"
cat "$out/bounds.txt" "$out/indexed.txt" "$out/sources.txt" | "$out/leases" "$out/copies.txt"
