#!/usr/bin/env bash
# The running game's path with the built library and a real device over a cave dataset (tlg-dev distrobox): live.sh DATASET [LIB]. CASE=gbuffer_live: the G-buffer instead of the two lights.
# STUBS as in start.sh
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"; gpu="$(cd "$here/../.." && pwd)"; out="$gpu/../out/scene-replay"; case="${CASE:-live}"; bin="$out/$case"; mkdir -p "$out"; lib="${2:-$gpu/../out/gpu/libtlggpu.so}"
stubs="${STUBS:-$gpu/../../../../testdata/gbuffer-own/rehearse/stubs.c}"; user="$(mktemp -d)"; trap 'rm -rf "$user"' EXIT
kind=$(sed -n '/enum class Kind/,/}/p' "$gpu/native/native_device.h" | tr -d ' \n' | sed 's/.*{//;s/}.*//' | tr ',' '\n' | sed 's#//.*##' | grep -nE '^(RenderTarget|DepthStencil)View' | cut -d: -f1 | tr '\n' ' '); read -r colour_kind kind <<< "$kind"
if [ -z "${BUILT:-}" ]; then # (BUILT=1: the program as the call before left it)
rm -f "$bin"
sources=("$here/$case.cpp")
if [[ "$case" == registry ]]; then
    sources=("$gpu/tests/lighting/registry.cpp" "$gpu/native/render_core/flights.cpp")
fi
clang -Druntime_fault_recover=not_this_one -c "$stubs" -o "$out/stubs.o"
flags() { grep -A8 'shadow_live/own.cpp.o:' "$gpu/../out/gpu/build.ninja" | sed -n "s/^  $1 = //p" | head -1 | sed 's/\$ / /g'; } # (the library's own, so that its classes are laid out the same)
# shellcheck disable=SC2294
eval "clang++ -std=gnu++23 -O1 -w -fPIE -pie -ffp-contract=off -fms-extensions $(flags DEFINES | sed 's/-Dtlggpu_EXPORTS//') -DVIEW_KIND=${KIND:-$((kind - 1))} -DCOLOUR_KIND=$((colour_kind - 1)) -I\"$gpu/tests\" $(flags INCLUDES)" \
    '"${sources[@]}" "$gpu"/native/scene_replay/{pieces,memory}.cpp "$gpu"/native/render_core/image_diff.cpp "$gpu"/native/render_gpu/host_buffer.cpp "$gpu/shadps4/video_core/renderer_vulkan/vk_common.cpp" "$out/stubs.o" -lzstd -lfmt -lminiz -ldl -rdynamic -o "$bin"'
fi
export VK_LOADER_LAYERS_DISABLE='~implicit~'
# the replay's word on the same frames, made anew (it fails by itself where it cannot explain a picture)
if [[ "$case" == registry || -n "${CORRUPT:-}" ]]; then :
elif [ "$case" = gbuffer_live ]; then
    rm -f "$out/verdictsg.txt"; bash "$here/gbuffer.sh" "$1" --verdicts "$out/verdictsg.txt" > "$out/verdictsg.log" 2>&1 || { echo "FAIL the replay of the G-buffer: $(tail -1 "$out/verdictsg.log")"; exit 1; }
else
    rm -f "$out"/verdicts[12].txt
    for n in 1 2; do bash "$here/run.sh" "$1" --light $n --verdicts "$out/verdicts$n.txt" > "$out/verdicts$n.log" 2>&1 || { echo "FAIL the replay of light $n: $(tail -1 "$out/verdicts$n.log")"; exit 1; }; done
fi
lib="$(realpath "$lib")"; set -- "$(realpath "$1")"; cd "$out"
GLIBC_TUNABLES=glibc.rtld.optional_static_tls=4000000 TLG_USER_DIR="$user" ${DEBUGGER:-} timeout 400 "$bin" "$lib" "$1" $([ "$case" = live ] && echo "verdicts1.txt verdicts2.txt" || echo verdictsg.txt)
