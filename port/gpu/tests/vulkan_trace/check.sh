#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Run on a cave whole-frame capture and the simultaneous assisted GFXReconstruct
# stream. Use a fresh directory. No game, performance sampling or live hooks.
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
gpu="$(cd "$here/../.." && pwd)"
data="${1:?whole-frame capture}"
trace="${2:?matching .gfxr}"
out="${3:?new output directory}"
mkdir "$out"
python3 -B "$here/../lighting/reference.py" "$data" > "$out/reference.log"
sha256sum "$trace" > "$out/trace.sha256"
# Split the large stream once. The capture has push descriptors, one queue,
# dynamic rendering and no secondary buffers. Keep all submissions in order.
gfxrecon-convert --format jsonl --output stdout --log-level fatal "$trace" |
    LC_ALL=C awk -v compute="$out/compute.jsonl" -v maps="$out/mappings.jsonl" -v cmds="$out/commands.jsonl" -v states="$out/states.jsonl" '
    /"name":"vkCreateComputePipelines"/ {print > compute; next}
    /"name":"vk(AllocateMemory|MapMemory|UnmapMemory|GetMemoryFdKHR|FreeMemory|FlushMappedMemoryRanges|GetMemoryHostPointerPropertiesEXT)/ {print > maps}
    /"name":"vk(CmdSet(ColorWrite|DepthWrite|DepthTest|DepthCompare|DepthBoundsTest|Stencil|VertexInput)|UpdateDescriptorSets|CreateGraphicsPipelines)/ {print > states; next}
    /"name":"vk(Cmd(PushDescriptor|Bind|Clear|Copy|Blit|Fill|Update|BeginRendering|EndRendering|Draw|Dispatch|Execute|Resolve)|QueueSubmit|BeginCommandBuffer|Create(Image|Buffer)|Bind(Image|Buffer)Memory|Get(Image|Buffer)MemoryRequirements|AllocateMemory)/ {print > cmds}'
python3 -B "$here/submitted.py" "$out/commands.jsonl" "$out/active.jsonl" "$out/states.jsonl"
python3 -B "$here/boundaries.py" "$data" "$out/active.jsonl" "$out/states.jsonl" "$out/bounds.txt"
g++ -std=c++20 -O1 -I"$gpu/native" "$gpu/native/render_core/flights.cpp" "$here/leases.cpp" -o "$out/leases"
"$out/leases" < "$out/bounds.txt"
