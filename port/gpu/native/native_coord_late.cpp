// COORD-1212-bazzite C6a: the late-write audit (see the header)
#include "native/native_coord_late.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>
#include <nlohmann/json.hpp>
#include "common/thread.h"
#include "native/native_content.h"

namespace Core::Vkb::Coord::LateWrite {
namespace {

constexpr u64 MaxRangeBytes = 4ull << 20; ///< a larger range is not hashed (counted)
constexpr size_t MaxPending = 1 << 14;     ///< units waiting for their GPU completion (more: dropped, counted)

bool EnvOn() {
    const char* e = std::getenv("TLG_COORD_LATE_AUDIT");
    return e != nullptr && e[0] == '1';
}
const bool env_default = EnvOn();
std::atomic<bool> on{env_default};
BytesFn bytes_fn = nullptr;
DoneFn done_fn = nullptr;

struct Hashed {
    const u8* host;
    u64 bytes;
    u64 hash;
    u64 handle{}, begin{};
};
struct Unit {
    u64 value;
    u8 cls;
    std::vector<Hashed> ranges;
};
std::mutex m;
std::condition_variable cv;
std::deque<Unit> pending; ///< (m) handed to the audit thread (it keeps them until the GPU completes them)
bool thread_started = false;

std::atomic<u64> c_units{0}, c_units_in_place{0}, c_ranges{0}, c_bytes{0}, c_large{0}, c_unreadable{0}, c_dropped{0}, c_checked{0}, c_changed_units{0},
    c_changed_ranges{0}, c_changed_bytes{0}, c_hash_us{0}, c_passes{0}, c_inflight{0};
constexpr size_t Classes = 16;
std::array<std::atomic<u64>, Classes> c_checked_by{}, c_changed_by{};
std::atomic<u64> c_changed_ahead{0}, c_checked_ahead{0};
struct Sample {
    u64 value, bytes;
    u8 cls;
    bool ahead;
    u64 handle, begin, length, address;
};
std::mutex samples_m;
std::deque<Sample> samples; ///< (samples_m) the last changes

u64 NowUs() {
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}
bool Hash(const u8* host, u64 bytes, u64& out) {
    return Core::NativeContent::HashGuarded3(reinterpret_cast<u64>(host), bytes, out);
}
constexpr u8 ProbeClass = 0x80; ///< a unit of Probe (counted apart)
std::atomic<u32> probe_detected{0}, probe_completed{0};
std::atomic<bool> probe_cancel{false};

/// A unit whose in-place input changed while the GPU had not completed it (`done` read after the hashing: a definite in-flight write)
void NoteChanged(const Unit& u, u32 changed, u64 changed_bytes, bool ahead, const Hashed& first) {
    if (u.cls & ProbeClass) {
        probe_detected.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    c_changed_units.fetch_add(1, std::memory_order_relaxed);
    c_changed_ranges.fetch_add(changed, std::memory_order_relaxed);
    c_changed_bytes.fetch_add(changed_bytes, std::memory_order_relaxed);
    c_changed_by[u.cls % Classes].fetch_add(1, std::memory_order_relaxed);
    if (ahead) {
        c_changed_ahead.fetch_add(1, std::memory_order_relaxed);
    }
    std::scoped_lock lock{samples_m};
    samples.push_back({u.value, changed_bytes, u.cls, ahead, first.handle, first.begin, first.bytes, reinterpret_cast<u64>(first.host)});
    if (samples.size() > 16) {
        samples.pop_front();
    }
}
/// Every pass: units the GPU completed leave (checked: no in-flight write seen); the others are hashed again. A change counts only when the GPU had still
/// not completed the unit after the hashing, so a write the game makes after it saw the completion is never counted (the audit misses writes between its
/// last pass and the completion instead: it undercounts, it does not invent)
void Thread() {
    Common::SetCurrentThreadName("vkb:LateAudit");
    std::vector<Unit> inflight;
    for (;;) {
        {
            std::unique_lock lock{m};
            cv.wait_for(lock, std::chrono::milliseconds(2), [&] { return !pending.empty() || !inflight.empty(); });
            while (!pending.empty()) {
                inflight.push_back(std::move(pending.front()));
                pending.pop_front();
            }
        }
        const auto completed = [&](const Unit& u, u64 done) {
            if ((u.cls & ProbeClass) && probe_cancel.load(std::memory_order_relaxed)) {
                return true;
            }
            if (u.value > done) {
                return false;
            }
            if (u.cls & ProbeClass) {
                probe_completed.fetch_add(1, std::memory_order_relaxed);
                return true;
            }
            c_checked.fetch_add(1, std::memory_order_relaxed);
            c_checked_by[u.cls % Classes].fetch_add(1, std::memory_order_relaxed);
            if (DecisionsFor(u.value).issued) {
                c_checked_ahead.fetch_add(1, std::memory_order_relaxed);
            }
            return true;
        };
        std::erase_if(inflight, [&](const Unit& u) { return completed(u, done_fn()); });
        for (auto it = inflight.begin(); it != inflight.end();) {
            u32 changed = 0;
            u64 changed_bytes = 0;
            const Hashed* first=nullptr;
            for (const Hashed& h : it->ranges) {
                u64 now = 0;
                if (Hash(h.host, h.bytes, now) && now != h.hash) {
                    if(!first) first=&h;
                    ++changed, changed_bytes += h.bytes;
                }
            }
            if (changed != 0 && it->value > done_fn()) {
                if (it->cls & ProbeClass) {
                    NoteChanged(*it, changed, changed_bytes, false, *first);
                    it = inflight.erase(it);
                    continue;
                }
                const bool ahead = DecisionsFor(it->value).issued;
                c_checked.fetch_add(1, std::memory_order_relaxed);
                c_checked_by[it->cls % Classes].fetch_add(1, std::memory_order_relaxed);
                if (ahead) {
                    c_checked_ahead.fetch_add(1, std::memory_order_relaxed);
                }
                NoteChanged(*it, changed, changed_bytes, ahead, *first);
                it = inflight.erase(it);
            } else {
                ++it;
            }
        }
        c_passes.fetch_add(1, std::memory_order_relaxed);
        c_inflight.store(inflight.size(), std::memory_order_relaxed);
        std::this_thread::sleep_for(std::chrono::microseconds(500));
    }
}

} // namespace

bool On() {
    return on.load(std::memory_order_relaxed);
}
void SetOn(bool v) {
    on.store(v, std::memory_order_relaxed);
}
bool EnvDefault() {
    return env_default;
}
void Init(BytesFn bytes, DoneFn done) {
    bytes_fn = bytes, done_fn = done;
}

void AtSubmit(u64 value, const Footprint& recorded, u8 cls) {
    if (!On() || bytes_fn == nullptr || value == 0) {
        return;
    }
    c_units.fetch_add(1, std::memory_order_relaxed);
    const u64 t0 = NowUs();
    Unit u{value, cls, {}};
    for (const Range& r : recorded.ranges) {
        if (r.write || r.image || r.end <= r.begin) {
            continue; // (in-place GPU writes and images are not what a late CPU write changes under a read)
        }
        const u64 bytes = r.end - r.begin;
        if (bytes > MaxRangeBytes) {
            if (bytes_fn(r.handle, r.begin, 1) != nullptr) {
                c_large.fetch_add(1, std::memory_order_relaxed);
            }
            continue;
        }
        const u8* host = bytes_fn(r.handle, r.begin, bytes);
        if (host == nullptr) {
            continue; // not in place
        }
        u64 h = 0;
        if (!Hash(host, bytes, h)) {
            c_unreadable.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        u.ranges.push_back({host, bytes, h, r.handle, r.begin});
        c_ranges.fetch_add(1, std::memory_order_relaxed);
        c_bytes.fetch_add(bytes, std::memory_order_relaxed);
    }
    c_hash_us.fetch_add(NowUs() - t0, std::memory_order_relaxed);
    if (u.ranges.empty()) {
        return;
    }
    c_units_in_place.fetch_add(1, std::memory_order_relaxed);
    {
        std::scoped_lock lock{m};
        if (!thread_started) {
            thread_started = true;
            std::thread{Thread}.detach();
        }
        if (pending.size() >= MaxPending) {
            c_dropped.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        pending.push_back(std::move(u));
    }
    cv.notify_one();
}

nlohmann::json Probe() {
    if (!On() || done_fn == nullptr) {
        return {{"skipped", "late_audit=0"}};
    }
    static std::array<u8, 65536> never_done{}, done{}; // (static: the audit thread may still hold the pointers)
    const auto push = [](const u8* p, u64 value) {
        Unit u{value, ProbeClass, {}};
        u64 h = 0;
        (void)Hash(p, 65536, h);
        u.ranges.push_back({p, 65536, h});
        {
            std::scoped_lock lock{m};
            if (!thread_started) {
                thread_started = true;
                std::thread{Thread}.detach();
            }
            pending.push_back(std::move(u));
        }
        cv.notify_one();
    };
    const auto wait_for = [](const std::atomic<u32>& c, u32 from) {
        for (int i = 0; i < 400 && c.load() == from; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return c.load() != from;
    };
    probe_cancel = false;
    // negative: a unit the GPU completed already (value 1), written right after: never counted
    const u32 d0 = probe_detected.load(), c0 = probe_completed.load();
    push(done.data(), 1);
    done[100] ^= 0x5a;
    const bool retired = wait_for(probe_completed, c0);
    const bool negative_counted = probe_detected.load() != d0;
    // positive: a unit the GPU never completes, unchanged for a while (no false change), then written: counted
    const u32 d1 = probe_detected.load();
    push(never_done.data(), ~0ull >> 1);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    const bool quiet = probe_detected.load() == d1;
    never_done[4096] ^= 0xa5;
    const bool detected = wait_for(probe_detected, d1);
    probe_cancel = true; // (an undetected unit leaves now)
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    probe_cancel = false;
    return {{"completed_unit_written_not_counted", retired && !negative_counted},
            {"in_flight_unit_unchanged_not_counted", quiet},
            {"in_flight_unit_written_counted", detected},
            {"pass", retired && !negative_counted && quiet && detected}};
}

nlohmann::json Report() {
    nlohmann::json by = nlohmann::json::object();
    static constexpr const char* names[] = {"held", "stream", "routed", "graph"};
    for (size_t c = 1; c < Classes; ++c) {
        const u64 checked = c_checked_by[c].load();
        if (checked == 0) {
            continue;
        }
        std::string name;
        for (u32 b = 0; b < 4; ++b) {
            if (c & (1u << b)) {
                name += name.empty() ? names[b] : std::string{"+"} + names[b];
            }
        }
        const u64 changed = c_changed_by[c].load();
        by[name] = {{"checked", checked}, {"changed", changed}, {"changed_per_mille", checked != 0 ? changed * 1000 / checked : 0}};
    }
    nlohmann::json last = nlohmann::json::array();
    {
        std::scoped_lock lock{samples_m};
        for (const Sample& s : samples) {
            last.push_back({{"value", s.value}, {"bytes", s.bytes}, {"class", s.cls}, {"issued_ahead", s.ahead},
                            {"first_range", {{"handle",s.handle}, {"begin",s.begin}, {"length",s.length}, {"address",s.address}}}});
        }
    }
    const u64 waiting = c_inflight.load();
    return {{"on", On()},
            {"units", c_units.load()},
            {"units_reading_in_place", c_units_in_place.load()},
            {"ranges_hashed", c_ranges.load()},
            {"bytes_hashed", c_bytes.load()},
            {"hash_us_at_submit", c_hash_us.load()},
            {"ranges_too_large", c_large.load()},
            {"unreadable", c_unreadable.load()},
            {"dropped", c_dropped.load()},
            {"waiting_for_gpu", waiting},
            {"passes", c_passes.load()},
            {"checked", c_checked.load()},
            {"changed_units", c_changed_units.load()},
            {"changed_ranges", c_changed_ranges.load()},
            {"changed_bytes", c_changed_bytes.load()},
            {"issued_ahead", {{"checked", c_checked_ahead.load()}, {"changed", c_changed_ahead.load()}}},
            {"by_class", by},
            {"last_changes", last}};
}

} // namespace Core::Vkb::Coord::LateWrite
