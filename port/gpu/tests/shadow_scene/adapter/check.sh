#!/usr/bin/env bash
# Compile-only: the adapter against the real C8 graph, Vulkan stream and Vulkan headers, and the port's depth shader. Links nothing, runs nothing.
# Needs the tlg-dev distrobox (clang++, vulkan-headers, nlohmann-json, glslang).
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
gpu="$here/../../.."
out="$(mktemp -d)"
clang++ -std=c++23 -ffp-contract=off -Wall -Wextra -Wno-missing-field-initializers -Wno-missing-designated-field-initializers -Werror \
    -I"$gpu/native" -I"$gpu" -I"$gpu/shadps4" -I"$here" -c "$here/c8_adapter.cpp" -o "$out/c8_adapter.o"
glslangValidator -V --target-env vulkan1.3 "$here/depth_rigid.vert" -o "$out/depth_rigid.spv" > /dev/null
echo "adapter: compiles ($(stat -c %s "$out/c8_adapter.o") bytes of object, not linked); depth_rigid.vert: $(stat -c %s "$out/depth_rigid.spv") bytes of SPIR-V"
