// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "render_gpu/bindings.h"
#include <bit>
#include <span>

namespace render::gpu {
struct DepthSummary {
    u32 checked, different, inverseFirst, inverseLeft, inverseTop, right, bottom, maxGap;
    [[nodiscard]] float MaxAbs() const { return std::bit_cast<float>(maxGap); }
    // A missed dispatch is never an equal picture.
    [[nodiscard]] bool Complete(u32 expected) const {
        return expected && checked==expected && different<=checked && (!different || ~inverseFirst<checked);
    }
};
static_assert(sizeof(DepthSummary)==32);

// Use separate storage buffers at offset zero. Inputs contain tightly packed
// D32 copies. Caller owns barriers and keeps all three alive until completion.
class DepthCompare {
    vk::Device device{};
    vk::DescriptorSetLayout set{};
    vk::PipelineLayout layout{};
    vk::Pipeline pipeline{};
public:
    DepthCompare()=default;
    DepthCompare(const DepthCompare&)=delete;
    DepthCompare& operator=(const DepthCompare&)=delete;
    ~DepthCompare() {
        if (pipeline) device.destroyPipeline(pipeline);
        if (layout) device.destroyPipelineLayout(layout);
        if (set) device.destroyDescriptorSetLayout(set);
    }
    bool Make(vk::Device d,std::span<const u32> code) {
        if (device || code.empty()) return false;
        device=d;
        constexpr auto stage=vk::ShaderStageFlagBits::eCompute;
        vk::DescriptorSetLayoutBinding bindings[3];
        for (u32 i=0;i<3;++i)
            bindings[i]={.binding=i,.descriptorType=vk::DescriptorType::eStorageBuffer,
                         .descriptorCount=1,.stageFlags=stage};
        auto s=d.createDescriptorSetLayout({.flags=vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
            .bindingCount=3,.pBindings=bindings});
        if (s.result!=vk::Result::eSuccess) return false;
        set=s.value;
        const vk::PushConstantRange range{.stageFlags=stage,.size=8};
        auto l=d.createPipelineLayout({.setLayoutCount=1,.pSetLayouts=&set,
            .pushConstantRangeCount=1,.pPushConstantRanges=&range});
        if (l.result!=vk::Result::eSuccess) return false;
        layout=l.value;
        auto m=d.createShaderModule({.codeSize=code.size_bytes(),.pCode=code.data()});
        if (m.result!=vk::Result::eSuccess) return false;
        auto p=d.createComputePipeline({}, {.stage={.stage=stage,.module=m.value,.pName="main"},.layout=layout});
        d.destroyShaderModule(m.value);
        if (p.result!=vk::Result::eSuccess) return false;
        pipeline=p.value;
        return true;
    }
    bool Record(vk::CommandBuffer cb,BufferBinding ref,BufferBinding ours,BufferBinding result,u32 width) const {
        if (!pipeline || !width || !ref.bytes || ref.bytes!=ours.bytes || ref.bytes%4 ||
            ref.bytes/4%width || ref.bytes/4>65535*512u || result.bytes!=sizeof(DepthSummary) ||
            result.buffer==ours.buffer || result.buffer==ref.buffer || ours.buffer==ref.buffer) return false;
        const BufferBinding buffers[]{ref,ours,result};
        vk::DescriptorBufferInfo info[3];
        vk::WriteDescriptorSet writes[3];
        for (u32 i=0;i<3;++i) {
            if (!buffers[i].buffer || buffers[i].offset) return false;
            info[i]={.buffer=buffers[i].buffer,.range=buffers[i].bytes};
            writes[i]={.dstBinding=i,.descriptorCount=1,.descriptorType=vk::DescriptorType::eStorageBuffer,
                       .pBufferInfo=&info[i]};
        }
        const u32 dims[]{width,static_cast<u32>(ref.bytes/4)};
        cb.bindPipeline(vk::PipelineBindPoint::eCompute,pipeline);
        cb.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute,layout,0,3,writes);
        cb.pushConstants(layout,vk::ShaderStageFlagBits::eCompute,0,8,dims);
        cb.dispatch((dims[1]+511)/512,1,1);
        return true;
    }
};
} // namespace render::gpu
