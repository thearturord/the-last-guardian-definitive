#!/usr/bin/env bash
# The dataset's storage, offline, with made-up memory. Needs libzstd's headers (the tlg-dev distrobox has them).
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"; native="$here/../../native"; out="$(mktemp -d)"; trap 'rm -rf "$out"' EXIT
clang++ -std=c++20 -O2 -g -Wall -Wextra -Wshadow -Wno-missing-field-initializers -Werror -I"$native" "$native"/scene_replay/{pieces,memory}.cpp "$here/store_test.cpp" -lzstd -o "$out/t"
"$out/t"
