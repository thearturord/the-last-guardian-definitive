// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <mutex>

namespace producer_range {
using U = std::uint64_t;
constexpr U Stride = 112, Capacity = 64000 * Stride, Page = 4096;
enum class Mode { Off, Check, Use };
inline Mode mode() {
    static const Mode m = [] {
        // Default to the audited fast path. Explicit 0 or invalid settings
        // keep full scans. Mode 1 checks every candidate against a full scan.
        const auto* s = std::getenv("TLG_VKB_PRODUCER_RANGE");
        if (!s) return Mode::Use;
        if (s[0] && !s[1]) {
            if (*s == '1') return Mode::Check;
            if (*s == '2') return Mode::Use;
        }
        return Mode::Off;
    }();
    return m;
}

// Only the in-place WRITE_DISCARD from RenderDev_UpdateDynamicResource.
// 01c45911 computes stride * count, passes it in r9d, then copies that
// prefix before the explicit Unmap. Other callers can write anywhere.
struct Map {
    U base, bytes, pointer, id, caller, length, stride, bind;
    bool discard;
    bool eligible() const {
        return base && base <= ~U{} - Capacity && bytes == Capacity && pointer == base &&
               id && caller == 0x01c4594d && length && length < Capacity &&
               length % Stride == 0 && stride == Stride && bind == 8 && discard;
    }
};

struct Scan {
    U limit{}, ticket{};
    bool reduced{}, audit{};
    bool outside(U offset) const { return audit && offset >= limit; }
    U bytes(U total) const { return reduced && !audit ? limit : total; }
};

// A single allocation. A second owner, an overlapping notification, another
// Map before the resolver finishes, or an implicit Unmap breaks the chain.
// Never carry a guessed high-water mark across missed or reordered jobs.
class Tracker {
    std::mutex lock;
    std::atomic<U> start{};
    U serial{}, pending{}, owner{}, length{}, samples{};
    bool ready{}, verified{}, failed{};
public:
    bool touches(U p, U n) const {
        const U a = start.load();
        return a && n && (p < a ? a - p < n : p - a < Capacity);
    }
    void invalidate(U p, U n) {
        if (!touches(p, n)) return;
        std::scoped_lock guard(lock);
        if (touches(p, n)) { ready = false; pending = 0; }
    }
    U begin(const Map& m) {
        if (!m.eligible()) { invalidate(m.base, m.bytes); return 0; }
        std::scoped_lock guard(lock);
        if (failed) return 0;
        if (pending || start != m.base || owner != m.id) ready = false;
        start = m.base;
        owner = m.id;
        length = m.length;
        pending = ++serial;
        return pending;
    }
    Scan select(U ticket, U address, U id, U bytes, bool baseline, Mode m) {
        std::scoped_lock guard(lock);
        if (!ticket || pending != ticket || start != address || owner != id ||
            bytes != Capacity || failed || m == Mode::Off) {
            if (touches(address, bytes)) { ready = false; pending = 0; }
            return {bytes};
        }
        if (!baseline || !ready) return {bytes, ticket};
        const U end = (length + Page - 1) / Page * Page;
        if (end == bytes) return {bytes, ticket};
        // Check always compares the entire suffix. Use keeps a periodic
        // full oracle and permanently disables narrowing on disagreement.
        return {end, ticket, true, m == Mode::Check || ++samples % 64 == 0};
    }
    void finish(Scan scan, bool missed) {
        std::scoped_lock guard(lock);
        failed |= missed;
        if (scan.ticket && pending == scan.ticket) {
            ready = !failed;
            pending = 0;
        }
    }
};
inline Tracker tracker;
inline void changed(U p, U n) {
    if (mode() != Mode::Off) tracker.invalidate(p, n);
}
} // namespace producer_range

namespace Core::Vkb {
void ProducerUnmapped(producer_range::U memory, producer_range::U bytes, producer_range::U ticket);
}
