#!/usr/bin/env bash
# Compare actual registry owners with published lighting identities. Offline only.
set -euo pipefail
cd "$(dirname "$0")/../.."
out=../out/scene-replay
mkdir -p "$out"
clang++ -std=c++23 -O1 -Wall -ffunction-sections -fdata-sections -Wl,--gc-sections \
  -DSHADOW_READER_OFFLINE -Itests -Inative -I. -Ishadps4 -Wno-nullability-completeness \
  tests/lighting/role_tickets.cpp native/lighting/{reader,deferred}.cpp \
  native/shadow_live/{facts,reader}.cpp native/scene_replay/{memory,pieces}.cpp -lzstd -lfmt -o "$out/role_tickets"
"$out/role_tickets" "${1:?dataset}"
