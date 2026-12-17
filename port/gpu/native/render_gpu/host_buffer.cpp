// SPDX-License-Identifier: GPL-2.0-or-later
#include "render_gpu/host_buffer.h"
#include <cstring>

namespace render::gpu {
bool HostBuffer::Make(VmaAllocator allocator, u64 bytes, For use) {
    Free();
    const VkBufferCreateInfo ci{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = bytes,
                                .usage = VkBufferUsageFlags(use == For::Reading ? VK_BUFFER_USAGE_TRANSFER_DST_BIT : use == For::Writing ? VK_BUFFER_USAGE_TRANSFER_SRC_BIT : use == For::Drawing ? VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT : VK_BUFFER_USAGE_STORAGE_BUFFER_BIT)};
    VmaAllocationCreateInfo a{};
    a.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
    a.flags = VmaAllocationCreateFlags(use == For::Reading ? VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT : VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT) | VMA_ALLOCATION_CREATE_MAPPED_BIT;
    a.requiredFlags = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    VmaAllocationInfo info{};
    if (bytes == 0 || vmaCreateBuffer(allocator, &ci, &a, &buffer_, &memory_, &info) != VK_SUCCESS) {
        buffer_ = {}, memory_ = {};
        return false;
    }
    allocator_ = allocator, mapped_ = info.pMappedData, bytes_ = bytes;
    if (mapped_ == nullptr) {
        Free();
        return false;
    }
    if (use == For::Reading) std::memset(mapped_, 0, bytes);
    return true;
}
void HostBuffer::Free() {
    if (buffer_ != VkBuffer{}) vmaDestroyBuffer(allocator_, buffer_, memory_);
    buffer_ = {}, memory_ = {}, mapped_ = nullptr, bytes_ = 0;
}
} // namespace render::gpu
