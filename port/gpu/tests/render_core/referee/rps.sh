#!/usr/bin/env bash
# Our frame planner against AMD RPS. Test only: nothing of RPS goes into the library. Needs the tlg-dev distrobox and the pinned, built RPS (bazzite-tools/upstream/render/PINS.txt).
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"; gpu="$here/../../.."; tools="${TLG_TOOLS:-$gpu/../../../../bazzite-tools}"
rps="$tools/upstream/render/RPS"; built="$tools/vendor/tracing/rps-build/src"; out="$(mktemp -d)"; trap 'rm -rf "$out"' EXIT
[ -f "$built/librps_core.a" ] || { echo "no RPS here: not run"; exit 2; }
g++ -std=c++20 -O2 -w -I"$gpu/native" -isystem "$rps/include" "$gpu"/native/render_core/*.cpp "$here/rps.cpp" "$rps/src/frontend/rps_builder.cpp" -I"$rps/src" -Wl,--start-group "$built/librps_core.a" "$built/librps_runtime.a" -Wl,--end-group -ldl -lpthread -o "$out/rps"
"$out/rps" "$@"
