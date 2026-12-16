// SPDX-License-Identifier: GPL-2.0-or-later
// gpu: the shadow scene's own Vulkan objects (pipelines, one depth image, a host buffer for the images read back) and the recording of a comparison.
// No engine object, no frame stream: compare.cpp drives it in the game, tests/shadow_scene/vulkan on a software device.
#pragma once
#include <span>
#include <utility>
#include <vector>
#include "shadow_live/encode.h"
#include <vk_mem_alloc.h>

namespace shadow::live {
struct DeviceFacts {
    vk::Device device{};
    VmaAllocator allocator{};
    bool depth_clip_enable{}; ///< VK_EXT_depth_clip_enable: then depth is clamped as well as clipped, as the game's spot pipelines do
    u32 images{3};            ///< read back per comparison: the reference, then ours. 0: none, and no image of ours (the replacement draws into the slot)
    vk::Format format{vk::Format::eD32Sfloat}; ///< of the depth attachment
};
/// The game's slot: one mip and layer of an image kept in the general layout
struct SlotImage {
    vk::Image image{};
    u32 mip{}, layer{};
};
class Gpu {
public:
    static constexpr u32 Size = 2048;
    static constexpr u64 ImageBytes = u64{Size} * Size * 4;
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
        cmd.copyBuffer(from.buffer, vk::Buffer{host_}, vk::BufferCopy{.srcOffset = from.offset, .dstOffset = ImageBytes * i + at, .size = from.bytes});
    }
    /// Once the device finished the recording
    [[nodiscard]] std::span<const float> Read(u32 i) const { return {mapped_ + std::size_t{i} * Size * Size, std::size_t{Size} * Size}; }

private:
    const char* Objects();
    DeviceFacts d_{};
    vk::DescriptorSetLayout set_layout_{};
    vk::PipelineLayout layout_{};
    std::vector<std::pair<PipelineKey, vk::Pipeline>> pipelines_;
    VkImage image_{};
    vk::ImageView view_{};
    VkBuffer host_{};
    const float* mapped_{};
    const char* why_{};
    bool tried_{};
};
} // namespace shadow::live
