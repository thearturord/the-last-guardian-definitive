// SPDX-License-Identifier: GPL-2.0-or-later
// gpu: the shadow scene's own Vulkan objects (pipelines, one depth image, a host buffer for the images read back) and the recording of a comparison.
// No engine object, no frame stream: compare.cpp drives it in the game, tests/shadow_scene/vulkan on a software device.
#pragma once
#include "../frame_passes/igpu.h"
#include <atomic>
#include <span>
#include <utility>
#include <vector>
#include "render_gpu/host_buffer.h"
#include "render_gpu/timer.h"
#include "shadow_live/encode.h"

namespace shadow::live {
struct DeviceFacts {
    vk::Device device{};
    VmaAllocator allocator{};
    bool depth_clip_enable{}; ///< VK_EXT_depth_clip_enable: then depth is clamped as well as clipped, as the game's spot pipelines do
    u32 images{3};            ///< read back per comparison: the reference, then ours. 0: none, and no image of ours (the replacement draws into the slot)
    vk::Format format{vk::Format::eD32Sfloat}; ///< of the depth attachment
};
class Gpu {
public:
    static u32 Size() { return igpu::ShadowSize(); }
    static u64 ImageBytes() { return u64{Size()} * Size() * 4; }
    /// Once; null: made (later calls answer the same)
    const char* Make(const DeviceFacts& d);
    void MakePipeline(const PipelineKey& key);
    [[nodiscard]] vk::Pipeline Find(const PipelineKey& key) const; ///< null: not made
    [[nodiscard]] vk::PipelineLayout Layout() const { return layout_; }
    [[nodiscard]] u32 Images() const { return d_.images; }
    [[nodiscard]] ImageBinding Target() const { return {vk::Image{image_}, view_, vk::ImageLayout::eGeneral}; }
    /// Outside a render pass: the slot to the host buffer, then each unit drawn into our image and copied behind it
    void Record(vk::CommandBuffer cmd, const SlotImage& slot, std::span<const std::span<const Command>> units, const Bindings& b) const;
    /// Diagnosis: bytes of a buffer behind image `i`'s place in the host buffer (recorded before Record, whose last barrier covers it)
    void CopyOut(vk::CommandBuffer cmd, const BufferBinding& from, u32 i, u64 at) const {
        cmd.copyBuffer(from.buffer, host_.Handle(), vk::BufferCopy{.srcOffset = from.offset, .dstOffset = ImageBytes() * i + at, .size = from.bytes});
    }
    /// Once the device finished the recording
    [[nodiscard]] std::span<const float> Read(u32 i) const { return {host_.As<float>() + std::size_t{i} * Size() * Size(), std::size_t{Size()} * Size()}; }

private:
    const char* Objects();
    DeviceFacts d_{};
    vk::DescriptorSetLayout set_layout_{};
    vk::PipelineLayout layout_{};
    std::vector<std::pair<PipelineKey, vk::Pipeline>> pipelines_;
    VkImage image_{};
    vk::ImageView view_{};
    gpu::HostBuffer host_;
    const char* why_{};
    bool tried_{};
};
/// The still layer's image (shadow_scene/still.h): one of the slot's format and size, copied whole, so bit for bit. Barriers are the caller's; kept in the general layout.
class LayerImage {
public:
    const char* Make(vk::Device device, VmaAllocator allocator, vk::Format format); ///< once; null: made
    [[nodiscard]] vk::Image Image() const { return vk::Image{image_}; }
    void Take(vk::CommandBuffer cmd, const SlotImage& slot) const; ///< the slot into the layer
    void Give(vk::CommandBuffer cmd, const SlotImage& slot) const; ///< the layer into the slot

private:
    VkImage image_{};
    vk::Format format_{};
    const char* why_{};
    bool tried_{};
};
} // namespace shadow::live
