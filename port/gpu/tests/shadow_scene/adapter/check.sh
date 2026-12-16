#!/usr/bin/env bash
# Compile-only: the adapter against the real C8 graph, Vulkan stream and Vulkan headers, and the port's depth shader. Links nothing, runs nothing.
# Needs the tlg-dev distrobox (clang++, vulkan-headers, nlohmann-json, glslang).
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
gpu="$here/../../.."
out="$(mktemp -d)"
live="$gpu/native/shadow_live"
for f in "$here/c8_adapter.cpp" "$live/encode.cpp"; do
    clang++ -std=c++23 -ffp-contract=off -Wall -Wextra -Wno-missing-field-initializers -Wno-missing-designated-field-initializers -Werror \
        -I"$gpu/native" -I"$gpu" -I"$gpu/shadps4" -I"$here" -c "$f" -o "$out/$(basename "$f" .cpp).o"
done
for v in "" "-DCUTOUT" "-DGROUP" "-DGROUP -DCUTOUT" "-DPACKED" "-DGROUP -DBLEND -DCUTOUT" "-DCELLS -DCUTOUT"; do # shellcheck disable=SC2086
    glslangValidator -V --target-env vulkan1.3 $v "$live/depth.vert" -o "$out/v.spv" > /dev/null
    spirv-val --target-env vulkan1.3 "$out/v.spv"
    echo "depth.vert ${v:-(rigid)}: $(stat -c %s "$out/v.spv") bytes of SPIR-V, valid"
done
glslangValidator -V --target-env vulkan1.3 "$live/depth_cutout.frag" -o "$out/f.spv" > /dev/null && spirv-val --target-env vulkan1.3 "$out/f.spv"
echo "adapter: compiles ($(stat -c %s "$out/c8_adapter.o") bytes of object, not linked); depth_cutout.frag valid"
