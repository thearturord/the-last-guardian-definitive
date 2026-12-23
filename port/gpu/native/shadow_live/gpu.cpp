// SPDX-License-Identifier: GPL-2.0-or-later
#include "shadow_live/gpu.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <utility>
#include "video_core/host_shaders/shadow_cells_vert.h"
#include "video_core/host_shaders/shadow_cutout_frag.h"
#include "video_core/host_shaders/shadow_cutout_mark_frag.h"
#include "video_core/host_shaders/shadow_cutout_vert.h"
#include "video_core/host_shaders/shadow_group_blend_vert.h"
#include "video_core/host_shaders/shadow_group_cutout_vert.h"
#include "video_core/host_shaders/shadow_group_tiles_vert.h"
#include "video_core/host_shaders/shadow_group_vert.h"
#include "video_core/host_shaders/shadow_mark_frag.h"
#include "video_core/host_shaders/shadow_packed_vert.h"
#include "video_core/host_shaders/shadow_rigid_vert.h"
#include "video_core/host_shaders/shadow_tiles_compare_frag.h"
#include "video_core/host_shaders/shadow_tiles_frag.h"
#include "video_core/host_shaders/shadow_tiles_vert.h"
#include "video_core/host_shaders/shadow_tiles_whole_vert.h"

namespace shadow::live {
namespace {
vk::ShaderModule Module(vk::Device device, std::span<const u32> code) {
    const auto [r, m] = device.createShaderModule({.codeSize = code.size_bytes(), .pCode = code.data()});
    return r == vk::Result::eSuccess ? m : vk::ShaderModule{};
}
std::span<const u32> VertexCode(DepthVariant v) {
    switch (v) {
    case DepthVariant::RigidOpaque: return SHADOW_RIGID_VERT;
    case DepthVariant::Cutout: return SHADOW_CUTOUT_VERT;
    case DepthVariant::GroupOpaque: return SHADOW_GROUP_VERT;
    case DepthVariant::GroupCutout: return SHADOW_GROUP_CUTOUT_VERT;
    case DepthVariant::PackedOpaque: return SHADOW_PACKED_VERT;
    case DepthVariant::GroupBlendCutout: return SHADOW_GROUP_BLEND_VERT;
    case DepthVariant::CutoutCells: return SHADOW_CELLS_VERT;
    default: return {};
    }
}
} // namespace

const char* Gpu::Make(const DeviceFacts& d) {
    if (!tried_) tried_ = true, d_ = d, why_ = Objects();
    return why_;
}
const char* Gpu::Objects() {
    const vk::Device device = d_.device;
    std::array<vk::DescriptorSetLayoutBinding, BindingCount> bindings{};
    for (u32 i = 0; i < BindingCount; ++i) {
        const bool image = i == AlphaTexture || i == OtherTexture;
        bindings[i] = {.binding = i, .descriptorType = image ? vk::DescriptorType::eCombinedImageSampler : vk::DescriptorType::eStorageBuffer, .descriptorCount = 1,
                       .stageFlags = image ? vk::ShaderStageFlagBits::eFragment : i == Marks ? vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment : vk::ShaderStageFlags{vk::ShaderStageFlagBits::eVertex}};
    }
    const auto [sr, set] = device.createDescriptorSetLayout({.flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR, .bindingCount = BindingCount, .pBindings = bindings.data()});
    if (sr != vk::Result::eSuccess) return "descriptor set layout";
    set_layout_ = set;
    const vk::PushConstantRange range{.stageFlags = vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment, .offset = 0, .size = sizeof(PushConstants)};
    const auto [lr, layout] = device.createPipelineLayout({.setLayoutCount = 1, .pSetLayouts = &set_layout_, .pushConstantRangeCount = 1, .pPushConstantRanges = &range});
    if (lr != vk::Result::eSuccess) return "pipeline layout";
    layout_ = layout;
    if (d_.images == 0) return nullptr;
    const VkImageCreateInfo ci{.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = static_cast<VkFormat>(d_.format), .extent = {Size(), Size(), 1}, .mipLevels = 1,
                               .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                               .usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
                               .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    VmaAllocationCreateInfo on_device{};
    on_device.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    VmaAllocation image_memory{};
    if (vmaCreateImage(d_.allocator, &ci, &on_device, &image_, &image_memory, nullptr) != VK_SUCCESS) return "our depth image";
    const auto [vr, view] = device.createImageView({.image = vk::Image{image_}, .viewType = vk::ImageViewType::e2D, .format = d_.format,
                                                    .subresourceRange = {vk::ImageAspectFlagBits::eDepth, 0, 1, 0, 1}});
    if (vr != vk::Result::eSuccess) return "our depth view";
    view_ = view;
    if (!host_.Make(d_.allocator, ImageBytes() * d_.images, gpu::HostBuffer::For::Reading)) return "readback buffer";
    return nullptr;
}
vk::Pipeline Gpu::Find(const PipelineKey& key, bool marks) const {
    const auto& all = pipelines_[marks];
    const auto it = std::find_if(all.begin(), all.end(), [&](const auto& p) { return p.first == key; });
    return it != all.end() ? it->second : vk::Pipeline{};
}
void Gpu::MakePipeline(const PipelineKey& key, bool marks) {
    auto& all = pipelines_[marks];
    if (VertexCode(key.variant).empty() || std::any_of(all.begin(), all.end(), [&](const auto& p) { return p.first == key; })) return;
    const vk::Device device = d_.device;
    const vk::ShaderModule vert = Module(device, VertexCode(key.variant)), frag = IsCutout(key.variant) ? marks ? Module(device, SHADOW_CUTOUT_MARK_FRAG) : Module(device, SHADOW_CUTOUT_FRAG) : marks ? Module(device, SHADOW_MARK_FRAG) : vk::ShaderModule{};
    const std::array<vk::PipelineShaderStageCreateInfo, 2> stages{{{.stage = vk::ShaderStageFlagBits::eVertex, .module = vert, .pName = "main"},
                                                                   {.stage = vk::ShaderStageFlagBits::eFragment, .module = frag, .pName = "main"}}};
    const vk::PipelineVertexInputStateCreateInfo no_input{};
    const vk::PipelineInputAssemblyStateCreateInfo triangles{.topology = vk::PrimitiveTopology::eTriangleList};
    const vk::PipelineViewportStateCreateInfo viewport{.viewportCount = 1, .scissorCount = 1};
    // clamped and clipped, as the game's spot pipelines (device.txt: clamp 1, clip 1)
    vk::PipelineRasterizationDepthClipStateCreateInfoEXT clip{.depthClipEnable = true};
    const vk::PipelineRasterizationStateCreateInfo raster{
        .pNext = d_.depth_clip_enable ? &clip : nullptr, .depthClampEnable = d_.depth_clip_enable, .polygonMode = vk::PolygonMode::eFill,
        .cullMode = key.cull == CullMode::Back ? vk::CullModeFlagBits::eBack : key.cull == CullMode::Front ? vk::CullModeFlagBits::eFront : vk::CullModeFlags{},
        .frontFace = key.front == FrontFace::Clockwise ? vk::FrontFace::eClockwise : vk::FrontFace::eCounterClockwise,
        .depthBiasEnable = key.bias_constant != 0.f || key.bias_slope != 0.f, .depthBiasConstantFactor = key.bias_constant, .depthBiasSlopeFactor = key.bias_slope, .lineWidth = 1.f};
    const vk::PipelineMultisampleStateCreateInfo one_sample{.rasterizationSamples = vk::SampleCountFlagBits::e1};
    const vk::PipelineDepthStencilStateCreateInfo depth{.depthTestEnable = true, .depthWriteEnable = true, .depthCompareOp = vk::CompareOp::eLessOrEqual};
    const vk::PipelineColorBlendStateCreateInfo no_color{};
    // (depth write is dynamic so that a probe uses the very pipeline of the draw it tests: the same positions bit for bit)
    const std::array<vk::DynamicState, 3> dynamic{vk::DynamicState::eViewport, vk::DynamicState::eScissor, vk::DynamicState::eDepthWriteEnable};
    const vk::PipelineDynamicStateCreateInfo dynamic_info{.dynamicStateCount = static_cast<u32>(dynamic.size()), .pDynamicStates = dynamic.data()};
    const vk::PipelineRenderingCreateInfo rendering{.depthAttachmentFormat = d_.format};
    vk::Pipeline made{};
    if (vert && (frag || (!IsCutout(key.variant) && !marks)) && key.compare == CompareOp::LessEqual) {
        const auto [r, p] = device.createGraphicsPipeline({}, {.pNext = &rendering, .stageCount = frag ? 2u : 1u, .pStages = stages.data(), .pVertexInputState = &no_input,
                                                               .pInputAssemblyState = &triangles, .pViewportState = &viewport, .pRasterizationState = &raster, .pMultisampleState = &one_sample,
                                                               .pDepthStencilState = &depth, .pColorBlendState = &no_color, .pDynamicState = &dynamic_info, .layout = layout_});
        if (r == vk::Result::eSuccess) made = p;
    }
    if (vert) device.destroyShaderModule(vert);
    if (frag) device.destroyShaderModule(frag);
    all.emplace_back(key, made);
}


void Gpu::Record(vk::CommandBuffer cmd, const SlotImage& slot, std::span<const std::span<const Command>> units, const Bindings& b) const {
    const auto barrier = [&](vk::PipelineStageFlags2 to, vk::AccessFlags2 access) {
        const vk::MemoryBarrier2 all{.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands, .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite, .dstStageMask = to, .dstAccessMask = access};
        cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &all});
    };
    const auto full = [&] { barrier(vk::PipelineStageFlagBits2::eAllCommands, vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite); };
    const auto copy = [&](vk::Image from, u32 mip, u32 layer, u64 at) {
        const vk::BufferImageCopy region{.bufferOffset = at, .imageSubresource = {vk::ImageAspectFlagBits::eDepth, mip, layer, 1}, .imageExtent = {Size(), Size(), 1}};
        cmd.copyImageToBuffer(from, vk::ImageLayout::eGeneral, host_.Handle(), region);
    };
    full();
    copy(slot.image, slot.mip, slot.layer, 0);
    const vk::ImageMemoryBarrier2 fresh{.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands, .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
                                        .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands, .dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
                                        .oldLayout = vk::ImageLayout::eUndefined, .newLayout = vk::ImageLayout::eGeneral, .image = vk::Image{image_},
                                        .subresourceRange = {vk::ImageAspectFlagBits::eDepth, 0, 1, 0, 1}};
    cmd.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &fresh});
    for (std::size_t i = 0; i < units.size(); ++i) {
        Encode(cmd, units[i], b);
        full();
        copy(vk::Image{image_}, 0, 0, ImageBytes() * (i + 1));
        full();
    }
    barrier(vk::PipelineStageFlagBits2::eHost, vk::AccessFlagBits2::eHostRead);
}

const char* LayerImage::Make(vk::Device device, VmaAllocator allocator, vk::Format format) {
    if (tried_) return format == format_ ? why_ : "another format";
    tried_ = true, format_ = format;
    const VkImageCreateInfo ci{.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = static_cast<VkFormat>(format), .extent = {Gpu::Size(), Gpu::Size(), 1}, .mipLevels = 1,
                               .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                               .usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
                               .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    VmaAllocationCreateInfo on_device{};
    on_device.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    VmaAllocation memory{};
    why_ = vmaCreateImage(allocator, &ci, &on_device, &image_, &memory, nullptr) == VK_SUCCESS ? nullptr : "the layer's image";
    if (why_ != nullptr) return why_;
    const auto [r, view] = device.createImageView({.image = vk::Image{image_}, .viewType = vk::ImageViewType::e2D, .format = format, .subresourceRange = {vk::ImageAspectFlagBits::eDepth, 0, 1, 0, 1}});
    if (r == vk::Result::eSuccess) view_ = view; // (without one the layer is always copied whole)
    return why_;
}
namespace {
vk::ImageCopy WholeSlot(const SlotImage& slot, bool from_slot) {
    const vk::ImageSubresourceLayers theirs{vk::ImageAspectFlagBits::eDepth, slot.mip, slot.layer, 1}, ours{vk::ImageAspectFlagBits::eDepth, 0, 0, 1};
    return {.srcSubresource = from_slot ? theirs : ours, .dstSubresource = from_slot ? ours : theirs, .extent = {Gpu::Size(), Gpu::Size(), 1}};
}
} // namespace
void LayerImage::Take(vk::CommandBuffer cmd, const SlotImage& slot) const {
    // (all of it is written: what it held is let go)
    const vk::ImageMemoryBarrier2 fresh{.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands, .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
                                        .dstStageMask = vk::PipelineStageFlagBits2::eCopy, .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
                                        .oldLayout = vk::ImageLayout::eUndefined, .newLayout = vk::ImageLayout::eGeneral, .image = vk::Image{image_},
                                        .subresourceRange = {format_ == vk::Format::eD32SfloatS8Uint ? vk::ImageAspectFlagBits::eDepth | vk::ImageAspectFlagBits::eStencil
                                                                                                    : vk::ImageAspectFlags{vk::ImageAspectFlagBits::eDepth}, 0, 1, 0, 1}};
    cmd.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &fresh});
    cmd.copyImage(slot.image, vk::ImageLayout::eGeneral, vk::Image{image_}, vk::ImageLayout::eGeneral, WholeSlot(slot, true));
}
void LayerImage::Give(vk::CommandBuffer cmd, const SlotImage& slot) const {
    cmd.copyImage(vk::Image{image_}, vk::ImageLayout::eGeneral, slot.image, vk::ImageLayout::eGeneral, WholeSlot(slot, false));
}

const char* TileMarks::Make(vk::Device device, VmaAllocator allocator, vk::DescriptorSetLayout set, vk::PipelineLayout layout, vk::Format format) {
    if (tried_) return why_;
    tried_ = true, why_ = "the tile marks";
    (void)set;
    for (VkBuffer& b : marks_) {
        const VkBufferCreateInfo ci{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = Bytes, .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
        VmaAllocationCreateInfo on_device{};
        on_device.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
        VmaAllocation memory{};
        if (vmaCreateBuffer(allocator, &ci, &on_device, &b, &memory, nullptr) != VK_SUCCESS) return why_;
    }
    if (!found_.Make(allocator, 16, gpu::HostBuffer::For::Shaders)) return why_;
    const vk::ShaderModule tiles = Module(device, SHADOW_TILES_VERT), whole = Module(device, SHADOW_TILES_WHOLE_VERT), depth_of = Module(device, SHADOW_TILES_FRAG), compare = Module(device, SHADOW_TILES_COMPARE_FRAG);
    const auto make = [&](vk::ShaderModule vert, vk::ShaderModule frag, bool writes) {
        const std::array<vk::PipelineShaderStageCreateInfo, 2> stages{{{.stage = vk::ShaderStageFlagBits::eVertex, .module = vert, .pName = "main"}, {.stage = vk::ShaderStageFlagBits::eFragment, .module = frag, .pName = "main"}}};
        const vk::PipelineVertexInputStateCreateInfo no_input{};
        const vk::PipelineInputAssemblyStateCreateInfo shape{.topology = writes ? vk::PrimitiveTopology::eTriangleStrip : vk::PrimitiveTopology::eTriangleList};
        const vk::PipelineViewportStateCreateInfo viewport{.viewportCount = 1, .scissorCount = 1};
        const vk::PipelineRasterizationStateCreateInfo raster{.polygonMode = vk::PolygonMode::eFill, .cullMode = vk::CullModeFlags{}, .lineWidth = 1.f};
        const vk::PipelineMultisampleStateCreateInfo one_sample{.rasterizationSamples = vk::SampleCountFlagBits::e1};
        const vk::PipelineDepthStencilStateCreateInfo depth{.depthTestEnable = writes, .depthWriteEnable = writes, .depthCompareOp = vk::CompareOp::eAlways};
        const vk::PipelineColorBlendStateCreateInfo no_color{};
        const std::array<vk::DynamicState, 2> dynamic{vk::DynamicState::eViewport, vk::DynamicState::eScissor};
        const vk::PipelineDynamicStateCreateInfo dynamic_info{.dynamicStateCount = static_cast<u32>(dynamic.size()), .pDynamicStates = dynamic.data()};
        const vk::PipelineRenderingCreateInfo rendering{.depthAttachmentFormat = writes ? format : vk::Format::eUndefined};
        if (!vert || !frag) return vk::Pipeline{};
        const auto [r, p] = device.createGraphicsPipeline({}, {.pNext = &rendering, .stageCount = 2, .pStages = stages.data(), .pVertexInputState = &no_input, .pInputAssemblyState = &shape, .pViewportState = &viewport,
                                                               .pRasterizationState = &raster, .pMultisampleState = &one_sample, .pDepthStencilState = &depth, .pColorBlendState = &no_color, .pDynamicState = &dynamic_info, .layout = layout});
        return r == vk::Result::eSuccess ? p : vk::Pipeline{};
    };
    restore_ = make(tiles, depth_of, true), compare_ = make(whole, compare, false);
    if (const vk::ShaderModule reach = Module(device, SHADOW_GROUP_TILES_VERT)) {
        const vk::PipelineShaderStageCreateInfo stage{.stage = vk::ShaderStageFlagBits::eVertex, .module = reach, .pName = "main"};
        const vk::PipelineVertexInputStateCreateInfo no_input{};
        const vk::PipelineInputAssemblyStateCreateInfo points{.topology = vk::PrimitiveTopology::ePointList};
        const vk::PipelineRasterizationStateCreateInfo nothing{.rasterizerDiscardEnable = true, .lineWidth = 1.f};
        const vk::PipelineRenderingCreateInfo rendering{};
        const auto [r, p] = device.createGraphicsPipeline({}, {.pNext = &rendering, .stageCount = 1, .pStages = &stage, .pVertexInputState = &no_input, .pInputAssemblyState = &points, .pRasterizationState = &nothing, .layout = layout});
        if (r == vk::Result::eSuccess) reach_ = p;
        device.destroyShaderModule(reach);
    }
    for (const vk::ShaderModule m : {tiles, whole, depth_of, compare}) if (m) device.destroyShaderModule(m);
    if (!restore_ || !compare_ || !reach_) return why_;
    made_ = true;
    return why_ = nullptr;
}
void TileMarks::Bind(vk::CommandBuffer cmd, vk::PipelineLayout layout, u32 turn) const {
    const vk::DescriptorBufferInfo at{.buffer = vk::Buffer{marks_[turn & 1]}, .offset = 0, .range = Bytes};
    cmd.pushDescriptorSetKHR(vk::PipelineBindPoint::eGraphics, layout, 0, vk::WriteDescriptorSet{.dstBinding = Marks, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &at});
}
void TileMarks::Reach(vk::CommandBuffer cmd, vk::PipelineLayout layout, u32 turn, std::span<const GroupReach> groups, u64 alignment) const {
    if (groups.empty()) return;
    struct {
        std::array<float, 16> clip;
        std::array<float, 4> centre, extent;
        u32 flags, args_word, side;
        float near;
    } push{};
    static_assert(sizeof push <= sizeof(PushConstants));
    cmd.beginRendering({.renderArea = {{0, 0}, {Gpu::Size(), Gpu::Size()}}, .layerCount = 1});
    cmd.bindPipeline(vk::PipelineBindPoint::eGraphics, reach_);
    Bind(cmd, layout, turn);
    for (const GroupReach& g : groups) {
        const u64 args_at = g.args.offset - g.args.offset % std::max<u64>(alignment, 4);
        const std::array<vk::DescriptorBufferInfo, 3> at{{{g.records.buffer, g.records.offset, g.records.bytes}, g.list.buffer ? vk::DescriptorBufferInfo{g.list.buffer, g.list.offset, g.list.bytes} : vk::DescriptorBufferInfo{g.records.buffer, g.records.offset, g.records.bytes},
                                                          {g.args.buffer, args_at, g.args.offset - args_at + 20}}};
        const auto write = [&](u32 binding, const vk::DescriptorBufferInfo& b) { return vk::WriteDescriptorSet{.dstBinding = binding, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &b}; };
        const std::array<vk::WriteDescriptorSet, 3> writes{write(Records, at[0]), write(Kept, at[1]), write(BlendWeights, at[2])};
        cmd.pushDescriptorSetKHR(vk::PipelineBindPoint::eGraphics, layout, 0, vk::ArrayProxy<const vk::WriteDescriptorSet>{g.args.buffer ? 3u : 2u, writes.data()});
        // the near plane in clip w: z = a w + b for every point (a light's matrix is a plain perspective one), and nothing with z below 0 is drawn
        const auto& m = g.clip_from_world;
        const float ww = m[12] * m[12] + m[13] * m[13] + m[14] * m[14], a = ww > 0.f ? (m[8] * m[12] + m[9] * m[13] + m[10] * m[14]) / ww : 0.f, b = m[11] - a * m[15];
        const float off = std::fabs(m[8] - a * m[12]) + std::fabs(m[9] - a * m[13]) + std::fabs(m[10] - a * m[14]);
        const float near = a > 0.f && b < 0.f && off < 1e-3f * a ? -b / a * 0.999f : 1e-6f;
        push = {g.clip_from_world, g.centre, g.extent, (g.list.buffer ? 1u : 0u) | (g.args.buffer ? 2u : 0u) | (g.blend ? 4u : 0u), static_cast<u32>((g.args.offset - args_at) / 4), Gpu::Size() / Texels, near};
        cmd.pushConstants(layout, vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment, 0, sizeof push, &push);
        cmd.draw(g.most, 1, 0, 0);
    }
    cmd.endRendering();
}
void TileMarks::Restore(vk::CommandBuffer cmd, vk::PipelineLayout layout, const ImageBinding& slot, vk::ImageView layer, vk::Sampler sampler, u32 turn, bool spoil) const {
    const u32 size = Gpu::Size(), side = size / Texels;
    Bind(cmd, layout, turn);
    const vk::DescriptorImageInfo from{.sampler = sampler, .imageView = layer, .imageLayout = vk::ImageLayout::eGeneral};
    cmd.pushDescriptorSetKHR(vk::PipelineBindPoint::eGraphics, layout, 0, vk::WriteDescriptorSet{.dstBinding = AlphaTexture, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eCombinedImageSampler, .pImageInfo = &from});
    const std::array<u32, 2> push{side, spoil ? 1u : 0u};
    const vk::RenderingAttachmentInfo depth{.imageView = slot.view, .imageLayout = slot.layout, .loadOp = vk::AttachmentLoadOp::eLoad, .storeOp = vk::AttachmentStoreOp::eStore};
    cmd.beginRendering({.renderArea = {{0, 0}, {size, size}}, .layerCount = 1, .pDepthAttachment = &depth});
    cmd.bindPipeline(vk::PipelineBindPoint::eGraphics, restore_);
    cmd.setViewport(0, vk::Viewport{0.f, 0.f, float(size), float(size), 0.f, 1.f}), cmd.setScissor(0, vk::Rect2D{{0, 0}, {size, size}});
    cmd.pushConstants(layout, vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment, 0, sizeof push, push.data());
    cmd.draw(4, side * side, 0, 0);
    cmd.endRendering();
}
void TileMarks::Compare(vk::CommandBuffer cmd, vk::PipelineLayout layout, vk::ImageView slot, vk::ImageView layer, vk::Sampler sampler) const {
    const u32 size = Gpu::Size();
    const vk::DescriptorImageInfo a{.sampler = sampler, .imageView = layer, .imageLayout = vk::ImageLayout::eGeneral}, b{.sampler = sampler, .imageView = slot, .imageLayout = vk::ImageLayout::eGeneral};
    const vk::DescriptorBufferInfo to{.buffer = found_.Handle(), .offset = 0, .range = 16};
    const std::array<vk::WriteDescriptorSet, 3> writes{{{.dstBinding = AlphaTexture, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eCombinedImageSampler, .pImageInfo = &a},
                                                        {.dstBinding = Marks, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &to},
                                                        {.dstBinding = OtherTexture, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eCombinedImageSampler, .pImageInfo = &b}}};
    cmd.beginRendering({.renderArea = {{0, 0}, {size, size}}, .layerCount = 1});
    cmd.bindPipeline(vk::PipelineBindPoint::eGraphics, compare_);
    cmd.setViewport(0, vk::Viewport{0.f, 0.f, float(size), float(size), 0.f, 1.f}), cmd.setScissor(0, vk::Rect2D{{0, 0}, {size, size}});
    cmd.pushDescriptorSetKHR(vk::PipelineBindPoint::eGraphics, layout, 0, writes);
    cmd.draw(3, 1, 0, 0);
    cmd.endRendering();
}
} // namespace shadow::live
