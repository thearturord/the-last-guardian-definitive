#!/usr/bin/env bash
# Spoil frame zero in private copies. A missing file, validation crash or
# unrelated refusal must not count as a detected consumer error.
set -euo pipefail
data="${1:?dataset}"
src="$(realpath "${2:?producer readbacks}")"
here="$(cd "$(dirname "$0")" && pwd)"
out="$here/../../../out/scene-replay"
work="$(mktemp -d)"
trap 'rm -rf -- "$work"' EXIT
# Only the clean run can publish its results to S16. The fault arms
# reuse other inputs as symlinks and must never attempt another export.
unset TLG_M5_FORWARD_CHAIN TLG_M5_SCENE_OUT
export VK_LOADER_LAYERS_DISABLE='~implicit~'
for stage in mask shadow; do
    export TLG_REPLAY_CHAIN="$work/$stage"
    mkdir "$TLG_REPLAY_CHAIN"
    changed=0
    for f in "$src"/*; do
        name="${f##*/}"
        case "$stage:$name" in
            shadow:*-mask-*|shadow:*-expectedmask-*) continue ;;
            mask:0-mask-*|shadow:0-shadow-*)
                truncate -s "$(stat -Lc %s "$f")" "$TLG_REPLAY_CHAIN/$name"
                ((changed+=1)) ;;
            *) ln -s "$f" "$TLG_REPLAY_CHAIN/$name" ;;
        esac
    done
    if [[ $stage == shadow ]]; then
        bin=light_mask
        [[ $changed == 2 ]]
        reason='^FAIL frame 0: differing S11 components '
    else
        bin=deferred
        [[ $changed == 1 ]]
        reason='^FAIL frame 0: [1-9][0-9]* texels of the scene colour differ'
    fi
    ret=0
    "$out/$bin" "$data" > "$work/$stage.log" 2>&1 || ret=$?
    if [[ $ret != 1 ]] || ! grep -Eq "$reason" "$work/$stage.log" ||
       grep '^FAIL frame ' "$work/$stage.log" | grep -vE "$reason"; then
        cat "$work/$stage.log"
        exit 1
    fi
    echo "$stage removal correctly rejected in $bin"
    grep -m1 -E "$reason" "$work/$stage.log"
done
