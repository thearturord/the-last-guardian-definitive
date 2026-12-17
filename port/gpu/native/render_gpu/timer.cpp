// SPDX-License-Identifier: GPL-2.0-or-later
#include "render_gpu/timer.h"
#include <utility>

namespace render::gpu {
const char* PassTimer::Make(vk::Device device, VmaAllocator allocator, float ns_per_tick) {
    if (std::exchange(tried_, true)) return why_;
    ns_per_tick_ = ns_per_tick;
    const auto [r, pool] = device.createQueryPool({.queryType = vk::QueryType::eTimestamp, .queryCount = Places * Marks});
    if (r != vk::Result::eSuccess) return why_ = "timestamp queries";
    constexpr u64 bytes = u64{Places} * (Marks + 1) * 8;
    if (!host_.Make(allocator, bytes, HostBuffer::For::Reading)) return why_ = "the timestamps' buffer";
    mapped_ = host_.As<const u64>(), pool_ = pool;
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
    cmd.copyQueryPoolResults(pool_, t.place * Marks, marks, host_.Handle(), at, 8, vk::QueryResultFlagBits::e64 | vk::QueryResultFlagBits::eWait);
    const auto then = [&](vk::PipelineStageFlags2 stage, vk::AccessFlags2 access) {
        const vk::MemoryBarrier2 b{.srcStageMask = vk::PipelineStageFlagBits2::eTransfer, .srcAccessMask = vk::AccessFlagBits2::eTransferWrite, .dstStageMask = stage, .dstAccessMask = access};
        cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &b});
    };
    then(vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferWrite);
    cmd.updateBuffer(host_.Handle(), at + Marks * 8, 8, &t.number);
    then(vk::PipelineStageFlagBits2::eHost, vk::AccessFlagBits2::eHostRead);
    places_[t.place].marks.store(marks, std::memory_order_release);
}
void PassTimer::Poll(const std::function<void(u32, std::span<const u64>)>& got) {
    if (mapped_ == nullptr) return;
    for (u32 i = 0; i < Places; ++i) {
        Place& p = places_[i];
        const u64 number = p.number.load(std::memory_order_acquire);
        u32 marks = p.marks.load(std::memory_order_acquire);
        if (number == 0 || marks < 2 || std::atomic_ref<const u64>(Host(i)[Marks]).load(std::memory_order_acquire) != number) continue;
        if (!p.marks.compare_exchange_strong(marks, 0, std::memory_order_acq_rel)) continue; // (another thread asks at the same time: each answer is given once)
        std::array<u64, Marks> ns{};
        for (u32 m = 1; m < marks; ++m) ns[m - 1] = static_cast<u64>(static_cast<double>(Host(i)[m] - Host(i)[m - 1]) * static_cast<double>(ns_per_tick_));
        got(p.kind, {ns.data(), marks - 1});
        p.number.store(0, std::memory_order_release);
    }
}
} // namespace render::gpu
