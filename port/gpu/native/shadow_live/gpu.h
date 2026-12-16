// SPDX-License-Identifier: GPL-2.0-or-later
// gpu: the shadow scene's own Vulkan objects (pipelines, one depth image, a host buffer for the images read back) and the recording of a comparison.
// No engine object, no frame stream: compare.cpp drives it in the game, tests/shadow_scene/vulkan on a software device.
#pragma once
#include <atomic>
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
/// GPU times of passes: up to `Marks` timestamps each, a ring of passes on their way, answered through host memory (the pass's number is written behind its
/// answers, so an old answer is never taken for a new one). A pass that finds no free place is not timed.
class PassTimer {
public:
    static constexpr u32 Marks = 5, Places = 16;
    const char* Make(vk::Device device, VmaAllocator allocator, float ns_per_tick); ///< once; null: made
    struct Ticket {
        u32 place{~0u};
        u64 number{};
        explicit operator bool() const { return place != ~0u; }
    };
    Ticket Take(u32 kind); ///< any thread
    void Give(const Ticket& t); ///< it was never recorded
    void Say(const Ticket& t, u32 kind) { if (t) places_[t.place].kind = kind; } ///< before Finish: what it turned out to be
    void Start(vk::CommandBuffer cmd, const Ticket& t) const; ///< outside a render pass; writes mark 0
    void Mark(vk::CommandBuffer cmd, const Ticket& t, u32 i) const;
    void Finish(vk::CommandBuffer cmd, const Ticket& t, u32 marks); ///< outside a render pass, after marks 1 .. marks - 1
    /// got(kind, ns between the marks)
    void Poll(const std::function<void(u32 kind, std::span<const u64> ns)>& got);

private:
    struct Place {
        std::atomic<u64> number{0}; ///< 0: free
        u32 kind{};
        std::atomic<u32> marks{0};
    };
    [[nodiscard]] const u64* Host(u32 place) const { return mapped_ + std::size_t{place} * (Marks + 1); }
    std::array<Place, Places> places_;
    std::atomic<u64> next_{0};
    vk::QueryPool pool_{};
    VkBuffer host_{};
    const u64* mapped_{};
    float ns_per_tick_{1};
    const char* why_{"not made"};
    bool tried_{};
};
} // namespace shadow::live
