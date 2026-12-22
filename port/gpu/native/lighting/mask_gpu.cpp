// SPDX-License-Identifier: GPL-2.0-or-later
#include "render_core/empty_gpu.h"
#include "lighting/mask_gpu.h"

namespace lighting {
namespace {
/// The recompiler's push constants (resource.h PushData): these programs look at none of them
constexpr std::array<u8, 84> Push{};
constexpr auto Both = vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment;
} // namespace
MaskGpu::~MaskGpu() {
    if (!device_) return;
    device_.destroyPipeline(volume_);
    for (const vk::Pipeline p : strips_) device_.destroyPipeline(p);
    device_.destroyPipelineLayout(volume_layout_), device_.destroyPipelineLayout(strip_layout_), device_.destroyDescriptorSetLayout(volume_set_), device_.destroyDescriptorSetLayout(strip_set_);
}
const char* MaskGpu::Load(const std::array<std::span<const u32>, 3>& code, vk::Format target, vk::Format depth) {
    if (volume_) return nullptr;
    if (target != vk::Format::eR8G8B8A8Unorm || depth != vk::Format::eD32SfloatS8Uint) return "formats this mask has never had";
    using T = vk::DescriptorType;
    const auto layout = [&](std::initializer_list<vk::DescriptorSetLayoutBinding> slots, vk::DescriptorSetLayout& set, vk::PipelineLayout& to) {
        const auto s = device_.createDescriptorSetLayout({.flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR, .bindingCount = static_cast<u32>(slots.size()), .pBindings = slots.begin()});
        if (s.result != vk::Result::eSuccess) return false;
        set = s.value;
        const vk::PushConstantRange push{.stageFlags = Both, .size = sizeof Push};
        const auto l = device_.createPipelineLayout({.setLayoutCount = 1, .pSetLayouts = &set, .pushConstantRangeCount = 1, .pPushConstantRanges = &push});
        return to = l.value, l.result == vk::Result::eSuccess;
    };
    // (as the modules number them. The strip's vertex program binds nothing it looks at)
    if (!layout({{0, T::eStorageBuffer, 1, vk::ShaderStageFlagBits::eVertex}}, volume_set_, volume_layout_) ||
        !layout({{0, T::eStorageBuffer, 1, vk::ShaderStageFlagBits::eFragment}, {1, T::eSampledImage, 1, vk::ShaderStageFlagBits::eFragment}, {2, T::eSampledImage, 1, vk::ShaderStageFlagBits::eFragment}, {3, T::eSampler, 1, vk::ShaderStageFlagBits::eFragment}}, strip_set_, strip_layout_)) return "a layout";
    std::array<vk::ShaderModule, 3> modules;
    bool made = true;
    for (u32 i = 0; i < 3; ++i) {
        const auto m = device_.createShaderModule({.codeSize = code[i].size_bytes(), .pCode = code[i].data()});
        modules[i] = m.value, made = made && m.result == vk::Result::eSuccess;
    }
    const auto pipeline = [&](int component) -> vk::Pipeline { // (-1: the volume)
        const bool strip = component >= 0;
        const std::array<vk::PipelineShaderStageCreateInfo, 2> stages{{{.stage = vk::ShaderStageFlagBits::eVertex, .module = modules[strip ? 1 : 0], .pName = "main"}, {.stage = vk::ShaderStageFlagBits::eFragment, .module = modules[2], .pName = "main"}}};
        const vk::VertexInputBindingDescription stream{.binding = 0, .stride = 16};
        const vk::VertexInputAttributeDescription corner{.location = 0, .binding = 0, .format = vk::Format::eR32G32B32A32Sfloat};
        const vk::PipelineVertexInputStateCreateInfo vertices{.vertexBindingDescriptionCount = 1, .pVertexBindingDescriptions = &stream, .vertexAttributeDescriptionCount = 1, .pVertexAttributeDescriptions = &corner};
        const vk::PipelineInputAssemblyStateCreateInfo shape{.topology = strip ? vk::PrimitiveTopology::eTriangleStrip : vk::PrimitiveTopology::eTriangleList};
        const vk::PipelineViewportStateCreateInfo view{.viewportCount = 1, .scissorCount = 1};
        const vk::PipelineRasterizationDepthClipStateCreateInfoEXT clip{.depthClipEnable = true};
        const vk::PipelineRasterizationStateCreateInfo raster{.pNext = &clip, .depthClampEnable = true, .frontFace = vk::FrontFace::eClockwise, .lineWidth = 1.f};
        const vk::PipelineMultisampleStateCreateInfo one{.rasterizationSamples = vk::SampleCountFlagBits::e1};
        using O = vk::StencilOp;
        using C = vk::CompareOp;
        const vk::StencilOpState rest{O::eKeep, O::eKeep, O::eKeep, C::eAlways, 7, 7, strip ? 1u : 0u};
        vk::StencilOpState front = rest, back = rest;
        if (strip) front.compareOp = C::eEqual, front.passOp = O::eDecrementAndClamp;
        else front.depthFailOp = O::eIncrementAndWrap, back.depthFailOp = O::eDecrementAndWrap;
        const vk::PipelineDepthStencilStateCreateInfo depth_state{.depthTestEnable = !strip, .depthWriteEnable = false, .depthCompareOp = strip ? C::eAlways : C::eLess, .stencilTestEnable = true, .front = front, .back = back};
        const vk::PipelineColorBlendAttachmentState through{.colorWriteMask = static_cast<vk::ColorComponentFlags>(strip ? 1u << component : 0u)};
        const vk::PipelineColorBlendStateCreateInfo blend{.attachmentCount = 1, .pAttachments = &through};
        const std::array<vk::DynamicState, 2> moving{vk::DynamicState::eViewport, vk::DynamicState::eScissor};
        const vk::PipelineDynamicStateCreateInfo dynamic{.dynamicStateCount = 2, .pDynamicStates = moving.data()};
        const vk::PipelineRenderingCreateInfo into{.colorAttachmentCount = 1, .pColorAttachmentFormats = &target, .depthAttachmentFormat = depth, .stencilAttachmentFormat = depth};
        const auto p = device_.createGraphicsPipeline({}, {.pNext = &into, .stageCount = strip ? 2u : 1u, .pStages = stages.data(), .pVertexInputState = &vertices, .pInputAssemblyState = &shape, .pViewportState = &view, .pRasterizationState = &raster,
                                                           .pMultisampleState = &one, .pDepthStencilState = &depth_state, .pColorBlendState = &blend, .pDynamicState = &dynamic, .layout = strip ? strip_layout_ : volume_layout_});
        made = made && p.result == vk::Result::eSuccess;
        return p.value;
    };
    if (made) {
        volume_ = pipeline(-1);
        for (u32 i = 0; i < MaskLights; ++i) strips_[i] = pipeline(static_cast<int>(i));
    }
    for (const vk::ShaderModule m : modules) device_.destroyShaderModule(m);
    return made ? nullptr : "a pipeline";
}
bool MaskGpu::Resolves(const Mask& plan, const MaskBindings& b, std::string& why) const {
    const auto no = [&](const char* what) { return why = std::string{"light mask: "} + what + " is not there", false; };
    if (!b.target) return no("its image");
    if (plan.spots.empty()) return true;
    if (!volume_) return no("its pipelines");
    if (!b.stencil || !b.depth) return no("the depth");
    if (!b.sampler) return no("the sampler");
    if (!b.camera.buffer || b.camera.bytes < plan.camera.bytes || plan.volumes.size() != plan.spots.size() || !b.block.buffer || b.block.bytes < MaskBlock) return no("a buffer");
    if (b.shadows.size() != plan.spots.size()) return no("a shadow map");
    for (const vk::ImageView s : b.shadows) if (!s) return no("a shadow map");
    return true;
}
void MaskGpu::Encode(vk::CommandBuffer cb, const Mask& plan, const MaskBindings& b) const {
    Prefix(cb,plan,b,2*static_cast<u32>(plan.spots.size()));
}
void MaskGpu::Prefix(vk::CommandBuffer cb,const Mask& plan,const MaskBindings& b,u32 draws) const {
    constexpr auto General = vk::ImageLayout::eGeneral;
    const vk::Rect2D all{{0, 0}, {plan.width, plan.height}};
    const vk::RenderingAttachmentInfo colour{.imageView = b.target, .imageLayout = General, .loadOp = vk::AttachmentLoadOp::eClear, .storeOp = vk::AttachmentStoreOp::eStore};
    const vk::RenderingAttachmentInfo depth{.imageView = b.stencil, .imageLayout = General, .loadOp = vk::AttachmentLoadOp::eLoad, .storeOp = vk::AttachmentStoreOp::eNone}; // (it stays as it is, and is looked at meanwhile)
    const vk::RenderingAttachmentInfo stencil{.imageView = b.stencil, .imageLayout = General, .loadOp = vk::AttachmentLoadOp::eLoad, .storeOp = vk::AttachmentStoreOp::eStore};
    const bool lit = !plan.spots.empty();
    cb.beginRendering({.renderArea = all, .layerCount = 1, .colorAttachmentCount = 1, .pColorAttachments = &colour, .pDepthAttachment = lit ? &depth : nullptr, .pStencilAttachment = lit ? &stencil : nullptr});
    if (lit) {
        const float w = static_cast<float>(plan.width), h = static_cast<float>(plan.height);
        const vk::Viewport view{0, h, w, -h, 0, 1};
        cb.setViewport(0, view), cb.setScissor(0, all);
    }
    for (std::size_t i = 0; i < plan.spots.size() && 2*i<draws; ++i) {
        const SpotFact& s = plan.spots[i];
        using T = vk::DescriptorType;
        const vk::DescriptorBufferInfo camera{b.camera.buffer, b.camera.offset, b.camera.bytes}, constants{b.block.buffer, b.block.offset + i * SpotStride, sizeof(SpotConstants)};
        const vk::WriteDescriptorSet volume{.dstBinding = 0, .descriptorCount = 1, .descriptorType = T::eStorageBuffer, .pBufferInfo = &camera};
        cb.bindPipeline(vk::PipelineBindPoint::eGraphics, volume_);
        cb.pushDescriptorSetKHR(vk::PipelineBindPoint::eGraphics, volume_layout_, 0, volume);
        cb.pushConstants(volume_layout_, Both, 0, sizeof Push, Push.data());
        cb.bindVertexBuffers(0, b.block.buffer, b.block.offset + VolumeStart);
        if (!render::NoDraws()) cb.draw(36, 1, static_cast<u32>(36 * i), 0);
        if (2*i+1==draws) break;
        const vk::DescriptorImageInfo picture{{}, b.depth, General}, shadow{{}, b.shadows[i], General}, compares{b.sampler, {}, vk::ImageLayout::eUndefined};
        const std::array<vk::WriteDescriptorSet, 4> strip{{{.dstBinding = 0, .descriptorCount = 1, .descriptorType = T::eStorageBuffer, .pBufferInfo = &constants}, {.dstBinding = 1, .descriptorCount = 1, .descriptorType = T::eSampledImage, .pImageInfo = &picture},
                                                           {.dstBinding = 2, .descriptorCount = 1, .descriptorType = T::eSampledImage, .pImageInfo = &shadow}, {.dstBinding = 3, .descriptorCount = 1, .descriptorType = T::eSampler, .pImageInfo = &compares}}};
        cb.bindPipeline(vk::PipelineBindPoint::eGraphics, strips_[s.slot]);
        cb.pushDescriptorSetKHR(vk::PipelineBindPoint::eGraphics, strip_layout_, 0, strip);
        cb.pushConstants(strip_layout_, Both, 0, sizeof Push, Push.data());
        cb.bindVertexBuffers(0, b.block.buffer, b.block.offset + Corners);
        if (!render::NoDraws()) cb.draw(4, 1, 0, 0);
    }
    cb.endRendering();
}
} // namespace lighting
