#!/usr/bin/env bash
# The geometry scene on its own: it may know render_core and nothing else, not even the shadow scene.
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"; native="$here/../../native"; out="$(mktemp -d)"; trap 'rm -rf "$out"' EXIT
if grep -nE '#include "(shadow|native|common|video_core|scene_replay)|vulkan|shadow::|Vk[A-Z]|R<u' "$native"/geometry_scene/*.{h,cpp}; then echo "FAIL: geometry_scene names something other than render_core"; exit 1; fi
flags=(-std=c++20 -ffp-contract=off -Wall -Wextra -Wno-missing-field-initializers -Werror -I"$native")
g++ "${flags[@]}" -O2 "$native"/render_core/*.cpp "$native"/geometry_scene/*.cpp "$here/main.cpp" -o "$out/test" && "$out/test"
if command -v clang++ > /dev/null && echo 'int main(){}' | clang++ -x c++ - -fsanitize=address,undefined -o "$out/probe" 2> /dev/null; then
    clang++ "${flags[@]}" -Wno-missing-designated-field-initializers -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all "$native"/render_core/*.cpp "$native"/geometry_scene/*.cpp "$here/main.cpp" -o "$out/san" && "$out/san" && echo "sanitizers: clean"
fi
