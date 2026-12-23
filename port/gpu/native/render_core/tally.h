// SPDX-License-Identifier: GPL-2.0-or-later
// A counter for reports only, counted by many threads at once: each thread adds in a slot of its own, so the cores do not take one cache line from each other at every count.
// load() adds the slots up: exact, but not one moment in time. For nothing that decides anything.
#pragma once
#include <array>
#include <atomic>
#include <cstdint>
namespace render {
class Tally {
public:
    static constexpr std::uint32_t Slots = 64; ///< (more threads than slots: two share one, still exact)
    constexpr Tally() = default;
    constexpr Tally(int) {}
    Tally(const Tally&) = delete;
    Tally& operator=(const Tally&) = delete;
    void fetch_add(std::uint64_t n, std::memory_order = std::memory_order_relaxed) {
        slots_[Mine()].n.fetch_add(n, std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t load(std::memory_order = std::memory_order_relaxed) const {
        std::uint64_t sum = 0;
        for (const Slot& s : slots_) sum += s.n.load(std::memory_order_relaxed);
        return sum;
    }

private:
    struct alignas(64) Slot {
        std::atomic<std::uint64_t> n{0};
    };
    static std::uint32_t Mine() {
        static std::atomic<std::uint32_t> next{0};
        thread_local const std::uint32_t mine = next.fetch_add(1, std::memory_order_relaxed) % Slots;
        return mine;
    }
    std::array<Slot, Slots> slots_{};
};
} // namespace render
