#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
set -euo pipefail
dataset="$(realpath "${1:?expected a scene replay directory}")"
cd "$(dirname "$0")/../.."
work="$(mktemp -d)"
trap 'rm -f -- "$work/leading"; rmdir "$work"' EXIT
clang++ -std=c++23 -O1 -Wall -Wno-nullability-completeness -Wno-missing-designated-field-initializers \
    -Itests -Inative -I. -Ishadps4 -DSHADOW_READER_OFFLINE -ffp-contract=off -fPIE -pie \
    tests/lighting/leading_scene.cpp native/geometry_live/{facts,reader}.cpp \
    native/geometry_scene/*.cpp native/shadow_live/{facts,reader}.cpp native/shadow_scene/*.cpp \
    native/render_core/*.cpp native/scene_replay/{memory,pieces}.cpp -lzstd -lfmt -o "$work/leading"
"$work/leading" "$dataset"
