#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Use the common library harness without its separate shadow verdict generator.
set -euo pipefail
cd "$(dirname "$0")/../.."
CASE=registry bash tests/scene_replay/live.sh "${1:?dataset}" "${2:?library}"
