// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <atomic>
#include <array>
#include <functional>
#include <span>
#include "render_gpu/host_buffer.h"

namespace render::gpu {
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
    HostBuffer host_;
    const u64* mapped_{};
    float ns_per_tick_{1};
    const char* why_{"not made"};
    bool tried_{};
};
} // namespace render::gpu
