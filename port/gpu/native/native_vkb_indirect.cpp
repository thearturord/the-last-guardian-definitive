// SPDX-License-Identifier: GPL-2.0-or-later
// GPU-driven shadows G1 / G2: the indirect plan of a batch and its verify mode (see native_vkb_indirect.h).

#include "native/native_vkb_indirect.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <numeric>
#include <thread>
#include <vk_mem_alloc.h>
#include <nlohmann/json.hpp>

#include "common/logging/log.h"
#include "native/native_debug_server.h"
#include "native/native_vkb_stream.h"
#include "native/shadps4/video_core/renderer_vulkan/vk_fixed_state.h"
#include "native/shadps4/video_core/renderer_vulkan/vk_instance.h"

namespace Core::Vkb::Indirect {
namespace {

const VkbVulkan::Instance* instance = nullptr;

std::atomic<u64> c_batches{0}, c_draws{0}, c_groups{0}, c_alone{0}, c_refused_order{0};
std::atomic<u64> c_verify_batches{0}, c_verify_texels{0}, c_verify_written{0}, c_verify_diff{0}, c_verify_draws{0}, c_verify_groups{0}, c_verify_skipped{0};
std::atomic<u32> c_verify_max_ulps{0};

// ------------------------------------------------------------------------------------------------ verify: twins, readback, checker
struct Twin {
    vk::Format format{};
    vk::Extent2D extent{};
    u32 layers{};
    VkImage image{};
    VmaAllocation allocation{};
    vk::ImageView view{};
    bool general{};
};
struct Readback {
    VkBuffer buffer{};
    VmaAllocation allocation{};
    void* mapped{};
    u64 size{};
};
std::array<Twin, 2> twins{};
std::array<Readback, 2> readbacks{};
std::atomic<bool> busy{false}; // a check is in flight (the twins and the readbacks are its own until the checker frees them)
std::mutex check_mutex;
std::condition_variable check_cv;
struct Pending {
    bool ready{};
    u64 value{};
    u64 texels{};
    float clear{};
    u32 bytes{4}; ///< per texel of the depth aspect copy
    u32 draws{}, groups{};
} pending;
float t_clear = 1.0f;          // the clear value of the twins of the batch being verified (recording thread)
vk::Extent2D t_extent{};
u32 t_layers{};
u32 t_bytes = 4;

vk::ImageAspectFlags AspectsOf(vk::Format f) {
    return f == vk::Format::eD32SfloatS8Uint || f == vk::Format::eD24UnormS8Uint || f == vk::Format::eD16UnormS8Uint
               ? vk::ImageAspectFlagBits::eDepth | vk::ImageAspectFlagBits::eStencil
               : vk::ImageAspectFlags{vk::ImageAspectFlagBits::eDepth};
}

bool EnsureTwin(Twin& t, vk::Format format, vk::Extent2D extent, u32 layers) {
    if (t.image != VK_NULL_HANDLE && t.format == format && t.extent == extent && t.layers == layers) {
        return true;
    }
    const vk::Device device = instance->GetDevice();
    if (t.image != VK_NULL_HANDLE) { // (the checker is free here: nothing uses the old one any more)
        device.destroyImageView(t.view);
        vmaDestroyImage(instance->GetAllocator(), t.image, t.allocation);
        t = {};
    }
    const VkImageCreateInfo ci{.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                               .imageType = VK_IMAGE_TYPE_2D,
                               .format = static_cast<VkFormat>(format),
                               .extent = {extent.width, extent.height, 1},
                               .mipLevels = 1,
                               .arrayLayers = layers,
                               .samples = VK_SAMPLE_COUNT_1_BIT,
                               .tiling = VK_IMAGE_TILING_OPTIMAL,
                               .usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                               .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
                               .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    const VmaAllocationCreateInfo alloc{.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    if (vmaCreateImage(instance->GetAllocator(), &ci, &alloc, &t.image, &t.allocation, nullptr) != VK_SUCCESS) {
        t = {};
        return false;
    }
    const vk::ImageViewCreateInfo vi{.image = vk::Image{t.image},
                                     .viewType = layers > 1 ? vk::ImageViewType::e2DArray : vk::ImageViewType::e2D,
                                     .format = format,
                                     .subresourceRange = {AspectsOf(format), 0, 1, 0, layers}};
    t.view = device.createImageView(vi).value;
    t.format = format, t.extent = extent, t.layers = layers, t.general = false;
    return true;
}
bool EnsureReadback(Readback& r, u64 size) {
    if (r.buffer != VK_NULL_HANDLE && r.size >= size) {
        return true;
    }
    if (r.buffer != VK_NULL_HANDLE) {
        vmaDestroyBuffer(instance->GetAllocator(), r.buffer, r.allocation);
        r = {};
    }
    const VkBufferCreateInfo ci{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT, .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    VmaAllocationCreateInfo alloc{};
    alloc.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
    alloc.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
    VmaAllocationInfo info{};
    if (vmaCreateBuffer(instance->GetAllocator(), &ci, &alloc, &r.buffer, &r.allocation, &info) != VK_SUCCESS) {
        r = {};
        return false;
    }
    r.mapped = info.pMappedData;
    r.size = size;
    return true;
}
void FullBarrier(vk::CommandBuffer cmd) {
    const vk::MemoryBarrier2 b{.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                               .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
                               .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                               .dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite};
    cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &b});
}

void CheckerThread() {
    for (;;) {
        Pending p;
        {
            std::unique_lock lock{check_mutex};
            check_cv.wait(lock, [] { return pending.ready; });
            p = pending;
            pending.ready = false;
        }
        Core::Vkb::Stream::Wait(p.value);
        vmaInvalidateAllocation(instance->GetAllocator(), readbacks[0].allocation, 0, VK_WHOLE_SIZE);
        vmaInvalidateAllocation(instance->GetAllocator(), readbacks[1].allocation, 0, VK_WHOLE_SIZE);
        u64 diff = 0, written = 0;
        u32 max_ulps = 0;
        const auto compare = [&](const auto* a, const auto* b, u32 clear_bits) {
            for (u64 i = 0; i < p.texels; ++i) {
                written += a[i] != clear_bits ? 1 : 0;
                if (a[i] != b[i]) {
                    ++diff;
                    const u32 d = a[i] > b[i] ? a[i] - b[i] : b[i] - a[i]; // (positive floats / unorm: the bit distance is the ulp distance)
                    max_ulps = std::max(max_ulps, d);
                }
            }
        };
        if (p.bytes == 2) {
            compare(static_cast<const u16*>(readbacks[0].mapped), static_cast<const u16*>(readbacks[1].mapped), static_cast<u32>(p.clear * 65535.0f + 0.5f));
        } else {
            u32 clear_bits;
            std::memcpy(&clear_bits, &p.clear, 4);
            compare(static_cast<const u32*>(readbacks[0].mapped), static_cast<const u32*>(readbacks[1].mapped), clear_bits);
        }
        c_verify_batches.fetch_add(1, std::memory_order_relaxed);
        c_verify_texels.fetch_add(p.texels, std::memory_order_relaxed);
        c_verify_written.fetch_add(written, std::memory_order_relaxed);
        c_verify_diff.fetch_add(diff, std::memory_order_relaxed);
        c_verify_draws.fetch_add(p.draws, std::memory_order_relaxed);
        c_verify_groups.fetch_add(p.groups, std::memory_order_relaxed);
        u32 cur = c_verify_max_ulps.load();
        while (max_ulps > cur && !c_verify_max_ulps.compare_exchange_weak(cur, max_ulps)) {
        }
        if (diff != 0) {
            static std::atomic<u32> shown{0};
            if (shown.fetch_add(1) < 16) {
                LOG_WARNING(Render_Vulkan, "gpu shadows verify: {} of {} texels differ ({} written, {} draws in {} groups, max {} ulps)", diff, p.texels, written, p.draws, p.groups,
                            max_ulps);
            }
        }
        busy.store(false, std::memory_order_release);
    }
}

nlohmann::json Endpoint(const Core::DebugServer::Params& params) {
    if (params.contains("reset")) {
        for (auto* c : {&c_batches, &c_draws, &c_groups, &c_alone, &c_refused_order, &c_verify_batches, &c_verify_texels, &c_verify_written, &c_verify_diff, &c_verify_draws,
                        &c_verify_groups, &c_verify_skipped}) {
            c->store(0);
        }
        c_verify_max_ulps.store(0);
        return {{"reset", true}};
    }
    return Report();
}

} // namespace

u32 Mode() {
    static const u32 mode = [] { const char* e = std::getenv("TLG_VKB_GPU_SHADOWS"); return e != nullptr ? static_cast<u32>(std::strtoul(e, nullptr, 10)) : 0u; }();
    return mode;
}
u32 ShadowBatchMax() {
    static const u32 max = [] { const char* e = std::getenv("TLG_VKB_GPU_SHADOWS_BATCH"); return e != nullptr ? static_cast<u32>(std::strtoul(e, nullptr, 10)) : 1024u; }();
    return max;
}
bool OrderSafe(const VkbVulkan::FixedState& f) {
    if (f.stencil_test || f.depth_bounds_test) {
        return false;
    }
    if (!f.depth_test || !f.depth_write) {
        return !f.depth_write; // no depth write: nothing to order (a depth-only pass); a write without a test: the last one wins
    }
    switch (f.depth_compare) {
    case vk::CompareOp::eLess:
    case vk::CompareOp::eLessOrEqual:
    case vk::CompareOp::eGreater:
    case vk::CompareOp::eGreaterOrEqual:
    case vk::CompareOp::eNever:
        return true;
    default:
        return false;
    }
}

void BuildPlan(std::span<const Entry> entries, vk::Buffer args, u64 args_offset, void* args_data, Plan& out) {
    out.groups.clear();
    out.alone.clear();
    out.args = args;
    std::vector<u32> order;
    order.reserve(entries.size());
    for (u32 i = 0; i < entries.size(); ++i) {
        (entries[i].join ? order : out.alone).push_back(i);
    }
    std::stable_sort(order.begin(), order.end(), [&](u32 x, u32 y) { return entries[x].key < entries[y].key; });
    u32* cmd = static_cast<u32*>(args_data);
    u64 at = args_offset;
    for (u32 n = 0; n < order.size(); ++n) {
        const Entry& e = entries[order[n]];
        if (n == 0 || e.key != entries[order[n - 1]].key) {
            out.groups.push_back({.rep = order[n], .count = 0, .args_offset = at});
        }
        ++out.groups.back().count;
        cmd[0] = e.index_count, cmd[1] = e.instance_count, cmd[2] = e.first_index, cmd[3] = static_cast<u32>(e.vertex_offset), cmd[4] = e.row_base;
        cmd += 5;
        at += 20;
    }
    out.valid = true;
}

void Init(const VkbVulkan::Instance& inst) {
    if (instance != nullptr) {
        return;
    }
    instance = &inst;
    Core::DebugServer::Register("/gpu_shadows", "GPU-driven shadows (TLG_VKB_GPU_SHADOWS): batches, draws, indirect groups, verify texels / differences; ?reset=1", Endpoint);
    if (Mode() == 2) {
        std::thread{CheckerThread}.detach();
    }
}

bool VerifyThis() {
    if (Mode() != 2) {
        return false;
    }
    bool expected = false;
    if (!busy.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        c_verify_skipped.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    return true;
}
bool BeginTwin(vk::CommandBuffer cmd, u32 which, vk::Format format, bool has_stencil, vk::Extent2D extent, u32 layers, float clear_depth) {
    Twin& t = twins[which];
    if (!EnsureTwin(t, format, extent, layers)) {
        return false;
    }
    FullBarrier(cmd);
    if (!t.general) {
        const vk::ImageMemoryBarrier2 b{.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                                        .srcAccessMask = vk::AccessFlagBits2::eNone,
                                        .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                                        .dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
                                        .oldLayout = vk::ImageLayout::eUndefined,
                                        .newLayout = vk::ImageLayout::eGeneral,
                                        .image = vk::Image{t.image},
                                        .subresourceRange = {AspectsOf(format), 0, 1, 0, layers}};
        cmd.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &b});
        t.general = true;
    }
    t_clear = clear_depth, t_extent = extent, t_layers = layers;
    t_bytes = format == vk::Format::eD16Unorm || format == vk::Format::eD16UnormS8Uint ? 2u : 4u;
    const vk::RenderingAttachmentInfo depth{.imageView = t.view,
                                            .imageLayout = vk::ImageLayout::eGeneral,
                                            .loadOp = vk::AttachmentLoadOp::eClear,
                                            .storeOp = vk::AttachmentStoreOp::eStore,
                                            .clearValue = vk::ClearValue{.depthStencil = vk::ClearDepthStencilValue{clear_depth, 0}}};
    const vk::RenderingInfo info{.renderArea = {{0, 0}, extent}, .layerCount = layers, .pDepthAttachment = &depth, .pStencilAttachment = has_stencil ? &depth : nullptr};
    cmd.beginRendering(info);
    return true;
}
void EndTwin(vk::CommandBuffer cmd) {
    cmd.endRendering();
}
void FinishVerify(vk::CommandBuffer cmd, u64 value, u32 draws, u32 groups) {
    const u64 texels = static_cast<u64>(t_extent.width) * t_extent.height * t_layers;
    if (!EnsureReadback(readbacks[0], texels * t_bytes) || !EnsureReadback(readbacks[1], texels * t_bytes)) {
        busy.store(false, std::memory_order_release);
        return;
    }
    FullBarrier(cmd);
    for (u32 i = 0; i < 2; ++i) {
        const vk::BufferImageCopy region{.bufferOffset = 0,
                                         .imageSubresource = {vk::ImageAspectFlagBits::eDepth, 0, 0, t_layers},
                                         .imageExtent = {t_extent.width, t_extent.height, 1}};
        cmd.copyImageToBuffer(vk::Image{twins[i].image}, vk::ImageLayout::eGeneral, vk::Buffer{readbacks[i].buffer}, region);
    }
    const vk::MemoryBarrier2 host{.srcStageMask = vk::PipelineStageFlagBits2::eAllTransfer,
                                  .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
                                  .dstStageMask = vk::PipelineStageFlagBits2::eHost,
                                  .dstAccessMask = vk::AccessFlagBits2::eHostRead};
    cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &host});
    std::scoped_lock lock{check_mutex};
    pending = {.ready = true, .value = value, .texels = texels, .clear = t_clear, .bytes = t_bytes, .draws = draws, .groups = groups};
    check_cv.notify_one();
}

void AbortVerify() {
    busy.store(false, std::memory_order_release);
}

void NoteBatch(u32 draws, u32 groups, u32 alone, bool refused_order) {
    if (refused_order) {
        c_refused_order.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    c_batches.fetch_add(1, std::memory_order_relaxed);
    c_draws.fetch_add(draws, std::memory_order_relaxed);
    c_groups.fetch_add(groups, std::memory_order_relaxed);
    c_alone.fetch_add(alone, std::memory_order_relaxed);
}

nlohmann::json Report() {
    return {{"mode", Mode()},
            {"batch_max", ShadowBatchMax()},
            {"batches", c_batches.load()},
            {"draws", c_draws.load()},
            {"indirect_groups", c_groups.load()},
            {"drawn_alone", c_alone.load()},
            {"batches_refused_order", c_refused_order.load()},
            {"verify",
             {{"batches_checked", c_verify_batches.load()},
              {"draws_checked", c_verify_draws.load()},
              {"groups_checked", c_verify_groups.load()},
              {"texels_compared", c_verify_texels.load()},
              {"texels_written", c_verify_written.load()},
              {"texels_differ", c_verify_diff.load()},
              {"max_ulps", c_verify_max_ulps.load()},
              {"skipped_busy", c_verify_skipped.load()}}}};
}

} // namespace Core::Vkb::Indirect
