#!/usr/bin/env bash
# The running game's path with the built library and a real device over a cave dataset (tlg-dev distrobox): live.sh DATASET [LIB]. STUBS as in start.sh
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"; gpu="$(cd "$here/../.." && pwd)"; out="$gpu/../out/scene-replay"; bin="$out/live"; mkdir -p "$out"; lib="${2:-$gpu/../out/gpu/libtlggpu.so}"
stubs="${STUBS:-$gpu/../../../../testdata/gbuffer-own/rehearse/stubs.c}"; user="$(mktemp -d)"; trap 'rm -rf "$user"' EXIT
kind=$(sed -n '/enum class Kind/,/}/p' "$gpu/native/native_device.h" | tr -d ' \n' | sed 's/.*{//;s/}.*//' | tr ',' '\n' | sed 's#//.*##' | grep -n '^DepthStencilView' | cut -d: -f1)
clang -Druntime_fault_recover=not_this_one -c "$stubs" -o "$out/stubs.o"
flags() { grep -A8 'shadow_live/own.cpp.o:' "$gpu/../out/gpu/build.ninja" | sed -n "s/^  $1 = //p" | head -1 | sed 's/\$ / /g'; } # (the library's own, so that its classes are laid out the same)
# shellcheck disable=SC2294
eval "clang++ -std=gnu++23 -O1 -w -fPIE -pie -ffp-contract=off -fms-extensions $(flags DEFINES | sed 's/-Dtlggpu_EXPORTS//') -DVIEW_KIND=${KIND:-$((kind - 1))} -I\"$gpu/tests\" $(flags INCLUDES)" \
    '"$here/live.cpp" "$gpu"/native/scene_replay/{pieces,memory}.cpp "$gpu"/native/render_core/image_diff.cpp "$gpu"/native/render_gpu/host_buffer.cpp "$gpu/shadps4/video_core/renderer_vulkan/vk_common.cpp" "$out/stubs.o" -lzstd -lfmt -lminiz -ldl -rdynamic -o "$bin"'
export VK_LOADER_LAYERS_DISABLE='~implicit~'
# the replay's word on the same frames, made anew (it fails by itself where it cannot explain a picture)
if [ -z "${CORRUPT:-}" ]; then
    rm -f "$out"/verdicts[12].txt
    for n in 1 2; do bash "$here/run.sh" "$1" --light $n --verdicts "$out/verdicts$n.txt" > "$out/verdicts$n.log" 2>&1 || { echo "FAIL the replay of light $n: $(tail -1 "$out/verdicts$n.log")"; exit 1; }; done
fi
GLIBC_TUNABLES=glibc.rtld.optional_static_tls=4000000 TLG_USER_DIR="$user" ${DEBUGGER:-} timeout 400 "$bin" "$lib" "$1" "$out/verdicts1.txt" "$out/verdicts2.txt"
