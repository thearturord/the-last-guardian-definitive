#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Use the common library harness without its separate shadow verdict generator.
set -euo pipefail
cd "$(dirname "$0")/../.."
mkdir -p ../out/lighting
CASE=../lighting/registry CORRUPT=1 bash tests/scene_replay/live.sh "${1:?dataset}" "${2:?library}"
