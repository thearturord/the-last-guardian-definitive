#!/usr/bin/env bash
# Replays a census capture offline: run.sh CENSUS_DIR FIXTURE_DIR (the capture stays local; nothing of it belongs in the repository)
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"; native="$here/../../../native"; bin="$(mktemp -d)/replay"
python3 -I "$here/census_to_fixture.py" "$1" "$2"
g++ -std=c++20 -O2 -ffp-contract=off -Wall -Wextra -Werror -I"$native" "$native"/render_core/*.cpp "$native"/shadow_scene/*.cpp "$native/shadow_live/facts.cpp" "$here/replay.cpp" -o "$bin"
"$bin" "$2"
