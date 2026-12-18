// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "render_gpu/bindings.h"
#include "render_core/resources.h"
#include <vk_mem_alloc.h>
#include <cstring>
#include <span>

namespace render::gpu {
// Source must be stable for this call (scene lock or sealed frame). Never
// snapshot a device-written range by reading its guest mirror. The planner
// must use state.resource and retain its lease through the last GPU read.
struct PublishedBuffer {
    ResourceState state;
    BufferBinding binding;

    [[nodiscard]] static PublishedBuffer Copy(VmaAllocator allocator, FrameStamp stamp,
        Key key, u64 content, u64 storage, std::span<const std::byte> bytes) {
        if (!allocator || !stamp.valid() || !key.valid() || key.kind!=Kind::Resource ||
            key.epoch!=stamp.load || !content || !storage || bytes.empty() || bytes.size()>128*1024)
            return {};
        struct Version {
            Backing backing;
            VmaAllocator allocator{};
            VkBuffer buffer{};
            VmaAllocation allocation{};
            ~Version() { if (buffer) vmaDestroyBuffer(allocator,buffer,allocation); }
        };
        auto v=std::make_shared<Version>();
        v->allocator=allocator;
        const VkBufferCreateInfo info{.sType=VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
            .size=bytes.size(),.usage=VK_BUFFER_USAGE_TRANSFER_SRC_BIT|VK_BUFFER_USAGE_STORAGE_BUFFER_BIT|
                                      VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT};
        VmaAllocationCreateInfo how{};
        how.usage=VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
        how.flags=VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT|VMA_ALLOCATION_CREATE_MAPPED_BIT;
        how.requiredFlags=VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        VmaAllocationInfo memory{};
        if (vmaCreateBuffer(allocator,&info,&how,&v->buffer,&v->allocation,&memory)!=VK_SUCCESS ||
            !memory.pMappedData) return {};
        std::memcpy(memory.pMappedData,bytes.data(),bytes.size());
        v->backing={reinterpret_cast<u64>(memory.deviceMemory),memory.offset,bytes.size(),storage};
        return {{.resource=key,.content=content,.storage=storage,
                 .lease=std::shared_ptr<const Backing>(v,&v->backing),
                 .provenance=Provenance::EngineImport,.owner=Owner::Scratch},
                {vk::Buffer{v->buffer},0,bytes.size()}};
    }
};
} // namespace render::gpu
