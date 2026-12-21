#!/usr/bin/env bash
# The shadow scene's Vulkan path on Mesa's software driver (the CPU; no GPU, no game), with the validation layer. Needs the tlg-dev distrobox.
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
gpu="$here/../../.."
live="$gpu/native/shadow_live"
out="$(mktemp -d)"
trap 'rm -rf "$out"' EXIT
icd=/usr/share/vulkan/icd.d/lvp_icd.x86_64.json
[ -f "$icd" ] || { echo "no software Vulkan driver here: not run"; exit 2; }
shaders="$out/include/video_core/host_shaders"
mkdir -p "$shaders"
shader() { # file, name, defines
    local f="$1" n="$2"; shift 2
    glslangValidator -V --quiet --target-env vulkan1.3 "$@" --vn "${n^^}" "$live/$f" -o "$shaders/$n.h" > /dev/null
}
shader ../render_gpu/depth_diff.comp depth_diff_comp
shader depth.vert shadow_rigid_vert; shader depth.vert shadow_cutout_vert -DCUTOUT; shader depth.vert shadow_group_vert -DGROUP
shader depth.vert shadow_group_cutout_vert -DGROUP -DCUTOUT; shader depth.vert shadow_packed_vert -DPACKED
shader depth.vert shadow_group_blend_vert -DGROUP -DBLEND -DCUTOUT; shader depth.vert shadow_cells_vert -DCELLS -DCUTOUT; shader depth_cutout.frag shadow_cutout_frag
clang++ -std=c++23 -O1 -g -ffp-contract=off -Wno-nullability-completeness -I"$gpu/tests" -I"$gpu/native" -I"$gpu" -I"$gpu/shadps4" -I"$out/include" \
    "$here/software.cpp" "$live"/{gpu,encode,facts}.cpp "$gpu"/native/shadow_scene/*.cpp "$gpu"/native/render_core/*.cpp "$gpu"/native/render_gpu/*.cpp "$gpu/shadps4/video_core/renderer_vulkan/vk_common.cpp" -ldl -o "$out/software"
VK_DRIVER_FILES="$icd" VK_ICD_FILENAMES="$icd" VK_LOADER_LAYERS_DISABLE='~implicit~' "$out/software"
TLG_IGPU=1 TLG_IGPU_SHADOW=1024 TLG_IGPU_DETAIL=1 VK_DRIVER_FILES="$icd" VK_ICD_FILENAMES="$icd" VK_LOADER_LAYERS_DISABLE='~implicit~' "$out/software"
clang++ -std=c++23 -O1 -g -fsanitize=address,undefined -ffp-contract=off -Wno-nullability-completeness -I"$gpu/shim" -I"$gpu/native" -I"$gpu" -I"$gpu/shadps4" -I"$out/include" \
    -I"$gpu/third_party/half/include" -I"$gpu/third_party/magic_enum/include" -I"$gpu/third_party/magic_enum/include/magic_enum" -isystem "$gpu/third_party/vulkan-headers/include" -DTLG_PORT=1 \
    "$here/layer_test.cpp" "$live/layer.cpp" -ldl -o "$out/layer"
"$out/layer"
