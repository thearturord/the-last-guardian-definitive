#!/usr/bin/env bash
# The bloom stage offline (tlg-dev, under tlg-heavy): tests/bloom/run.sh [--rules] DATASET
#   the planner's rules (CPU), then bloom_replay over a recording that holds the bloom whole (TLG_SCENE_CAPTURE_POST=1, e.g. m4ref1).
#   CORRUPT=1|2|4: a spoiled table (native/bloom/plan.h Fault); the replay must end with "FAIL the picture".
# Built from sources like tests/scene_replay/live.sh (its compile flags from ../out/gpu/build.ninja); no library is loaded.
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"; gpu="$(cd "$here/../.." && pwd)"; out="$(mktemp -d)"; trap 'rm -rf -- "$out"' EXIT
cd "$gpu"
clang++ -std=c++23 -O1 -Wall -Inative tests/bloom/rules.cpp native/render_core/frame_plan.cpp -o "$out/rules"
[ -n "${CORRUPT:-}" ] || "$out/rules"
[[ ${1:-} == --rules ]] && exit 0
[ $# -ge 1 ] || { echo "usage: tests/bloom/run.sh [--rules] DATASET" >&2; exit 2; }
stubs="${STUBS:-$gpu/../../../../testdata/gbuffer-own/rehearse/stubs.c}"
kind=$(sed -n '/enum class Kind/,/}/p' "$gpu/native/native_device.h" | tr -d ' \n' | sed 's/.*{//;s/}.*//' | tr ',' '\n' | sed 's#//.*##' | grep -nE '^(RenderTarget|DepthStencil)View' | cut -d: -f1 | tr '\n' ' '); read -r colour_kind kind <<< "$kind"
clang -Druntime_fault_recover=not_this_one -c "$stubs" -o "$out/stubs.o"
flags() { grep -A8 'shadow_live/own.cpp.o:' "$gpu/../out/gpu/build.ninja" | sed -n "s/^  $1 = //p" | head -1 | sed 's/\$ / /g'; }
# shellcheck disable=SC2294
eval "clang++ -std=gnu++23 -O1 -w -fPIE -pie -ffp-contract=off -fms-extensions $(flags DEFINES | sed 's/-Dtlggpu_EXPORTS//') -DVIEW_KIND=$((kind - 1)) -DCOLOUR_KIND=$((colour_kind - 1)) -I\"$gpu/tests\" -I\"$gpu/native\" $(flags INCLUDES)" \
    '"$here/bloom_replay.cpp" "$gpu"/native/scene_replay/{pieces,memory}.cpp "$gpu"/native/render_core/{image_diff,frame_plan}.cpp "$gpu"/native/render_gpu/host_buffer.cpp "$gpu/shadps4/video_core/renderer_vulkan/vk_common.cpp" "$out/stubs.o" -lzstd -lfmt -lminiz -ldl -rdynamic -o "$out/bloom_replay"'
export VK_LOADER_LAYERS_DISABLE='~implicit~'
mkdir "$out/user"
GLIBC_TUNABLES=glibc.rtld.optional_static_tls=4000000 TLG_USER_DIR="$out/user" timeout 900 "$out/bloom_replay" "$(realpath "$1")"
