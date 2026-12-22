// SPDX-License-Identifier: GPL-2.0-or-later
// cheap: the same work for less CPU. /test_delay?cheap=bits (live; TLG_CHEAP at start; 0 = off).
// Bit 0: a task that waits for another thread's state word naps between two looks (the game burns a core there). Bit 1: bytes in memory shared with the GPU are read a cache
// line at a time (uncached for the CPU: four bytes cost a trip to memory each). Neither changes a result.
#pragma once
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <immintrin.h>
#ifdef __linux__
#include <sys/prctl.h>
#endif
namespace render::cheap {
inline std::atomic<std::uint32_t> bits{[] { const char* e = std::getenv("TLG_CHEAP"); return e != nullptr ? static_cast<std::uint32_t>(std::strtoul(e, nullptr, 10)) : 0u; }()};
inline std::atomic<std::uint64_t> waits{0}, naps{0}, wait_ns{0};
[[nodiscard]] inline bool On(std::uint32_t bit) { return (bits.load(std::memory_order_relaxed) & bit) != 0; }

/// Until `ready()`: some 10 us of looks, then a nap of 20 us between two
template <typename F>
void Wait(F&& ready) {
    if (ready()) return;
    if (!On(1)) {
        while (!ready()) _mm_pause();
        return;
    }
#ifdef __linux__
    thread_local const bool sharp = prctl(PR_SET_TIMERSLACK, 1000ul, 0ul, 0ul, 0ul) == 0; // (a nap ends when it should, not 50 us later)
    (void)sharp;
#endif
    const auto from = std::chrono::steady_clock::now();
    waits.fetch_add(1, std::memory_order_relaxed);
    for (std::uint32_t look = 0; !ready(); ++look) {
        if (look < 100) {
            _mm_pause();
            continue;
        }
        naps.fetch_add(1, std::memory_order_relaxed);
        std::this_thread::sleep_for(std::chrono::microseconds(20));
    }
    wait_ns.fetch_add(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - from).count()), std::memory_order_relaxed);
}

/// `bytes` (a multiple of 4) from `from` (4-byte aligned); every load a whole line's worth
__attribute__((target("sse4.1"))) inline void ReadShared(void* to, const void* from, std::size_t bytes) {
    auto* out = static_cast<std::uint8_t*>(to);
    const auto* in = static_cast<const std::uint8_t*>(from);
    const auto word = [&] {
        const std::uint32_t w = *reinterpret_cast<const volatile std::uint32_t*>(in);
        std::memcpy(out, &w, 4), in += 4, out += 4, bytes -= 4;
    };
    while (bytes >= 4 && (reinterpret_cast<std::uintptr_t>(in) & 15) != 0) word();
    _mm_mfence(); // (streaming loads may pass earlier ones)
    for (; bytes >= 16; in += 16, out += 16, bytes -= 16) _mm_storeu_si128(reinterpret_cast<__m128i*>(out), _mm_stream_load_si128(const_cast<__m128i*>(reinterpret_cast<const __m128i*>(in))));
    _mm_mfence();
    while (bytes >= 4) word();
}
} // namespace render::cheap
