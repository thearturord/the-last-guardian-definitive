// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "render_gpu/depth_diff.h"
#include "render_gpu/host_buffer.h"

namespace render::gpu {
// One in-flight comparison. Do not recycle until both the summary and any
// requested evidence transfer have completed. Caller orders the D32 images
// in GENERAL with transfer reads, and reserves the actual slot/layer.
class DepthPair {
    VmaAllocator allocator{};
    VkBuffer raw[2]{};
    VmaAllocation memory[2]{};
    HostBuffer summary;
    u32 width{}, height{}, captured{};
    bool recorded{};
    u64 Bytes() const { return u64{width}*height*4; }
public:
    DepthPair()=default;
    DepthPair(const DepthPair&)=delete;
    DepthPair& operator=(const DepthPair&)=delete;
    ~DepthPair() {
        for (u32 i=0;i<2;++i) if (raw[i]) vmaDestroyBuffer(allocator,raw[i],memory[i]);
    }
    bool Make(VmaAllocator a,u32 w,u32 h) {
        if (allocator || !a || !w || !h || u64{w}*h>65535*512u) return false;
        allocator=a;
        const VkBufferCreateInfo info{.sType=VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,.size=u64{w}*h*4,
            .usage=VK_BUFFER_USAGE_STORAGE_BUFFER_BIT|VK_BUFFER_USAGE_TRANSFER_DST_BIT|
                   VK_BUFFER_USAGE_TRANSFER_SRC_BIT};
        VmaAllocationCreateInfo how{};
        how.usage=VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
        for (u32 i=0;i<2;++i)
            if (vmaCreateBuffer(a,&info,&how,&raw[i],&memory[i],nullptr)!=VK_SUCCESS) return false;
        if (!summary.Make(a,sizeof(DepthSummary),HostBuffer::For::Shaders)) return false;
        width=w; height=h;
        return true;
    }
    // Begin only on a free pair. A fresh comparison requires both copies.
    void Begin() {
        captured=0;
        recorded=false;
        if (width) *summary.As<DepthSummary>()={};
    }
    bool Capture(vk::CommandBuffer cb,SlotImage image,bool candidate) {
        const u32 bit=1u<<candidate;
        if (!width || recorded || !image.image || (captured & bit)) return false;
        captured|=bit;
        const vk::BufferImageCopy copy{.imageSubresource={vk::ImageAspectFlagBits::eDepth,image.mip,image.layer,1},
                                       .imageExtent={width,height,1}};
        cb.copyImageToBuffer(image.image,vk::ImageLayout::eGeneral,vk::Buffer{raw[candidate]},copy);
        return true;
    }
    bool Compare(vk::CommandBuffer cb,const DepthCompare& pipeline) {
        if (captured!=3 || recorded) return false;
        const vk::MemoryBarrier2 input{.srcStageMask=vk::PipelineStageFlagBits2::eTransfer,
            .srcAccessMask=vk::AccessFlagBits2::eTransferWrite,.dstStageMask=vk::PipelineStageFlagBits2::eComputeShader,
            .dstAccessMask=vk::AccessFlagBits2::eShaderRead};
        cb.pipelineBarrier2({.memoryBarrierCount=1,.pMemoryBarriers=&input});
        if (!pipeline.Record(cb,{vk::Buffer{raw[0]},0,Bytes()},{vk::Buffer{raw[1]},0,Bytes()},
                             {summary.Handle(),0,sizeof(DepthSummary)},width)) return false;
        const vk::MemoryBarrier2 output{.srcStageMask=vk::PipelineStageFlagBits2::eComputeShader,
            .srcAccessMask=vk::AccessFlagBits2::eShaderWrite,.dstStageMask=vk::PipelineStageFlagBits2::eHost,
            .dstAccessMask=vk::AccessFlagBits2::eHostRead};
        cb.pipelineBarrier2({.memoryBarrierCount=1,.pMemoryBarriers=&output});
        recorded=true;
        return true;
    }
    // Only after GPU completion. An incomplete dispatch is an error.
    const DepthSummary* Result() const {
        auto* r=summary.As<DepthSummary>();
        return recorded && r && r->Complete(width*height) ? r : nullptr;
    }
    // Same queue as Capture. The caller must wait for this transfer before reading.
    bool Evidence(vk::CommandBuffer cb,HostBuffer& out) const {
        auto* r=Result();
        if (!r || !r->different || out.Bytes()<2*Bytes()) return false;
        const vk::MemoryBarrier2 input{.srcStageMask=vk::PipelineStageFlagBits2::eTransfer,
            .srcAccessMask=vk::AccessFlagBits2::eTransferWrite,.dstStageMask=vk::PipelineStageFlagBits2::eTransfer,
            .dstAccessMask=vk::AccessFlagBits2::eTransferRead};
        cb.pipelineBarrier2({.memoryBarrierCount=1,.pMemoryBarriers=&input});
        for (u32 i=0;i<2;++i)
            cb.copyBuffer(vk::Buffer{raw[i]},out.Handle(),vk::BufferCopy{0,Bytes()*i,Bytes()});
        const vk::MemoryBarrier2 host{.srcStageMask=vk::PipelineStageFlagBits2::eTransfer,
            .srcAccessMask=vk::AccessFlagBits2::eTransferWrite,.dstStageMask=vk::PipelineStageFlagBits2::eHost,
            .dstAccessMask=vk::AccessFlagBits2::eHostRead};
        cb.pipelineBarrier2({.memoryBarrierCount=1,.pMemoryBarriers=&host});
        return true;
    }
};
} // namespace render::gpu
