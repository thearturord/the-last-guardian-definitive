// SPDX-License-Identifier: GPL-2.0-or-later
#include "shadow_live/gpu.h"
#include <algorithm>
#include <cstring>
#include <utility>
#include "video_core/host_shaders/shadow_cells_vert.h"
#include "video_core/host_shaders/shadow_cutout_frag.h"
#include "video_core/host_shaders/shadow_cutout_vert.h"
#include "video_core/host_shaders/shadow_group_blend_vert.h"
#include "video_core/host_shaders/shadow_group_cutout_vert.h"
#include "video_core/host_shaders/shadow_group_vert.h"
#include "video_core/host_shaders/shadow_packed_vert.h"
#include "video_core/host_shaders/shadow_rigid_vert.h"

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
        bindings[i] = {.binding = i, .descriptorType = i == AlphaTexture ? vk::DescriptorType::eCombinedImageSampler : vk::DescriptorType::eStorageBuffer, .descriptorCount = 1,
                       .stageFlags = i == AlphaTexture ? vk::ShaderStageFlagBits::eFragment : vk::ShaderStageFlagBits::eVertex};
    }
    const auto [sr, set] = device.createDescriptorSetLayout({.flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR, .bindingCount = BindingCount, .pBindings = bindings.data()});
    if (sr != vk::Result::eSuccess) return "descriptor set layout";
    set_layout_ = set;
    const vk::PushConstantRange range{.stageFlags = vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment, .offset = 0, .size = sizeof(PushConstants)};
    const auto [lr, layout] = device.createPipelineLayout({.setLayoutCount = 1, .pSetLayouts = &set_layout_, .pushConstantRangeCount = 1, .pPushConstantRanges = &range});
    if (lr != vk::Result::eSuccess) return "pipeline layout";
    layout_ = layout;
    if (d_.images == 0) return nullptr;
    const VkImageCreateInfo ci{.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = static_cast<VkFormat>(d_.format), .extent = {Size, Size, 1}, .mipLevels = 1,
                               .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                               .usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
                               .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    VmaAllocationCreateInfo on_device{};
    on_device.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    VmaAllocation image_memory{}, host_memory{};
    if (vmaCreateImage(d_.allocator, &ci, &on_device, &image_, &image_memory, nullptr) != VK_SUCCESS) return "our depth image";
    const auto [vr, view] = device.createImageView({.image = vk::Image{image_}, .viewType = vk::ImageViewType::e2D, .format = d_.format,
                                                    .subresourceRange = {vk::ImageAspectFlagBits::eDepth, 0, 1, 0, 1}});
    if (vr != vk::Result::eSuccess) return "our depth view";
    view_ = view;
    const VkBufferCreateInfo bci{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = ImageBytes * d_.images, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    VmaAllocationCreateInfo readback{};
    readback.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
    readback.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
    readback.requiredFlags = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    VmaAllocationInfo info{};
    if (vmaCreateBuffer(d_.allocator, &bci, &readback, &host_, &host_memory, &info) != VK_SUCCESS || info.pMappedData == nullptr) return "readback buffer";
    mapped_ = static_cast<const float*>(info.pMappedData);
    return nullptr;
}
vk::Pipeline Gpu::Find(const PipelineKey& key) const {
    const auto it = std::find_if(pipelines_.begin(), pipelines_.end(), [&](const auto& p) { return p.first == key; });
    return it != pipelines_.end() ? it->second : vk::Pipeline{};
}
void Gpu::MakePipeline(const PipelineKey& key) {
    if (VertexCode(key.variant).empty() || std::any_of(pipelines_.begin(), pipelines_.end(), [&](const auto& p) { return p.first == key; })) return;
    const vk::Device device = d_.device;
    const vk::ShaderModule vert = Module(device, VertexCode(key.variant)), frag = IsCutout(key.variant) ? Module(device, SHADOW_CUTOUT_FRAG) : vk::ShaderModule{};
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
    if (vert && (frag || !IsCutout(key.variant)) && key.compare == CompareOp::LessEqual) {
        const auto [r, p] = device.createGraphicsPipeline({}, {.pNext = &rendering, .stageCount = frag ? 2u : 1u, .pStages = stages.data(), .pVertexInputState = &no_input,
                                                               .pInputAssemblyState = &triangles, .pViewportState = &viewport, .pRasterizationState = &raster, .pMultisampleState = &one_sample,
                                                               .pDepthStencilState = &depth, .pColorBlendState = &no_color, .pDynamicState = &dynamic_info, .layout = layout_});
        if (r == vk::Result::eSuccess) made = p;
    }
    if (vert) device.destroyShaderModule(vert);
    if (frag) device.destroyShaderModule(frag);
    pipelines_.emplace_back(key, made);
}


void Gpu::Record(vk::CommandBuffer cmd, const SlotImage& slot, std::span<const std::span<const Command>> units, const Bindings& b) const {
    const auto barrier = [&](vk::PipelineStageFlags2 to, vk::AccessFlags2 access) {
        const vk::MemoryBarrier2 all{.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands, .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite, .dstStageMask = to, .dstAccessMask = access};
        cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &all});
    };
    const auto full = [&] { barrier(vk::PipelineStageFlagBits2::eAllCommands, vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite); };
    const auto copy = [&](vk::Image from, u32 mip, u32 layer, u64 at) {
        const vk::BufferImageCopy region{.bufferOffset = at, .imageSubresource = {vk::ImageAspectFlagBits::eDepth, mip, layer, 1}, .imageExtent = {Size, Size, 1}};
        cmd.copyImageToBuffer(from, vk::ImageLayout::eGeneral, vk::Buffer{host_}, region);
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
        copy(vk::Image{image_}, 0, 0, ImageBytes * (i + 1));
        full();
    }
    barrier(vk::PipelineStageFlagBits2::eHost, vk::AccessFlagBits2::eHostRead);
}

const char* LayerImage::Make(vk::Device device, VmaAllocator allocator, vk::Format format) {
    (void)device;
    if (tried_) return format == format_ ? why_ : "another format";
    tried_ = true, format_ = format;
    const VkImageCreateInfo ci{.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = static_cast<VkFormat>(format), .extent = {Gpu::Size, Gpu::Size, 1}, .mipLevels = 1,
                               .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                               .usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
                               .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    VmaAllocationCreateInfo on_device{};
    on_device.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    VmaAllocation memory{};
    why_ = vmaCreateImage(allocator, &ci, &on_device, &image_, &memory, nullptr) == VK_SUCCESS ? nullptr : "the layer's image";
    return why_;
}
namespace {
vk::ImageCopy WholeSlot(const SlotImage& slot, bool from_slot) {
    const vk::ImageSubresourceLayers theirs{vk::ImageAspectFlagBits::eDepth, slot.mip, slot.layer, 1}, ours{vk::ImageAspectFlagBits::eDepth, 0, 0, 1};
    return {.srcSubresource = from_slot ? theirs : ours, .dstSubresource = from_slot ? ours : theirs, .extent = {Gpu::Size, Gpu::Size, 1}};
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

const char* PassTimer::Make(vk::Device device, VmaAllocator allocator, float ns_per_tick) {
    if (std::exchange(tried_, true)) return why_;
    ns_per_tick_ = ns_per_tick;
    const auto [r, pool] = device.createQueryPool({.queryType = vk::QueryType::eTimestamp, .queryCount = Places * Marks});
    if (r != vk::Result::eSuccess) return why_ = "timestamp queries";
    constexpr u64 bytes = u64{Places} * (Marks + 1) * 8;
    const VkBufferCreateInfo ci{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = bytes, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    VmaAllocationCreateInfo a{};
    a.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST, a.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT, a.requiredFlags = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    VmaAllocation kept{};
    VmaAllocationInfo info{};
    if (vmaCreateBuffer(allocator, &ci, &a, &host_, &kept, &info) != VK_SUCCESS || info.pMappedData == nullptr) return why_ = "the timestamps' buffer";
    std::memset(info.pMappedData, 0, bytes), mapped_ = static_cast<const u64*>(info.pMappedData), pool_ = pool;
    return why_ = nullptr;
}
PassTimer::Ticket PassTimer::Take(u32 kind) {
    if (mapped_ == nullptr) return {};
    const u64 number = next_.fetch_add(1, std::memory_order_relaxed) + 1;
    for (u32 i = 0; i < Places; ++i) {
        u64 free = 0;
        if (!places_[i].number.compare_exchange_strong(free, number, std::memory_order_acq_rel)) continue;
        places_[i].kind = kind, places_[i].marks.store(0, std::memory_order_release);
        return {i, number};
    }
    return {};
}
void PassTimer::Give(const Ticket& t) {
    if (t) places_[t.place].number.store(0, std::memory_order_release);
}
void PassTimer::Start(vk::CommandBuffer cmd, const Ticket& t) const {
    if (!t) return;
    cmd.resetQueryPool(pool_, t.place * Marks, Marks);
    Mark(cmd, t, 0);
}
void PassTimer::Mark(vk::CommandBuffer cmd, const Ticket& t, u32 i) const {
    if (t) cmd.writeTimestamp2(vk::PipelineStageFlagBits2::eAllCommands, pool_, t.place * Marks + i); // (once everything before it is done: what the pass adds to the queue)
}
void PassTimer::Finish(vk::CommandBuffer cmd, const Ticket& t, u32 marks) {
    if (!t) return;
    const u64 at = u64{t.place} * (Marks + 1) * 8;
    cmd.copyQueryPoolResults(pool_, t.place * Marks, marks, vk::Buffer{host_}, at, 8, vk::QueryResultFlagBits::e64 | vk::QueryResultFlagBits::eWait);
    const auto then = [&](vk::PipelineStageFlags2 stage, vk::AccessFlags2 access) {
        const vk::MemoryBarrier2 b{.srcStageMask = vk::PipelineStageFlagBits2::eTransfer, .srcAccessMask = vk::AccessFlagBits2::eTransferWrite, .dstStageMask = stage, .dstAccessMask = access};
        cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &b});
    };
    then(vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferWrite);
    cmd.updateBuffer(vk::Buffer{host_}, at + Marks * 8, 8, &t.number);
    then(vk::PipelineStageFlagBits2::eHost, vk::AccessFlagBits2::eHostRead);
    places_[t.place].marks.store(marks, std::memory_order_release);
}
void PassTimer::Poll(const std::function<void(u32, std::span<const u64>)>& got) {
    if (mapped_ == nullptr) return;
    for (u32 i = 0; i < Places; ++i) {
        Place& p = places_[i];
        const u64 number = p.number.load(std::memory_order_acquire);
        const u32 marks = p.marks.load(std::memory_order_acquire);
        if (number == 0 || marks < 2 || std::atomic_ref<const u64>(Host(i)[Marks]).load(std::memory_order_acquire) != number) continue;
        std::array<u64, Marks> ns{};
        for (u32 m = 1; m < marks; ++m) ns[m - 1] = static_cast<u64>(static_cast<double>(Host(i)[m] - Host(i)[m - 1]) * static_cast<double>(ns_per_tick_));
        got(p.kind, {ns.data(), marks - 1});
        p.number.store(0, std::memory_order_release);
    }
}
} // namespace shadow::live
