// SPDX-License-Identifier: GPL-2.0-or-later
// leave_out: two experiments that change the picture, both off: scene objects far from the boy, or under a name, are not drawn. The questions are answered by
// native_test_delay.cpp (/test_delay?radius=, ?hide=), which sets the pointers while they are on; so readers and offline tests need nothing but this header
#pragma once
#include <atomic>
#include <cstdint>
namespace render::leave_out {
inline std::atomic<bool (*)(std::uint64_t component)> hidden{nullptr};
inline std::atomic<bool (*)(float place[3], float& radius)> near{nullptr};
[[nodiscard]] inline bool Hidden(std::uint64_t component) {
    const auto f = hidden.load(std::memory_order_relaxed);
    return f != nullptr && f(component);
}
[[nodiscard]] inline bool Near(float place[3], float& radius) {
    const auto f = near.load(std::memory_order_relaxed);
    return f != nullptr && f(place, radius);
}
} // namespace render::leave_out
