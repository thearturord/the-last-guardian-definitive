#!/usr/bin/env bash
# The compute_extra tests (tlg-dev, under tlg-heavy; no device, no library): tests/m4/compute_extra/run.sh [STATS.json...]
#   rules:  native/compute_extra/rules.h against the live shape census of the given launches (default: the five with the plan check)
#   stages: native/compute_extra/stages.h through the frame planner
# The capture survey is separate (heavy): python3 compute_lifetime.py INDEXED_CAPTURE MODULES OUT
set -euo pipefail
if [ "$#" -eq 0 ]; then export M4_PIN_EXTRA=1; fi
here="$(cd "$(dirname "$0")" && pwd)"; gpu="$(cd "$here/../../.." && pwd)"; data="$gpu/../../../../testdata"; out="$(mktemp -d)"; trap 'rm -rf -- "$out"' EXIT
cd "$gpu"
if [ $# -eq 0 ]; then set -- "$data"/gbuffer-own/{aoown1,fog1,fogown1,skin1}/stats.json "$data/graph-boundaries/m4ref1-stats.json"; fi
python3 -B "$here/shapes.py" "$@" > "$out/shapes.txt"
clang++ -std=c++23 -O1 -Wall -Inative "$here/rules.cpp" -o "$out/rules"
clang++ -std=c++23 -O1 -Wall -Inative "$here/stages.cpp" native/render_core/frame_plan.cpp -o "$out/stages"
"$out/rules" "$out/shapes.txt" | grep -E '^(PASS|FAIL)'
"$out/stages"
clang++ -std=c++23 -O1 -Wall -Inative "$here/constants.cpp" -o "$out/constants"
"$out/constants"
