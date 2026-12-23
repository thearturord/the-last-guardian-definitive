// SPDX-License-Identifier: GPL-2.0-or-later
// gpu: the shadow scene's own Vulkan objects (pipelines, one depth image, a host buffer for the images read back) and the recording of a comparison.
// No engine object, no frame stream: compare.cpp drives it in the game, tests/shadow_scene/vulkan on a software device.
#pragma once
#include "../frame_passes/igpu.h"
#include <array>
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
    void MakePipeline(const PipelineKey& key, bool marks = false); ///< `marks`: the one that also says which tiles it reached (TileMarks)
    [[nodiscard]] vk::Pipeline Find(const PipelineKey& key, bool marks = false) const; ///< null: not made
    [[nodiscard]] vk::DescriptorSetLayout SetLayout() const { return set_layout_; }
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
    std::array<std::vector<std::pair<PipelineKey, vk::Pipeline>>, 2> pipelines_; ///< without and with the tile marks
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
    [[nodiscard]] vk::ImageView View() const { return view_; }
    void Take(vk::CommandBuffer cmd, const SlotImage& slot) const; ///< the slot into the layer
    void Give(vk::CommandBuffer cmd, const SlotImage& slot) const; ///< the layer into the slot

private:
    VkImage image_{};
    vk::ImageView view_{};
    vk::Format format_{};
    const char* why_{};
    bool tried_{};
};
/// Which tiles of the slot differ from the still layer. The copy of the whole layer costs the same whatever moved (2048 x 2048: 1.1 ms a light, the memory's speed), and only what the frame
/// before drew over it has to go. The pixel stage of those draws writes it down, tile by tile; the next frame brings the layer back into these tiles only, bit for bit (depth out of the
/// layer's own texel, no depth test). Two buffers take turns: one is read while the other is written. Barriers are the caller's.
/// The copies of one instance group, for the marks: they are not drawn with a pixel stage that writes (a cutout's would lose the early depth test), their boxes are projected instead
struct GroupReach {
    std::array<float, 16> clip_from_world{};
    std::array<float, 4> centre{}, extent{}; ///< of the mesh's box, before the copy's own matrices; [3]: least and greatest blend weight
    u32 most{};                      ///< copies at most
    bool blend{};
    BufferBinding records, list, args; ///< list, args: no buffer: none
};
class TileMarks {
public:
    static constexpr u32 Texels = 32, Row = 64; ///< of a tile; places in a row of the buffer (2048 texels; a smaller map uses the first ones)
    static constexpr u64 Bytes = u64{Row} * Row * 4;
    const char* Make(vk::Device device, VmaAllocator allocator, vk::DescriptorSetLayout set, vk::PipelineLayout layout, vk::Format format); ///< once; null: made
    [[nodiscard]] bool Made() const { return made_; }
    [[nodiscard]] BufferBinding Of(u32 turn) const { return {vk::Buffer{marks_[turn & 1]}, 0, Bytes}; }
    [[nodiscard]] BufferBinding Found() const { return {found_.Handle(), 0, 16}; }
    void Clear(vk::CommandBuffer cmd, u32 turn) const { cmd.fillBuffer(vk::Buffer{marks_[turn & 1]}, 0, Bytes, 0); }
    void Bind(vk::CommandBuffer cmd, vk::PipelineLayout layout, u32 turn) const; ///< for the draws that mark (the set is pushed: what they push themselves leaves it alone)
    void Reach(vk::CommandBuffer cmd, vk::PipelineLayout layout, u32 turn, std::span<const GroupReach> groups, u64 alignment) const; ///< outside a render pass
    void Restore(vk::CommandBuffer cmd, vk::PipelineLayout layout, const ImageBinding& slot, vk::ImageView layer, vk::Sampler sampler, u32 turn, bool spoil) const;
    void Compare(vk::CommandBuffer cmd, vk::PipelineLayout layout, vk::ImageView slot, vk::ImageView layer, vk::Sampler sampler) const; ///< every texel; adds to Differ
    [[nodiscard]] u32 Differ() const { return made_ ? found_.As<u32>()[0] : 0; }
    [[nodiscard]] u32 Looked() const { return made_ ? found_.As<u32>()[1] : 0; }

private:
    std::array<VkBuffer, 2> marks_{};
    gpu::HostBuffer found_;
    vk::Pipeline restore_{}, compare_{}, reach_{};
    const char* why_{};
    bool tried_{};
    std::atomic<bool> made_{};
};
} // namespace shadow::live
