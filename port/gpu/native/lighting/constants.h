// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "lighting/deferred.h"
#include "render_gpu/bindings.h"

namespace lighting {
// Bind only a private transfer-destination block held until queue completion.
// Record at the graph's declared copy step, outside rendering. Vulkan takes
// the source bytes during recording, so neither the game's mapped ring nor
// a host staging slice has to remain unchanged while the job is held.
class ConstantCopy {
public:
    static bool Valid(Buffer block, gpu::BufferBinding destination, std::span<const u8> bytes) {
        const u64 n = block == Buffer::ViewConstants ? 688 : block == Buffer::LightConstants ? 192 : 0;
        return n && destination.buffer && !(destination.offset & 3) && destination.bytes == n &&
               destination.offset <= ~u64{} - n && bytes.size() == n;
    }
    static void Record(vk::CommandBuffer cmd, gpu::BufferBinding destination, std::span<const u8> bytes) {
        cmd.updateBuffer(destination.buffer, destination.offset, bytes.size(), bytes.data());
    }
};
} // namespace lighting
