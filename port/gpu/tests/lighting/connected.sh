#!/usr/bin/env bash
# Offline only. Separate GPU replays exchange private readbacks in a new directory.
# S11 depth/stencil, later material writes, prior scene colour and light tables
# remain game imports. This is not a live graph scheduling test.
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
data="${1:?pass a dataset with S11 boundaries}"
lib="${2:?pass a tested GPU library}"
out="$(mktemp -d)"
trap 'rm -rf -- "$out"' EXIT
bash "$here/../native_replay.sh" --accepted "$lib"
python3 -B "$here/reference.py" "$data"
bash "$here/../scene_replay/lighting.sh" "$data" --expect 9c667237,d3bcee20,63375a84,c7bc26c4,f3d1253d,775d0654,572b61b9,1930bb5e
export TLG_REPLAY_CHAIN="$out"
unset CORRUPT KEPT CASE BUILT
bash "$here/../scene_replay/chain.sh" "$data" "$lib"
if [[ "${TLG_MASK_ATTRIBUTION:-}" == 1 ]]; then
    # Propagate a wrong mask only for diagnosis in this isolated directory.
    # Preserve the original failure even if deferred happens to match.
    rc=0
    bash "$here/mask.sh" "$data" || rc=$?
    if (( rc )); then
        if (( rc == 1 )) && compgen -G "$out/*-mask-*" >/dev/null; then
            bash "$here/deferred.sh" "$data" || echo "Diagnostic deferred replay also failed" >&2
        fi
        exit "$rc"
    fi
else
    bash "$here/mask.sh" "$data"
fi
bash "$here/deferred.sh" "$data"
bash "$here/consumer_faults.sh" "$data" "$out"
