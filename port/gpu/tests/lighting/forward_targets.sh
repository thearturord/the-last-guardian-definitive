#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Read captured references only. Build in tlg-dev, pass a full cave recording.
set -euo pipefail
dataset="$(realpath "${1:?expected a scene replay directory}")"
cd "$(dirname "$0")/../.."
work="$(mktemp -d)"
trap 'rm -f -- "$work/targets"; rmdir "$work"' EXIT
clang++ -std=c++20 -Wall -Wextra -O1 -Inative tests/lighting/forward_targets.cpp \
    native/scene_replay/pieces.cpp -lzstd -o "$work/targets"
"$work/targets" --self-test >&2
"$work/targets" "$dataset"
