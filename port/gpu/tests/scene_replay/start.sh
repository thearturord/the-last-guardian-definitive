#!/usr/bin/env bash
# A light's first frames with the built library over a cave dataset's memory (tlg-dev distrobox): start.sh DATASET [LIB]. STUBS: a C file with what the game's program gives the library
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"; gpu="$(cd "$here/../.." && pwd)"; out="$gpu/../out/scene-replay"; bin="$out/start"; mkdir -p "$out"; lib="${2:-$gpu/../out/gpu/libtlggpu.so}"
stubs="${STUBS:-$gpu/../../../../testdata/gbuffer-own/rehearse/stubs.c}"; user="$(mktemp -d)"; trap 'rm -rf "$user"' EXIT
clang -Druntime_fault_recover=not_this_one -c "$stubs" -o "$out/stubs.o"
clang++ -std=c++23 -O1 -w -I"$gpu/tests" -I"$gpu/native" -I"$gpu" -I"$gpu/shadps4" "$here/start.cpp" "$gpu"/native/scene_replay/{pieces,memory}.cpp "$out/stubs.o" -lzstd -lfmt -lminiz -ldl -rdynamic -o "$bin"
GLIBC_TUNABLES=glibc.rtld.optional_static_tls=4000000 TLG_USER_DIR="$user" timeout 120 "$bin" "$lib" "$1"
