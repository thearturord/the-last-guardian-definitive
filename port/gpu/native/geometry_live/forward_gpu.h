// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "render_core/empty_gpu.h"
#include "geometry_live/gpu.h"
namespace geometry::live {
struct SortedDraw {
    Gpu::Handles pipeline;
    vk::DescriptorSet set;
    vk::Buffer index;
    u64 offset{};
    u32 count{},first{},cull{};
    vk::Buffer vertex{};
    u64 vertex_offset{};
};
// Inside a six-colour rendering scope with D32S8. Any size: each launch
// compares its own pictures before it takes a list over.
inline void EncodeSorted(vk::CommandBuffer cb,std::span<const SortedDraw> draws,vk::Extent2D size,bool leading=false) {
    const vk::Rect2D area{{0,0},size};
    const float w=float(size.width),h=float(size.height);
    cb.setViewportWithCount(vk::Viewport{0,h,w,-h,0,1});
    cb.setScissorWithCount(area);
    cb.setDepthTestEnable(true);
    cb.setDepthWriteEnable(!leading);
    cb.setDepthCompareOp(vk::CompareOp::eLessOrEqual);
    cb.setStencilTestEnable(true);
    cb.setFrontFace(vk::FrontFace::eClockwise);
    constexpr auto both=vk::StencilFaceFlagBits::eFrontAndBack;
    cb.setStencilOp(both,vk::StencilOp::eKeep,vk::StencilOp::eKeep,vk::StencilOp::eKeep,vk::CompareOp::eAlways);
    cb.setStencilReference(both,0);
    cb.setStencilCompareMask(both,255);
    cb.setStencilWriteMask(both,255);
    const std::array<float,32> push{w/2,h/2,w/2,-h/2};
    for(const auto& draw:draws) {
        const auto& p=draw.pipeline;
        cb.bindPipeline(vk::PipelineBindPoint::eGraphics,p.pipeline);
        cb.setCullMode(vk::CullModeFlags(draw.cull));
        cb.bindDescriptorSets(vk::PipelineBindPoint::eGraphics,p.layout,0,draw.set,{});
        cb.pushConstants(p.layout,vk::ShaderStageFlagBits::eVertex|vk::ShaderStageFlagBits::eFragment,0,128,push.data());
        if(draw.vertex) cb.bindVertexBuffers(0,draw.vertex,draw.vertex_offset);
        cb.bindIndexBuffer(draw.index,draw.offset,vk::IndexType::eUint16);
        if (!render::NoDraws()) cb.drawIndexed(draw.count,1,draw.first,0,0);
    }
}
} // namespace geometry::live
