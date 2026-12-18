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
        return Allocate(allocator,stamp,key,content,storage,bytes.size(),bytes.data(),0);
    }

    // Private storage is initially uninitialized. The graph must cover it
    // with an ordered transfer from the real producer before the first read.
    [[nodiscard]] static PublishedBuffer Destination(VmaAllocator allocator, FrameStamp stamp,
        Key key, u64 content, u64 storage, u64 size, u32 writer) {
        if (!writer) return {};
        return Allocate(allocator,stamp,key,content,storage,size,nullptr,writer);
    }
private:
    static PublishedBuffer Allocate(VmaAllocator allocator, FrameStamp stamp,
        Key key, u64 content, u64 storage, u64 size, const std::byte* source, u32 writer) {
        if (!allocator || !stamp.valid() || !key.valid() || key.kind!=Kind::Resource ||
            key.epoch!=stamp.load || !content || !storage || !size || size>128*1024)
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
            .size=size,.usage=VK_BUFFER_USAGE_TRANSFER_DST_BIT|VK_BUFFER_USAGE_TRANSFER_SRC_BIT|VK_BUFFER_USAGE_STORAGE_BUFFER_BIT|
                                      VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT};
        VmaAllocationCreateInfo how{};
        how.usage=source ? VMA_MEMORY_USAGE_AUTO_PREFER_HOST : VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
        if (source) {
            how.flags=VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT|VMA_ALLOCATION_CREATE_MAPPED_BIT;
            how.requiredFlags=VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        }
        VmaAllocationInfo memory{};
        if (vmaCreateBuffer(allocator,&info,&how,&v->buffer,&v->allocation,&memory)!=VK_SUCCESS ||
            (source && !memory.pMappedData)) return {};
        if (source) std::memcpy(memory.pMappedData,source,size);
        v->backing={reinterpret_cast<u64>(memory.deviceMemory),memory.offset,size,storage};
        return {{.resource=key,.content=content,.storage=storage,
                 .lease=std::shared_ptr<const Backing>(v,&v->backing),
                 .ready=writer ? Readiness::Pending : Readiness::Ready,.writer=writer,
                 .provenance=Provenance::EngineImport,.owner=Owner::Scratch},
                {vk::Buffer{v->buffer},0,size}};
    }
};
} // namespace render::gpu
