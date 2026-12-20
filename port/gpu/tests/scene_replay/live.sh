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
if [[ "$case" == post_live || "$case" == bloom_stage || "$case" == display_stage ]]; then
    src="$gpu/tests/m4/post_own/post_stage.cpp"
    [[ "$case" == bloom_stage ]] && src="$gpu/tests/bloom/bloom_replay.cpp"
    [[ "$case" == display_stage ]] && src="$gpu/tests/m4/display_stage/display_replay.cpp"
    sources=("-Wl,--version-script=$here/post.map" -DTLG_POST_LIBRARY -I"$gpu/native" -I"$here" "$src" "$gpu/native/render_core/frame_plan.cpp")
elif [[ "$case" == lighting_live ]]; then
    sources=("-Wl,--version-script=$here/lighting.map" -DTLG_LIBRARY_CASE -DSHADOW_READER_OFFLINE -I"$gpu/native"
        "$gpu"/tests/lighting/{port,deferred}.cpp "$gpu"/native/lighting/*.cpp
        "$gpu"/native/shadow_live/{facts,reader}.cpp "$gpu"/native/shadow_scene/*.cpp)
    for src in "$gpu"/native/{render_core,render_gpu}/*.cpp; do
        case "$src" in */image_diff.cpp|*/host_buffer.cpp) continue;; esac
        sources+=("$src")
    done
elif [[ "$case" == occlusion_live ]]; then
    sources=("-Wl,--version-script=$here/occlusion.map" "$here/$case.cpp")
elif [[ "$case" == fog_live ]]; then
    sources=("-Wl,--version-script=$here/fog.map" "$here/$case.cpp")
elif [[ "$case" == registry ]]; then
    sources=("$gpu/tests/lighting/registry.cpp" "$gpu/native/render_core/flights.cpp")
fi
clang -Druntime_fault_recover=not_this_one -c "$stubs" -o "$out/stubs.o"
flags() { grep -A8 'shadow_live/own.cpp.o:' "$gpu/../out/gpu/build.ninja" | sed -n "s/^  $1 = //p" | head -1 | sed 's/\$ / /g'; } # (the library's own, so that its classes are laid out the same)
# shellcheck disable=SC2294
if [[ "$case" == fog_live ]]; then
    eval "clang++ -std=gnu++23 -O1 -w -fPIC -shared -ffp-contract=off -fms-extensions $(flags DEFINES | sed 's/-Dtlggpu_EXPORTS//') -DVIEW_KIND=${KIND:-$((kind - 1))} -DCOLOUR_KIND=$((colour_kind - 1)) -I\"$gpu/tests\" $(flags INCLUDES)" \
        '"$here/fog_issue.cpp" -o "$out/fog_issue.so"'
fi
eval "clang++ -std=gnu++23 -O1 -w -fPIE -pie -ffp-contract=off -fms-extensions $(flags DEFINES | sed 's/-Dtlggpu_EXPORTS//') -DVIEW_KIND=${KIND:-$((kind - 1))} -DCOLOUR_KIND=$((colour_kind - 1)) -I\"$gpu/tests\" $(flags INCLUDES)" \
    '"${sources[@]}" "$gpu"/native/scene_replay/{pieces,memory}.cpp "$gpu"/native/render_core/image_diff.cpp "$gpu"/native/render_gpu/host_buffer.cpp "$gpu/shadps4/video_core/renderer_vulkan/vk_common.cpp" "$out/stubs.o" -lzstd -lfmt -lminiz -ldl -rdynamic -o "$bin"'
fi
export VK_LOADER_LAYERS_DISABLE='~implicit~'
# the replay's word on the same frames, made anew (it fails by itself where it cannot explain a picture)
if [[ "$case" == post_live || "$case" == bloom_stage || "$case" == display_stage ]]; then
    export TLG_TEST_POST_LIBRARY="$(realpath "$lib")"
    export GLIBC_TUNABLES=glibc.rtld.optional_static_tls=4000000 TLG_USER_DIR="$user"
    if [[ "$case" == post_live ]]; then
        export TLG_TEST_BLOOM_DIR="$user/pyramid"
        mkdir "$TLG_TEST_BLOOM_DIR"
        spoil=${CORRUPT:-0}
        CASE=bloom_stage CORRUPT=$((spoil >> 4)) bash "$here/live.sh" "$1" "$lib"
        export CORRUPT=$((spoil & 15))
    fi
    nm -D "$bin" > "$user/symbols"
    if grep -Eq ' [TW] _Z.*(7PostOwn|13display_stage|5bloom|12frame_passes|6render)' "$user/symbols"; then echo "FAIL executable interposes post stages"; exit 1; fi
    timeout 400 "$bin" "$(realpath "$1")"
    exit
fi
if [[ "$case" == registry || "$case" == lighting_live || "$case" == occlusion_live || "$case" == fog_live || -n "${CORRUPT:-}" ]]; then :
elif [ "$case" = gbuffer_live ]; then
    rm -f "$out/verdictsg.txt"; bash "$here/gbuffer.sh" "$1" --verdicts "$out/verdictsg.txt" > "$out/verdictsg.log" 2>&1 || { echo "FAIL the replay of the G-buffer: $(tail -1 "$out/verdictsg.log")"; exit 1; }
else
    rm -f "$out"/verdicts[12].txt
    for n in 1 2; do bash "$here/run.sh" "$1" --light $n --verdicts "$out/verdicts$n.txt" > "$out/verdicts$n.log" 2>&1 || { echo "FAIL the replay of light $n: $(tail -1 "$out/verdicts$n.log")"; exit 1; }; done
fi
lib="$(realpath "$lib")"; set -- "$(realpath "$1")"; cd "$out"
if [[ "$case" == lighting_live ]]; then
    nm -D "$bin" > "$user/symbols"
    if grep -Eq ' [TW] _Z(NK?(8lighting|6render|4Core(8Lighting|3Vkb)))' "$user/symbols"; then
        echo "FAIL executable interposes native lighting"; exit 1
    fi
    GLIBC_TUNABLES=glibc.rtld.optional_static_tls=4000000 TLG_USER_DIR="$user" timeout 400 "$bin" "$1" "$lib"
    exit
fi
if [[ "$case" == occlusion_live ]]; then # (the stage is asked of the library: the program must not carry one of its own under the library's names)
    if nm -D "$bin" | grep -Eq ' [TW] _Z(N4Core12OcclusionOwn|.*12frame_passes)'; then echo "FAIL executable interposes the occlusion stage"; exit 1; fi
    GLIBC_TUNABLES=glibc.rtld.optional_static_tls=4000000 TLG_USER_DIR="$user" timeout 400 "$bin" "$lib" "$1"
    exit
fi
if [[ "$case" == fog_live ]]; then # (the same for the fog stage)
    if nm -D "$bin" | grep -Eq ' [TW] _Z(N4Core6FogOwn|.*12frame_passes)'; then echo "FAIL executable interposes the fog stage"; exit 1; fi
    GLIBC_TUNABLES=glibc.rtld.optional_static_tls=4000000 TLG_USER_DIR="$user" timeout 400 "$bin" "$lib" "$1"
    exit
fi
GLIBC_TUNABLES=glibc.rtld.optional_static_tls=4000000 TLG_USER_DIR="$user" ${DEBUGGER:-} timeout 400 "$bin" "$lib" "$1" $([ "$case" = live ] && echo "verdicts1.txt verdicts2.txt" || echo verdictsg.txt)
