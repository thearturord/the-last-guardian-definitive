#!/usr/bin/env bash
# Run in tlg-dev under the shared heavy-work lock. Only reads finished captures.
set -euo pipefail
cd "$(dirname "$0")/../.."
out=$(mktemp -d)
trap 'rm -rf -- "$out"' EXIT
base=../../../../testdata
extra=()
if [[ -n ${S21_LIBRARY:-} ]]; then
    export S21_LIBRARY="$(realpath "$S21_LIBRARY")" TLG_USER_DIR="$out" GLIBC_TUNABLES=glibc.rtld.optional_static_tls=4000000
    clang -Druntime_fault_recover=not_this_one -c "$base/gbuffer-own/rehearse/stubs.c" -o "$out/stubs.o"
    extra=("$out/stubs.o" "-Wl,--export-dynamic-symbol=runtime_*" "-Wl,--export-dynamic-symbol=tlg_*")
fi
clang++ -std=c++23 -O1 -Wall -ffp-contract=off -ffunction-sections -fdata-sections -Wl,--gc-sections \
  -DSHADOW_READER_OFFLINE -Itests -Inative -I. -Ishadps4 -Wno-nullability-completeness \
  tests/m4/transparency.cpp native/geometry_live/facts.cpp native/geometry_scene/gbuffer.cpp native/render_core/cull.cpp \
  native/shadow_live/reader.cpp native/scene_replay/{memory,pieces}.cpp "${extra[@]}" -ldl -lzstd -lfmt -o "$out/transparency"
"$out/transparency" "$base/scene-replay/light11" >"$out/plans.jsonl"
python3 -B tests/m4/transparency_trace.py "$base/graph-boundaries/layouts11" \
    "$base/graph-boundaries/check-11/modules" "$out/plans.jsonl"
"$out/transparency" "$base/scene-replay/m4ref1" --colour >/dev/null
if [[ -n ${S21_PLAN_FILE:-} ]]; then
    [[ $# == 1 && ! -e $S21_PLAN_FILE && -n ${S21_LIBRARY:-} ]] || exit 2
    S21_BINDING_ROLES=1 "$out/transparency" "$1" --colour > "$S21_PLAN_FILE"
else
    for dataset in "$@"; do
        "$out/transparency" "$dataset" >/dev/null
    done
fi
if [[ -n ${S21_LIBRARY:-} ]]; then
    hash=$(sha256sum "$S21_LIBRARY" | cut -d' ' -f1)
    mkdir -p ../out/native-replay
    sha256sum tests/m4/transparency.{cpp,sh} tests/m4/transparency_trace.py "$S21_LIBRARY" > "../out/native-replay/$hash.s21"
    echo "PASS S21 library publication and refusal $hash"
fi
