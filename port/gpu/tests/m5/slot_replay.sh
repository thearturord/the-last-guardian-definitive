#!/usr/bin/env bash
# Run in tlg-dev, under tlg-heavy. Capture with TLG_SLOT_CAPTURE=/absolute/new/file.
# Without an input trace the standalone self-test still exercises both real types.
set -euo pipefail
gpu="$(cd "$(dirname "$0")/../.." && pwd)"
out=$(mktemp -d)
trap 'rm -rf -- "$out"' EXIT
"${CXX:-clang++}" -std=c++23 -O3 -Wall -Wextra -Werror -I"$gpu" -I"$gpu/shadps4" "$gpu/tests/m5/slot_replay.cpp" -o "$out/check"
"$out/check" "$@"
