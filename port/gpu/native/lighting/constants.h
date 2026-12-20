// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <algorithm>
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
        // Only the observed layout. A larger table needs several Vulkan
        // updates but remains one contiguous graph write.
        const u64 n = block == Buffer::ViewConstants ? 688 : block == Buffer::LightConstants ? 192 :
                      block == Buffer::Lights ? 94208 : block == Buffer::Spots ? 32768 :
                      (block == Buffer::Probes || block == Buffer::MoreProbes || block == Buffer::Table) ? 16384 : 0;
        return n && destination.buffer && !(destination.offset & 3) && destination.bytes == n &&
               destination.offset <= ~u64{} - n && bytes.size() == n;
    }
    static void Record(vk::CommandBuffer cmd, gpu::BufferBinding destination, std::span<const u8> bytes) {
        constexpr std::size_t limit = 65536;
        for (std::size_t off=0; off<bytes.size(); off+=limit) {
            const auto part = bytes.subspan(off, std::min(limit,bytes.size()-off));
            cmd.updateBuffer(destination.buffer, destination.offset+off, part.size(), part.data());
        }
    }
};
} // namespace lighting
