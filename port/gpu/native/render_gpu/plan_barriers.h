// SPDX-License-Identifier: GPL-2.0-or-later
// plan_barriers: a planned barrier (render_core/frame_plan.h) in Vulkan's words. Every image stays in the general layout, as everywhere in this renderer; memory both queues touch is
// made for both (concurrent), so nothing changes hands.
#pragma once
#include "render_gpu/bindings.h"
#include <vector>
#include "render_core/frame_plan.h"

namespace render::gpu {
struct Scope {
    vk::PipelineStageFlags2 stages;
    vk::AccessFlags2 access;
};
inline Scope ScopeOf(WorkMask work, bool earlier) {
    using S = vk::PipelineStageFlagBits2;
    using A = vk::AccessFlagBits2;
    Scope s;
    const auto add = [&](Stage stage, vk::PipelineStageFlags2 at, vk::AccessFlags2 read, vk::AccessFlags2 write) {
        const bool r = (work & Work(stage, false)) != 0, w = (work & Work(stage, true)) != 0;
        if (r || w) s.stages |= at;
        if (r && !earlier) s.access |= read; // (an earlier read has nothing to bring out)
        if (w) s.access |= write;
    };
    const auto storage = A::eShaderStorageWrite;
    add(Stage::Index, S::eIndexInput, A::eIndexRead, {});
    add(Stage::Vertex, S::eVertexAttributeInput | S::eVertexShader, A::eVertexAttributeRead | A::eShaderRead | A::eUniformRead, storage);
    add(Stage::DepthTarget, S::eEarlyFragmentTests | S::eLateFragmentTests, A::eDepthStencilAttachmentRead, A::eDepthStencilAttachmentRead | A::eDepthStencilAttachmentWrite);
    add(Stage::Indirect, S::eDrawIndirect, A::eIndirectCommandRead, {});
    add(Stage::Pixel, S::eFragmentShader, A::eShaderRead | A::eUniformRead, storage);
    add(Stage::ColorTarget, S::eColorAttachmentOutput, A::eColorAttachmentRead, A::eColorAttachmentRead | A::eColorAttachmentWrite);
    add(Stage::Compute, S::eComputeShader, A::eShaderRead | A::eUniformRead, storage);
    add(Stage::Copy, S::eAllTransfer, A::eTransferRead, A::eTransferWrite);
    if (earlier) s.access &= A::eShaderStorageWrite | A::eDepthStencilAttachmentWrite | A::eColorAttachmentWrite | A::eTransferWrite;
    return s;
}
/// Where a resource lives for the commands
struct Home {
    vk::Buffer buffer;
    u64 offset{};
    vk::Image image;
    vk::ImageAspectFlags aspect;
};
struct BarrierBatch {
    std::vector<vk::MemoryBarrier2> memory;
    std::vector<vk::BufferMemoryBarrier2> buffers;
    std::vector<vk::ImageMemoryBarrier2> images;
    /// `home`: Key -> Home
    template <class F>
    void Add(const PlannedBarrier& b, F&& home) {
        const Scope from = ScopeOf(b.from, true), to = ScopeOf(b.to, false);
        if (!b.resource.valid()) {
            memory.push_back({.srcStageMask = from.stages, .srcAccessMask = from.access, .dstStageMask = to.stages, .dstAccessMask = from.access ? to.access : vk::AccessFlags2{}});
            return;
        }
        const Home h = home(b.resource);
        if (b.image) {
            const auto count = [](u32 a, u32 e) { return e == ~0u ? VK_REMAINING_MIP_LEVELS : e - a; };
            images.push_back({.srcStageMask = from.stages, .srcAccessMask = from.access, .dstStageMask = to.stages, .dstAccessMask = to.access, .oldLayout = vk::ImageLayout::eGeneral, .newLayout = vk::ImageLayout::eGeneral,
                              .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = h.image,
                              .subresourceRange = {h.aspect, b.part.mip, count(b.part.mip, b.part.mip_end), b.part.layer, count(b.part.layer, b.part.layer_end)}});
            return;
        }
        buffers.push_back({.srcStageMask = from.stages, .srcAccessMask = from.access, .dstStageMask = to.stages, .dstAccessMask = to.access, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                           .buffer = h.buffer, .offset = h.offset + b.part.begin, .size = b.part.end - b.part.begin});
    }
    void Record(vk::CommandBuffer cb) const {
        if (memory.empty() && buffers.empty() && images.empty()) return;
        cb.pipelineBarrier2({.memoryBarrierCount = static_cast<u32>(memory.size()), .pMemoryBarriers = memory.data(), .bufferMemoryBarrierCount = static_cast<u32>(buffers.size()), .pBufferMemoryBarriers = buffers.data(),
                             .imageMemoryBarrierCount = static_cast<u32>(images.size()), .pImageMemoryBarriers = images.data()});
    }
};
} // namespace render::gpu
