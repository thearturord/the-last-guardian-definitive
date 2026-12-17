#!/usr/bin/env bash
# The persistent geometry scene on hand-made facts: no game, no capture, no device.
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"; native="$here/../../native"; out="$(mktemp -d)"; trap 'rm -rf "$out"' EXIT
src=("$native"/render_core/*.cpp "$native"/geometry_scene/*.cpp "$native"/geometry_live/{facts,plan}.cpp "$here/main.cpp")
flags=(-std=c++23 -ffp-contract=off -Wall -Wextra -Wno-missing-field-initializers -Werror -I"$native")
clang++ "${flags[@]}" -Wno-missing-designated-field-initializers -O2 "${src[@]}" -o "$out/test" && "$out/test"
clang++ "${flags[@]}" -Wno-missing-designated-field-initializers -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all "${src[@]}" -o "$out/san" && "$out/san" && echo "sanitizers: clean"
