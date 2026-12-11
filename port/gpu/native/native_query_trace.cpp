// SPDX-License-Identifier: GPL-2.0-or-later
// Physics query round trip trace (see native_query_trace.h). Test only, off unless TLG_QUERY_TRACE=1.

#include "native/native_query_trace.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>
#include <nlohmann/json.hpp>

#include "native/native_debug_server.h"
#include "native/native_vkb_stream.h"

namespace Core::QueryTrace {
namespace {

u64 Now() {
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

enum Step : u32 { Request, Pickup, B5, Recorder, Submitted, GpuDone, Popped, Waited, Label, CollectMade, Enter, Read, PrevDone, Steps };
constexpr const char* StepNames[Steps] = {"request", "pickup", "b5", "recorder", "submitted", "gpu_done", "popped", "waited", "label", "collect_made", "enter", "read", "prev_done"};

constexpr u32 Ring = 256;
struct Slot {
    std::array<std::atomic<u64>, Steps> t{};
    std::atomic<u32> seq{0};
    std::atomic<u64> value{0}, label_unit{0};
};
std::array<Slot, Ring> slots;
std::atomic<u32> next_seq{0}, last_label_seq{0};
std::atomic<u64> last_request{0}, last_pickup{0}, last_collect{0};
thread_local u32 t_submit = 0;
thread_local u64 t_enter = 0, t_enter_collect = 0;
thread_local u32 t_enter_seq = 0;

Slot* SlotOf(u32 seq) {
    if (seq == 0) {
        return nullptr;
    }
    Slot& s = slots[seq % Ring];
    return s.seq.load(std::memory_order_acquire) == seq ? &s : nullptr;
}
void Set(u32 seq, Step step, u64 t) {
    if (Slot* s = SlotOf(seq)) {
        u64 zero = 0;
        s->t[step].compare_exchange_strong(zero, t, std::memory_order_relaxed);
    }
}

// intervals between consecutive lifecycle points, per closed unit (ns)
struct Interval {
    const char* name;
    Step from, to;
};
constexpr Interval Intervals[] = {
    {"request_to_pickup", Request, Pickup},      {"pickup_to_b5", Pickup, B5},           {"b5_to_recorder", B5, Recorder},
    {"recorder_to_submitted", Recorder, Submitted}, {"submitted_to_gpu_done", Submitted, GpuDone}, {"gpu_done_to_label", GpuDone, Label},
    {"popped_to_waited", Popped, Waited},        {"submitted_to_popped", Submitted, Popped}, {"label_to_enter", Label, Enter},
    {"enter_to_read", Enter, Read},              {"collect_made_to_enter", CollectMade, Enter}, {"request_to_label", Request, Label},
    {"collect_made_to_b5", CollectMade, B5},     {"request_to_collect_made", Request, CollectMade},
    {"submitted_to_prev_done", Submitted, PrevDone}, {"prev_done_to_gpu_done", PrevDone, GpuDone},
};
constexpr size_t NumIntervals = sizeof(Intervals) / sizeof(Intervals[0]);
constexpr size_t MaxSamples = 20000;
std::mutex stats_mutex;
std::array<std::vector<s64>, NumIntervals> samples;
u64 closed = 0, incomplete = 0, gpu_before_pop = 0;
std::vector<s64> pickup_to_request;
u64 id_match = 0, id_mismatch = 0, id_unknown = 0;
// GPU stamps by timeline value (begin / end in the CPU clock), and the closed units waiting for them
constexpr u64 GpuRing = 4096;
struct GpuRow {
    u64 value = 0, begin = 0, end = 0;
};
std::array<GpuRow, GpuRing> gpu_rows; // stats_mutex
struct Finalize {
    u32 seq;
    u64 value, submitted, label;
};
std::deque<Finalize> to_finalize; // stats_mutex
std::array<std::vector<s64>, 5> gpu_samples; // stats_mutex
constexpr const char* GpuNames[5] = {"gpu_submitted_to_begin", "gpu_begin_to_end (own)", "gpu_prev_end_to_begin", "gpu_end_to_label", "gpu_prev_end_minus_submitted"};
u64 gpu_finalized = 0, gpu_dropped = 0;
// the query unit's submission content, summed over units (stats_mutex)
u64 content_units = 0, content_foreign = 0, content_waits = 0, content_signals = 0;
std::array<u64, 16> content_kind{}; ///< each request: time since the render thread's last pick-up (does it miss that pick-up?)

// our own GPU waiter: the real completion time of each query unit, whatever the completion thread's order
std::mutex waiter_mutex;
std::condition_variable waiter_cv;
std::deque<std::pair<u32, u64>> waiter_queue;
void WaiterThread() {
    for (;;) {
        std::pair<u32, u64> item;
        {
            std::unique_lock lock{waiter_mutex};
            waiter_cv.wait(lock, [] { return !waiter_queue.empty(); });
            item = waiter_queue.front();
            waiter_queue.pop_front();
        }
        // the submission before this one on our single queue (every submission starts with a barrier over the ones before it): queue wait vs own GPU time
        Core::Vkb::Stream::Wait(item.second - 1);
        Set(item.first, PrevDone, Now());
        Core::Vkb::Stream::Wait(item.second);
        Set(item.first, GpuDone, Now());
    }
}

nlohmann::json Stats(std::vector<s64> v) {
    if (v.empty()) {
        return {{"n", 0}};
    }
    std::sort(v.begin(), v.end());
    const auto at = [&](double q) { return static_cast<double>(v[std::min<size_t>(v.size() - 1, static_cast<size_t>(q * static_cast<double>(v.size())))]) / 1e3; };
    double sum = 0;
    for (const s64 x : v) {
        sum += static_cast<double>(x);
    }
    return {{"n", v.size()}, {"p10_us", at(0.1)}, {"p50_us", at(0.5)}, {"p90_us", at(0.9)}, {"mean_us", sum / static_cast<double>(v.size()) / 1e3}};
}

nlohmann::json Endpoint(const DebugServer::Params& p) {
    std::scoped_lock lock{stats_mutex};
    if (p.contains("reset")) {
        for (auto& s : samples) {
            s.clear();
        }
        closed = incomplete = gpu_before_pop = 0;
        pickup_to_request.clear();
        id_match = id_mismatch = id_unknown = 0;
        for (auto& g : gpu_samples) {
            g.clear();
        }
        to_finalize.clear();
        gpu_finalized = gpu_dropped = 0;
        content_units = content_foreign = content_waits = content_signals = 0;
        content_kind.fill(0);
        return {{"reset", true}};
    }
    nlohmann::json j;
    j["on"] = On();
    j["units"] = next_seq.load();
    j["closed"] = closed;
    j["incomplete"] = incomplete;
    j["gpu_done_before_popped"] = gpu_before_pop;
    j["pickup_to_next_request"] = Stats(pickup_to_request);
    j["explicit_ids"] = {{"reader_unit_matches_newest_label", id_match}, {"reader_unit_differs", id_mismatch}, {"reader_unit_unknown", id_unknown}};
    {
        static constexpr const char* kinds[] = {"draw", "dispatch", "copy", "clear", "other", "upload", "copy_buffer", "copy_gds", "fill", "upload_initial", "upload_cpu_written"};
        const double n = content_units ? static_cast<double>(content_units) : 1.0;
        j["unit_content_per_unit"]["units"] = content_units;
        j["unit_content_per_unit"]["foreign_jobs_open_before"] = static_cast<double>(content_foreign) / n;
        j["unit_content_per_unit"]["label_waits"] = static_cast<double>(content_waits) / n;
        j["unit_content_per_unit"]["label_signals"] = static_cast<double>(content_signals) / n;
        for (size_t k = 0; k < 11; ++k) {
            j["unit_content_per_unit"]["released"][kinds[k]] = static_cast<double>(content_kind[k]) / n;
        }
    }
    j["gpu"]["finalized"] = gpu_finalized;
    j["gpu"]["dropped_no_stamps"] = gpu_dropped;
    for (size_t i = 0; i < gpu_samples.size(); ++i) {
        j["gpu"][GpuNames[i]] = Stats(gpu_samples[i]);
    }
    for (size_t i = 0; i < NumIntervals; ++i) {
        j["intervals"][Intervals[i].name] = Stats(samples[i]);
    }
    return j;
}
void RegisterEndpoint() {
    static std::once_flag once;
    std::call_once(once, [] {
        DebugServer::Register("/query_trace", "physics query round trip per step (TLG_QUERY_TRACE=1); ?reset=1", Endpoint);
        std::thread{WaiterThread}.detach();
    });
}

void Close(u32 seq) {
    Slot* s = SlotOf(seq);
    if (s == nullptr) {
        return;
    }
    std::array<u64, Steps> t{};
    for (u32 i = 0; i < Steps; ++i) {
        t[i] = s->t[i].load(std::memory_order_relaxed);
    }
    std::scoped_lock lock{stats_mutex};
    bool any_missing = false;
    for (size_t i = 0; i < NumIntervals; ++i) {
        const u64 a = t[Intervals[i].from], b = t[Intervals[i].to];
        if (a == 0 || b == 0) {
            any_missing = true;
            continue;
        }
        if (samples[i].size() < MaxSamples) {
            samples[i].push_back(static_cast<s64>(b) - static_cast<s64>(a));
        }
    }
    ++closed;
    if (any_missing) {
        ++incomplete;
    }
    if (t[GpuDone] != 0 && t[Popped] != 0 && t[GpuDone] <= t[Popped]) {
        ++gpu_before_pop;
    }
    if (const u64 v = s->value.load(std::memory_order_relaxed); v > 1 && to_finalize.size() < 4096) {
        to_finalize.push_back({seq, v, t[Submitted], t[Label]});
    }
}
/// stats_mutex held: units whose own and previous submissions' stamps are in
void FinalizeLocked() {
    while (!to_finalize.empty()) {
        const Finalize f = to_finalize.front();
        const GpuRow& own = gpu_rows[f.value % GpuRing];
        const GpuRow& prev = gpu_rows[(f.value - 1) % GpuRing];
        if (own.value != f.value || prev.value != f.value - 1) {
            const u64 newest = gpu_rows[(f.value + 64) % GpuRing].value;
            if (newest >= f.value + 64 || to_finalize.size() > 512) { // its stamps never came (an unstamped submission)
                ++gpu_dropped;
                to_finalize.pop_front();
                continue;
            }
            return;
        }
        to_finalize.pop_front();
        if (own.begin == 0 || own.end == 0 || prev.end == 0) {
            ++gpu_dropped;
            continue;
        }
        const auto add = [](size_t i, s64 v) {
            if (gpu_samples[i].size() < MaxSamples) {
                gpu_samples[i].push_back(v);
            }
        };
        add(0, static_cast<s64>(own.begin) - static_cast<s64>(f.submitted));
        add(1, static_cast<s64>(own.end) - static_cast<s64>(own.begin));
        add(2, static_cast<s64>(own.begin) - static_cast<s64>(prev.end));
        if (f.label != 0) {
            add(3, static_cast<s64>(f.label) - static_cast<s64>(own.end));
        }
        add(4, static_cast<s64>(prev.end) - static_cast<s64>(f.submitted));
        ++gpu_finalized;
    }
}

} // namespace

bool On() {
    static const bool on = [] { const char* e = std::getenv("TLG_QUERY_TRACE"); return e != nullptr && e[0] == '1'; }();
    return on;
}
void NoteRequest() {
    if (On()) {
        const u64 now = Now();
        last_request.store(now, std::memory_order_relaxed);
        if (const u64 p = last_pickup.load(std::memory_order_relaxed); p != 0) {
            std::scoped_lock lock{stats_mutex};
            if (pickup_to_request.size() < MaxSamples) {
                pickup_to_request.push_back(static_cast<s64>(now) - static_cast<s64>(p));
            }
        }
    }
}
void NoteBeginRecording() {
    if (On()) {
        RegisterEndpoint();
        last_pickup.store(Now(), std::memory_order_relaxed);
    }
}
u32 NoteB5() {
    if (!On()) {
        return 0;
    }
    const u64 now = Now();
    const u32 seq = next_seq.fetch_add(1, std::memory_order_relaxed) + 1;
    Slot& s = slots[seq % Ring];
    for (auto& x : s.t) {
        x.store(0, std::memory_order_relaxed);
    }
    s.t[Request].store(last_request.load(std::memory_order_relaxed), std::memory_order_relaxed);
    s.t[Pickup].store(last_pickup.load(std::memory_order_relaxed), std::memory_order_relaxed);
    s.t[B5].store(now, std::memory_order_relaxed);
    s.seq.store(seq, std::memory_order_release);
    return seq;
}
void SetSubmit(u32 seq) {
    t_submit = seq;
}
u32 CurrentSubmit() {
    return t_submit;
}
void NoteRecorder(u32 seq) {
    Set(seq, Recorder, Now());
}
void NoteSubmitted(u32 seq, u64 value) {
    if (seq == 0) {
        return;
    }
    Set(seq, Submitted, Now());
    if (Slot* sl = SlotOf(seq)) {
        sl->value.store(value, std::memory_order_relaxed);
    }
    {
        std::scoped_lock lock{waiter_mutex};
        waiter_queue.emplace_back(seq, value);
    }
    waiter_cv.notify_one();
}
void NotePopped(u32 seq) {
    Set(seq, Popped, Now());
}
void NoteWaited(u32 seq) {
    Set(seq, Waited, Now());
}
void NoteLabel(u32 seq) {
    if (seq == 0) {
        return;
    }
    Set(seq, Label, Now());
    last_label_seq.store(seq, std::memory_order_release);
}
void NoteCollectMade() {
    if (On()) {
        last_collect.store(Now(), std::memory_order_relaxed);
    }
}
void NoteReaderEnter() {
    if (!On()) {
        return;
    }
    t_enter = Now();
    t_enter_collect = last_collect.load(std::memory_order_relaxed);
    t_enter_seq = last_label_seq.load(std::memory_order_acquire);
}
void NoteReaderRead(u64 consumed_unit) {
    if (!On() || t_enter == 0) {
        return;
    }
    const u64 now = Now();
    const u32 guessed = last_label_seq.load(std::memory_order_acquire);
    // explicit: the B5 unit whose label unit number is the one the label's newest unit has now
    u32 seq = 0;
    if (consumed_unit != 0) {
        for (u32 back = 0; back < 64 && guessed > back; ++back) {
            if (Slot* sl = SlotOf(guessed - back); sl != nullptr && sl->label_unit.load(std::memory_order_relaxed) == consumed_unit) {
                seq = guessed - back;
                break;
            }
        }
    }
    {
        std::scoped_lock lock{stats_mutex};
        if (seq == 0) {
            ++id_unknown;
        } else if (seq == guessed) {
            ++id_match;
        } else {
            ++id_mismatch;
        }
    }
    if (seq == 0) {
        seq = guessed;
    }
    Set(seq, CollectMade, t_enter_collect);
    Set(seq, Enter, t_enter);
    Set(seq, Read, now);
    Close(seq);
    t_enter = 0;
}
void NoteLabelUnit(u64 unit) {
    if (Slot* sl = SlotOf(t_submit)) {
        sl->label_unit.store(unit, std::memory_order_relaxed);
    }
}
void NoteUnitContent(u32 seq, u32 foreign, const u32* released_by_kind, u32 kinds, u32 waits, u32 signals) {
    if (!On() || seq == 0) {
        return;
    }
    std::scoped_lock lock{stats_mutex};
    ++content_units;
    content_foreign += foreign;
    content_waits += waits;
    content_signals += signals;
    for (u32 k = 0; k < kinds && k < content_kind.size(); ++k) {
        content_kind[k] += released_by_kind[k];
    }
}
void NoteGpuSubmission(u64 value, u64 begin_ns, u64 end_ns) {
    if (!On() || value == 0) {
        return;
    }
    std::scoped_lock lock{stats_mutex};
    gpu_rows[value % GpuRing] = {value, begin_ns, end_ns};
    FinalizeLocked();
}

} // namespace Core::QueryTrace
