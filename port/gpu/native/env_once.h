// SPDX-License-Identifier: GPL-2.0-or-later
// getenv for a name that is asked at every call of a hook: looked up once, kept by the address of the name (string literals only). The port's variables do not change after the start.
#pragma once
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
namespace Core {
inline const char* EnvOnce(const char* name) {
    struct Slot {
        std::atomic<const char*> name{nullptr}, value{nullptr};
        std::atomic<bool> ready{false};
    };
    static constinit std::array<Slot, 256> table{};
    const std::size_t home = static_cast<std::size_t>((reinterpret_cast<std::uintptr_t>(name) * 0x9e3779b97f4a7c15ull) >> 56);
    for (std::size_t n = 0; n < 16; ++n) {
        Slot& s = table[(home + n) % table.size()];
        const char* known = s.name.load(std::memory_order_acquire);
        if (known == nullptr && s.name.compare_exchange_strong(known, name, std::memory_order_acq_rel)) {
            const char* value = std::getenv(name);
            s.value.store(value, std::memory_order_relaxed);
            s.ready.store(true, std::memory_order_release);
            return value;
        }
        if (known == name) {
            if (s.ready.load(std::memory_order_acquire)) return s.value.load(std::memory_order_relaxed);
            break; // (another thread is just asking)
        }
    }
    return std::getenv(name);
}
} // namespace Core
