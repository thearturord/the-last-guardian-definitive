// SPDX-License-Identifier: GPL-2.0-or-later
// host_buffer: memory both sides see: results read back, bytes sent. Mapped as long as it lives.
#pragma once
#include "render_gpu/bindings.h"
#include <vk_mem_alloc.h>

namespace render::gpu {
class HostBuffer {
public:
    enum class For : u8 { Reading, Writing, Shaders, Drawing }; ///< Shaders: written here, read by them as storage. Drawing: as vertices too
    HostBuffer() = default;
    HostBuffer(const HostBuffer&) = delete;
    HostBuffer& operator=(const HostBuffer&) = delete;
    ~HostBuffer() { Free(); }
    /// False: no memory. What it held before goes (the device must be done with it). Zeroed: the first answer read is never an old one
    bool Make(VmaAllocator allocator, u64 bytes, For use);
    void Free();
    [[nodiscard]] vk::Buffer Handle() const { return vk::Buffer{buffer_}; }
    [[nodiscard]] u64 Bytes() const { return bytes_; }
    template <class T>
    [[nodiscard]] T* As() const { return static_cast<T*>(mapped_); }

private:
    VmaAllocator allocator_{};
    VkBuffer buffer_{};
    VmaAllocation memory_{};
    void* mapped_{};
    u64 bytes_{};
};
} // namespace render::gpu
