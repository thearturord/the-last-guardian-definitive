#!/usr/bin/env bash
# (build and run on lines of their own: in `a && b` a failing a does not end a script under set -e)
# The shared rendering framework on its own: no file of it may name the shadow scene, the port or Vulkan, and a second client links with it alone.
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"; native="$here/../../native"; out="$(mktemp -d)"; trap 'rm -rf "$out"' EXIT
if grep -nE '#include "(shadow|native|common|video_core)|vulkan|namespace shadow|shadow::' "$native"/render_core/*; then echo "FAIL: render_core names a client"; exit 1; fi
flags=(-std=c++20 -ffp-contract=off -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wno-sign-conversion -Wno-missing-field-initializers -Werror -I"$native")
g++ "${flags[@]}" -O2 "$native"/render_core/*.cpp "$here/client.cpp" -o "$out/client"
    "$out/client"
g++ "${flags[@]}" -O2 "$native"/render_core/*.cpp "$here/plan.cpp" -o "$out/plan"
    "$out/plan"
g++ "${flags[@]}" -O2 "$native"/render_core/*.cpp "$here/flight.cpp" -o "$out/flight"
    "$out/flight"
if command -v clang++ > /dev/null && echo 'int main(){}' | clang++ -x c++ - -fsanitize=address,undefined -o "$out/probe" 2> /dev/null; then
    clang++ "${flags[@]}" -Wno-missing-designated-field-initializers -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all "$native"/render_core/*.cpp "$here/client.cpp" -o "$out/san"
    "$out/san"
    clang++ "${flags[@]}" -Wno-missing-designated-field-initializers -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all "$native"/render_core/*.cpp "$here/plan.cpp" -o "$out/san2"
    "$out/san2" 100 > /dev/null
    clang++ "${flags[@]}" -Wno-missing-designated-field-initializers -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all "$native"/render_core/*.cpp "$here/flight.cpp" -o "$out/san3"
    "$out/san3" 100 > /dev/null
    echo "sanitizers: ok"
    # the frame, the writer and the device on threads, judged by ThreadSanitizer: it has to be silent, and to speak when the frame reserves too late
    clang++ "${flags[@]}" -Wno-missing-designated-field-initializers -O1 -g -fsanitize=thread "$native"/render_core/*.cpp "$here/flight_race.cpp" -o "$out/race"
    setarch -R "$out/race"
    if setarch -R "$out/race" late > "$out/late" 2>&1; then echo "FAIL: reserved behind the submission, and nobody notices"; exit 1; fi
    grep -q "ThreadSanitizer: data race" "$out/late" || { echo "FAIL: the thread sanitizer sees nothing when the frame reserves too late"; exit 1; }
    echo "threads: ok, and a reservation behind the submission is a data race"
fi
