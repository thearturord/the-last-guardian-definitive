#!/usr/bin/env bash
# Builds and runs the shadow scene's offline tests with the host compiler: C++20, warnings as errors, no fused multiply-add, then again with
# address and undefined-behaviour sanitizers. Only shadow_scene and the pure parts of shadow_live are compiled
# and linked (the independence check).
# Usage: build.sh [out-dir]   (default: a temporary directory)
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
native="$here/../../native"
out="${1:-$(mktemp -d)}"
mkdir -p "$out"
defs=()
[ -f "$native/shadow_scene/depth_planner.cpp" ] && defs+=(-DSHADOW_S2)
[ -f "$native/shadow_scene/record.cpp" ] && defs+=(-DSHADOW_S3)
srcs=("$native"/shadow_scene/*.cpp "$native"/render_core/*.cpp "$native"/shadow_live/facts.cpp "$here"/*.cpp)
flags=(-std=c++20 -ffp-contract=off -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wno-sign-conversion -Werror -I"$native" -I"$here" "${defs[@]}")
g++ "${flags[@]}" -O2 "${srcs[@]}" -o "$out/shadow-scene-test"
"$out/shadow-scene-test"
# sanitizers: the first compiler that can link them (the host g++ here has no runtime; clang++ in the tlg-dev distrobox has)
san=""
for c in clang++ g++; do
    if command -v "$c" > /dev/null && echo 'int main(){}' | "$c" -x c++ - -fsanitize=address,undefined -o "$out/san-probe" 2> /dev/null; then san="$c"; break; fi
done
if [ -n "$san" ]; then
    "$san" "${flags[@]}" -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all "${srcs[@]}" -o "$out/shadow-scene-test-san"
    "$out/shadow-scene-test-san"
    echo "sanitizers: ok ($san)"
else
    echo "sanitizers: SKIPPED (no compiler here links them; run this script inside the tlg-dev distrobox)"
fi
# independence: the linked objects name nothing outside shadow:: and the C++ runtime
if nm -C "$out/shadow-scene-test" | grep -E " U " | grep -vE "std::|__cxa|__gxx|_Unwind|operator (new|delete)|GLIBC|__stack_chk|__libc|memcpy|memmove|memset|memcmp|strlen|printf|puts|abort|sqrt|fabs|__dso|_ITM|__gmon|_Jv|__assert|__errno|fwrite|putchar|stdout|stderr|__cxa_atexit" ; then
    echo "FAIL: unexpected external symbols"; exit 1
fi
echo "independent link: ok"
