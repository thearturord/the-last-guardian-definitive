// SPDX-License-Identifier: GPL-2.0-or-later
// Engine ownership plan A16: see native_frame.h. Written from the engine's code read in Ghidra (no decompiler output copied).

#include <thread>
#include <chrono>
#include <condition_variable>
#include <ctime>
#ifdef __linux__
#include <linux/futex.h>
#include <sched.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif
#include <array>
#include <bit>
#include "render_core/cheap.h"
#include "render_core/empty_gpu.h"
#include "native/native_query_trace.h"
#include <unordered_map>
#include "native/native_intrin.h"

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>
#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include "native/native_graph_census.h"
#include "native/native_c_path.h"
#include "native/native_draw.h"
#include "native/native_frame.h"
#include "native/native_ai.h"
#include "native/native_test_delay.h"
#include "native/native_render_scene.h"
#include "native/native_hooks.h"
#include "native/vkb_core/vkb_reflex.h"
#include "native/render_core/tally.h"

namespace Core::NativeFrame {
namespace {

template <class T>
T R(u64 address) {
    T value;
    std::memcpy(&value, reinterpret_cast<const void*>(address), sizeof(T));
    return value;
}
template <class T>
void W(u64 address, T value) {
    std::memcpy(reinterpret_cast<void*>(address), &value, sizeof(T));
}
u64 Global(u64 ghidra) {
    return NativeDraw::ImageBase() + (ghidra - 0x1000000);
}
u64 Virtual(u64 object, u64 offset) {
    return R<u64>(R<u64>(object) + offset);
}
bool LegacyOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_LEGACY_ENGINE_FRAME"); return e != nullptr && e[0] == '1'; }();
    return on;
}
extern "C" uint32_t runtime_thread_tcb_offset(void);
u64 GuestTcb() {
    return __readgsqword(runtime_thread_tcb_offset());
}

constexpr u64 NodeAnnounce = 0x01e4a5d0, NodeStart = 0x01e4a6f0, NodeRelease = 0x01e4a8a0, GraphFinish = 0x01e49580;

std::atomic<u64> graph_runs{0}, graph_nodes{0}, graph_ran{0}, graph_polls{0}, graph_failed{0};

void Call1(u64 ghidra, u64 a) {
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(ghidra))(a);
}
void CallSlot(u64 object, u64 slot) {
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Virtual(object, slot))(object);
}

constexpr u64 App = 0x069a1b40, JobSystem = 0x069f2b40, ThreadOwner = 0x069ac2c0, SleepQueueName = 0x025983be, RunJob = 0x01e4baf0;
// The game's import stubs (they reach the HLE kernel / libc).
constexpr u64 CreateEqueue = 0x024bf158, DeleteEqueue = 0x024bf178, AddHrTimer = 0x024bd928, DeleteHrTimer = 0x024bd898, WaitEqueue = 0x024bd8b8,
              Usleep = 0x024bd908, WaitSema = 0x024bf058, SignalSema = 0x024bf028, Srand = 0x024bedf8, PthreadSelf = 0x024bdbd8,
              MutexLock = 0x024bdbf8, MutexUnlock = 0x024bdbb8;

std::atomic<u64> main_frames{0};
render::Tally worker_jobs{0};
std::atomic<u64> worker_threads{0}, worker_blocked{0}, worker_idles{0}, worker_exits{0};
// CollectJob (012558a0) parks on the query label. Only back off after
// scanning the other queues. Never hold a guest pointer across the retry.
constexpr u64 CollectCallback = 0x01729b90;
const bool default_query_wake = [] {
    const char* e = std::getenv("TLG_QUERY_WAKE");
    return e && e[0] == '1';
}();
std::atomic<bool> query_wake{default_query_wake};
std::atomic<u64> collect_retries{0}, collect_cpu_ns{0}, collect_sleeps{0}, collect_woken{0};
struct QueryWake {
    std::mutex mutex;
    std::condition_variable changed;
    std::atomic<u64> address{0}, epoch{0};
};
QueryWake& WakeState() {
    static auto* state = new QueryWake;
    return *state;
}
u64 WorkerCpuNs() {
#ifdef __linux__
    timespec t{};
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t) == 0) {
        return static_cast<u64>(t.tv_sec) * 1'000'000'000 + t.tv_nsec;
    }
#endif
    return 0;
}

/// CPU census (/test_delay?job_times=1): per job callback (job + 8) and the first word of its record (job + 0x30): runs, ns; the loop's own time
struct JobTime {
    u64 runs = 0, ns = 0, max_ns = 0, blocked = 0;
};
std::mutex job_time_lock;
std::unordered_map<u64, JobTime> job_times; ///< key: callback << 0 ^ record word hash (both kept in job_time_keys)
std::unordered_map<u64, std::pair<u64, u64>> job_time_keys;
std::unordered_map<u64, std::string> job_task_names; ///< task run function -> name
/// Blocked-job watcher (TEST, off: TLG_JOB_BLOCKED_SLEEP=1; measured 2026-12-02: worker CPU -10 %, fps 126 -> 101 heaviest, 125 -> 109 spears: the
/// sleepers' wake-up is too slow for the animation jobs' release on the chain; the engine's re-picking stays the default): when only parked jobs are left,
/// one worker watches them (re-picks as before) and the others sleep on the job semaphore as idle workers do; the watcher wakes sleepers when it leaves
/// to run a job while parked jobs remain, so a released job never waits for a running one.
std::atomic<bool> g_blocked_watch{false};
std::atomic<s32> g_blocked_sleepers{0};
std::atomic<u64> c_watch_takes{0}, c_blocked_sleeps{0}, c_watch_wakes{0};
const bool default_job_sleep = [] { const char* e = std::getenv("TLG_JOB_BLOCKED_SLEEP"); return e != nullptr && e[0] == '1'; }();
std::atomic<bool> job_sleep{default_job_sleep}; ///< live: /test_delay?job_sleep=0/1 (read every pass of the worker loop; both directions are safe mid-run)
bool JobSpinLegacy() { // true = the engine's re-picking (the default)
    return !job_sleep.load(std::memory_order_relaxed);
}
std::atomic<u64> jt_loop_ns{0}, jt_sleep_ns{0}, jt_job_ns{0}, jt_nap_ns{0}, jt_naps{0};
thread_local bool t_jt_worker = false;
u64 JtNow() {
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}
void JtNote(u64 callback, u64 word, u64 ns, bool was_blocked) {
    const u64 key = callback * 0x9e3779b97f4a7c15ull ^ word;
    std::scoped_lock lock{job_time_lock};
    JobTime& t = job_times[key];
    job_time_keys[key] = {callback, word};
    if (was_blocked) {
        ++t.blocked;
        return;
    }
    ++t.runs, t.ns += ns, t.max_ns = std::max(t.max_ns, ns);
}

template <class... A>
u64 CallG(u64 ghidra, A... a) {
    return reinterpret_cast<u64(PS4_SYSV_ABI*)(A...)>(Global(ghidra))(a...);
}
const bool default_nap_yield = [] { const char* e = std::getenv("TLG_NAP_YIELD"); return e != nullptr && e[0] == '1'; }();
std::atomic<bool> nap_yield{default_nap_yield};
bool NapYield() {
    return nap_yield.load(std::memory_order_relaxed);
}
/// The engine's short sleep: a one-shot timer on the thread's own sleep queue (TCB - 0x28), waited with a `usec` timeout; usleep when no timer.
void Nap(u64 tcb, s64 nsec, u32 usec) {
    const bool jt = t_jt_worker && Core::TestDelay::JobTimesOn();
    const u64 n0 = jt ? JtNow() : 0;
    struct NapTime {
        bool on;
        u64 t0;
        ~NapTime() {
            if (on) {
                jt_nap_ns.fetch_add(JtNow() - t0, std::memory_order_relaxed);
                jt_naps.fetch_add(1, std::memory_order_relaxed);
            }
        }
    } nap_time{jt, n0};
    if (NapYield() && static_cast<s64>(usec) * 1000 < nsec) {
        // C7c O2 (TEST, off: TLG_NAP_YIELD=1, live /test_delay?nap_yield=0/1): the timer (nsec) outlasts the wait's timeout (usec), so the wait
        // returns empty after its timeout and the timer is deleted unfired. The emulated equeue spends that as a yield loop around its timer map
        // (equeue.cpp WaitForSmallTimerImpl: one pass for a 1 us timeout); this is the same single yield without the timer bookkeeping.
        std::this_thread::yield();
        return;
    }
    struct {
        s64 sec, nsec;
    } when{0, nsec};
    u32 timeout = usec;
    const u64 queue = R<u64>(tcb - 0x28);
    if (static_cast<s32>(CallG(AddHrTimer, queue, u64{0}, reinterpret_cast<u64>(&when), u64{0})) == 0) {
        alignas(16) u8 event[64] = {};
        u32 got = 0;
        if (static_cast<s32>(CallG(WaitEqueue, queue, reinterpret_cast<u64>(event), u64{1}, reinterpret_cast<u64>(&got),
                                   reinterpret_cast<u64>(&timeout))) != 0) {
            CallG(DeleteHrTimer, queue, u64{0});
        }
    } else {
        CallG(Usleep, u64{usec});
    }
}
/// C7c O1 (TEST, off: TLG_JOB_RING_PEEK=1, live /test_delay?ring_peek=0/1): a pop first compares the ring's read and write indices without the
/// ring's spin lock and returns "empty" without locking when they are equal. A non-empty ring is popped under the lock exactly as before.
const bool default_ring_peek = [] { const char* e = std::getenv("TLG_JOB_RING_PEEK"); return e != nullptr && e[0] == '1'; }();
std::atomic<bool> ring_peek{default_ring_peek};
bool RingPeek() {
    return ring_peek.load(std::memory_order_relaxed);
}
/// C7 M1 (TEST, off: TLG_STATS_PERTHREAD=1, live /test_delay?stats_perthread=0/1): the hot worker counters (jobs, blocked, idles, peek skips) go to a
/// per-thread cache line instead of shared atomics (sums are reported; both modes add to the same totals).
const bool default_stats_pt = [] { const char* e = std::getenv("TLG_STATS_PERTHREAD"); return e != nullptr && e[0] == '1'; }();
std::atomic<bool> stats_pt{default_stats_pt};
struct alignas(64) PtStats {
    std::atomic<u64> jobs{0}, blocked{0}, idles{0}, peek_skips{0};
};
constexpr u32 PtSlots = 64;
PtStats pt_stats[PtSlots];
std::atomic<u32> pt_next{0};
alignas(64) render::Tally c_peek_skips{0};
PtStats* MyPt() {
    thread_local PtStats* mine = [] {
        const u32 i = pt_next.fetch_add(1, std::memory_order_relaxed);
        return i < PtSlots ? &pt_stats[i] : nullptr;
    }();
    return mine;
}
/// Adds to the per-thread slot (stats_perthread on and a slot left) or to the shared counter.
template <class Shared>
void Count(std::atomic<u64> PtStats::*field, Shared& shared) {
    if (stats_pt.load(std::memory_order_relaxed)) {
        if (PtStats* p = MyPt()) {
            (p->*field).store((p->*field).load(std::memory_order_relaxed) + 1, std::memory_order_relaxed); // single writer
            return;
        }
    }
    shared.fetch_add(1, std::memory_order_relaxed);
}
u64 PtSum(std::atomic<u64> PtStats::*field) {
    u64 sum = 0;
    for (const PtStats& p : pt_stats) {
        sum += (p.*field).load(std::memory_order_relaxed);
    }
    return sum;
}
void CountPeekSkip() {
    Count(&PtStats::peek_skips, c_peek_skips);
}
// ---- The workers' gate (/test_delay?job_gate=1, TLG_JOB_GATE=1 at start; off; Linux) ----
// The game posts a job and signals the workers' semaphore (+ 0x1a8), always. A worker that ends a job takes the next one from the rings without taking a token from the semaphore,
// so tokens pile up and every worker without work runs through all rings again until they are used up: 768 empty rounds a lap for 757 jobs. Here a job wakes a worker only if one
// sleeps: each has a word of its own, and the poster picks the one whose core nobody of us runs on, the last one to fall asleep first (warm caches, the core not yet in deep
// sleep). No wake-up is lost: a worker says that it sleeps, then looks at the rings once more; a poster puts the job on the ring, then looks who sleeps (full barriers between).
std::atomic<bool> job_gate{[] { const char* e = std::getenv("TLG_JOB_GATE"); return e != nullptr && e[0] == '1'; }()};
struct alignas(64) Seat {
    std::atomic<u32> word{0};
    std::atomic<s32> cpu{-1};
    std::atomic<u64> since{0};
};
std::array<Seat, 32> seats;
std::atomic<u32> seats_given{0};
alignas(64) std::atomic<u32> gate_idle{0};                 ///< a bit for each worker asleep in its seat
alignas(64) std::array<std::atomic<s32>, 64> cpu_ours{};   ///< our workers awake on this core (as of their last look)
std::atomic<s32> sema_sleepers{0};                         ///< workers asleep on the game's semaphore (the other way, or the switch was off when they went)
std::atomic<u64> c_gate_parked{0}, c_gate_wakes{0}, c_gate_free{0}, c_gate_nobody{0}, c_gate_sleeps{0}, c_gate_spared{0}, c_gate_nets{0};
thread_local s32 t_cpu = -1;
bool GateOn() {
#ifdef __linux__
    return job_gate.load(std::memory_order_relaxed);
#else
    return false;
#endif
}
/// This thread is awake on the core it runs on now, or goes to sleep
void GateHere(bool awake) {
#ifdef __linux__
    const s32 now = awake ? sched_getcpu() & 63 : -1;
    if (now == t_cpu) {
        return;
    }
    if (t_cpu >= 0) {
        cpu_ours[t_cpu].fetch_sub(1, std::memory_order_relaxed);
    }
    if (now >= 0) {
        cpu_ours[now].fetch_add(1, std::memory_order_relaxed);
    }
    t_cpu = now;
#else
    (void)awake;
#endif
}
/// Up to `n` sleeping workers woken
void GateWake(u32 n) {
#ifdef __linux__
    std::atomic_thread_fence(std::memory_order_seq_cst);
    while (n != 0) {
        const u32 idle = gate_idle.load(std::memory_order_seq_cst);
        if (idle == 0) {
            c_gate_nobody.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        u32 best = 0;
        u64 most = 0;
        for (u32 m = idle; m != 0; m &= m - 1) {
            const u32 i = static_cast<u32>(std::countr_zero(m));
            const s32 c = seats[i].cpu.load(std::memory_order_relaxed);
            const u64 score = (seats[i].since.load(std::memory_order_relaxed) >> 1) | (c >= 0 && cpu_ours[c].load(std::memory_order_relaxed) == 0 ? 1ull << 63 : 0);
            if (score >= most) {
                best = i, most = score;
            }
        }
        const u32 bit = 1u << best;
        if ((gate_idle.fetch_and(~bit, std::memory_order_seq_cst) & bit) == 0) {
            continue; // (somebody else took it, or it woke by itself)
        }
        seats[best].word.store(1, std::memory_order_release);
        syscall(SYS_futex, &seats[best].word, FUTEX_WAKE_PRIVATE, 1, nullptr, nullptr, 0);
        c_gate_wakes.fetch_add(1, std::memory_order_relaxed);
        c_gate_free.fetch_add(most >> 63, std::memory_order_relaxed);
        --n;
    }
#else
    (void)n;
#endif
}
/// Asleep in seat `i` for `most_us` at most, unless `work()` finds something once the sleep is announced. False: did not sleep
template <class F, class G>
bool GateSleep(u32 i, u32 most_us, F&& work, G&& going) {
#ifdef __linux__
    Seat& s = seats[i];
    const u32 bit = 1u << i;
    s.word.store(0, std::memory_order_relaxed);
    s.cpu.store(t_cpu, std::memory_order_relaxed);
    s.since.store(__rdtsc(), std::memory_order_relaxed);
    gate_idle.fetch_or(bit, std::memory_order_seq_cst);
    std::atomic_thread_fence(std::memory_order_seq_cst);
    const auto chosen = [&] { // somebody took our bit: the word is set or about to be
        while (s.word.load(std::memory_order_acquire) == 0) {
            _mm_pause();
        }
    };
    if (work()) {
        if ((gate_idle.fetch_and(~bit, std::memory_order_seq_cst) & bit) == 0) {
            chosen();
        }
        c_gate_spared.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    GateHere(false);
    going();
    const timespec limit{static_cast<time_t>(most_us / 1000000), static_cast<long>(most_us % 1000000) * 1000};
    syscall(SYS_futex, &s.word, FUTEX_WAIT_PRIVATE, 0, &limit, nullptr, 0);
    if ((gate_idle.fetch_and(~bit, std::memory_order_seq_cst) & bit) == 0) {
        chosen();
    } else {
        c_gate_nets.fetch_add(1, std::memory_order_relaxed);
    }
    GateHere(true);
    c_gate_sleeps.fetch_add(1, std::memory_order_relaxed);
    return true;
#else
    (void)i, (void)most_us, (void)work, (void)going;
    return false;
#endif
}
/// One of the job system's job rings: entries at + 0, size (a power of two) + 8, read + 0xc, write + 0x10, spin lock + 0x14.
struct Ring {
    u64 base;
    std::atomic_ref<u32> Lock() const {
        return std::atomic_ref<u32>(*reinterpret_cast<u32*>(base + 0x14));
    }
    void Acquire(u64 tcb) const {
        u32 tries = 0;
        for (u32 free = 0; !Lock().compare_exchange_strong(free, 1); free = 0) {
            if (GateOn()) { // (held for a few instructions: a short pause, not a timer)
                if (++tries % 256 == 0) {
                    std::this_thread::yield();
                } else {
                    _mm_pause();
                }
                continue;
            }
            Nap(tcb, 100000, 1);
        }
    }
    void ReleaseLock() const {
        u32 held = 1;
        Lock().compare_exchange_strong(held, 0);
    }
    bool Pop(u64 tcb, u64& job) const {
        if ((RingPeek() || GateOn()) && std::atomic_ref<u32>(*reinterpret_cast<u32*>(base + 0xc)).load(std::memory_order_acquire) ==
                              std::atomic_ref<u32>(*reinterpret_cast<u32*>(base + 0x10)).load(std::memory_order_acquire)) {
            CountPeekSkip();
            return false; // empty at this read: the locked check would have found it empty too unless a push landed in between (the same race as before)
        }
        Acquire(tcb);
        const u32 read = R<u32>(base + 0xc);
        const bool got = read != R<u32>(base + 0x10);
        if (got) {
            W<u32>(base + 0xc, read + 1);
            job = R<u64>(R<u64>(base) + 8ull * static_cast<s32>((R<u32>(base + 8) - 1) & read));
        }
        ReleaseLock();
        return got;
    }
    /// A job of this ring (the parked ones) whose sync word lets it run. A racy read: a hint only
    [[nodiscard]] static bool MayRun(u64 job) {
        const u64 sync = job != 0 ? R<u64>(job + 0x18) : 0;
        return job != 0 && (sync == 0 || (sync > 0xffff && (R<u32>(sync) & R<u32>(job + 0x20)) == 0));
    }
    /// Whether anything is on it (no lock)
    [[nodiscard]] bool Any() const {
        return std::atomic_ref<u32>(*reinterpret_cast<u32*>(base + 0xc)).load(std::memory_order_acquire) != std::atomic_ref<u32>(*reinterpret_cast<u32*>(base + 0x10)).load(std::memory_order_acquire);
    }
    /// How many of the parked jobs may run, up to `most` (no lock)
    [[nodiscard]] u32 Ready(u32 most) const {
        const u32 read = R<u32>(base + 0xc), write = R<u32>(base + 0x10), size = R<u32>(base + 8);
        if (write - read > size) {
            return 0; // (torn)
        }
        const u64 at = R<u64>(base);
        u32 n = 0;
        for (u32 i = read; i != write && n < most; ++i) {
            n += MayRun(R<u64>(at + 8ull * ((size - 1) & i)));
        }
        return n;
    }
    /// Whether every parked job is one the workers are told of (under the ring's lock)
    template <class F>
    [[nodiscard]] bool All(u64 tcb, F&& told) const {
        Acquire(tcb);
        const u32 write = R<u32>(base + 0x10), size = R<u32>(base + 8);
        const u64 at = R<u64>(base);
        bool all = true;
        for (u32 i = R<u32>(base + 0xc); i != write && all; ++i) {
            all = told(R<u64>(at + 8ull * ((size - 1) & i)));
        }
        ReleaseLock();
        return all;
    }
    /// The first job that may run leaves the ring; the front one takes its place (the order of parked jobs means nothing: they are put back at the end again and again)
    bool PopReady(u64 tcb, u64& job) const {
        if (Ready(1) == 0) {
            return false;
        }
        Acquire(tcb);
        const u32 read = R<u32>(base + 0xc), write = R<u32>(base + 0x10), size = R<u32>(base + 8);
        const u64 at = R<u64>(base);
        bool got = false;
        for (u32 i = read; i != write && !got; ++i) {
            const u64 place = at + 8ull * ((size - 1) & i), found = R<u64>(place);
            if (MayRun(found)) {
                W<u64>(place, R<u64>(at + 8ull * ((size - 1) & read)));
                W<u32>(base + 0xc, read + 1);
                job = found, got = true;
            }
        }
        ReleaseLock();
        return got;
    }
};
/// /test_delay?job_pick=1 (TLG_JOB_PICK=1 at start; off): a worker takes the parked job that may run, not one after the other with a wait between two looks; and the
/// watcher that leaves wakes as many sleepers as there are such jobs and one to watch, not all of them
const bool default_job_pick = [] { const char* e = std::getenv("TLG_JOB_PICK"); return e != nullptr && e[0] == '1'; }();
std::atomic<bool> job_pick{default_job_pick};
std::atomic<u64> c_picked{0}, c_wakes_spared{0};
/// /test_delay?job_told=1 (TLG_JOB_TOLD=1 at start; off): the worker that watches the parked jobs sleeps on the job semaphore instead of looking every 50 us, as long as all
/// of them are character animation jobs that wait for their extension's lock + 0x8c. DelayPrepareTick opens those locks and then tells the workers (JobLocksOpened). No
/// wake-up is lost: a worker parks its job, then looks at the lock; the task opens the lock, then looks at the parked jobs (both with a full barrier between). ToldNetUs is
/// a net under that; told_net counts how often it found a job that nobody had told of
const bool default_job_told = [] { const char* e = std::getenv("TLG_JOB_TOLD"); return e != nullptr && e[0] == '1'; }();
std::atomic<bool> job_told{default_job_told};
std::atomic<bool> g_watch_asleep{false};
std::atomic<u64> c_told_sleeps{0}, c_told_net{0}, c_told_opened{0}, c_told_wakes{0}, c_told_other{0}, c_watch_looks{0};
constexpr u32 ToldNetUs = 2000;
/// A character animation job (callback 0x01caa310, its extension + 0x40) that waits for the lock DelayPrepareTick opens
bool IsTold(u64 job) {
    return job != 0 && R<u64>(job + 8) == Global(0x01caa310) && R<u64>(job + 0x18) == R<u64>(job + 0x40) + 0x8c;
}
} // namespace

u64 MainFrameCount() {
    return main_frames.load(std::memory_order_relaxed);
}

void SetJobSleep(bool enabled, bool reset) {
    job_sleep.store(reset ? default_job_sleep : enabled);
}
void SetJobPick(bool enabled) {
    job_pick.store(enabled);
}
void SetJobTold(bool enabled) {
    job_told.store(enabled);
}
u64 PS4_SYSV_ABI JobLocksOpened(GuestHooks::MidContext*) {
    const u64 system = R<u64>(Global(JobSystem));
    if (GateOn() && system != 0) {
        std::atomic_thread_fence(std::memory_order_seq_cst);
        c_told_opened.fetch_add(1, std::memory_order_relaxed);
        GateWake(Ring{system + 0x190}.Ready(7));
        return 0;
    }
    if (!job_told.load(std::memory_order_relaxed) || system == 0) {
        return 0;
    }
    c_told_opened.fetch_add(1, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_seq_cst); // the locks are open before the parked jobs are looked at
    const s32 asleep = g_blocked_sleepers.load(std::memory_order_seq_cst) + (g_watch_asleep.load(std::memory_order_seq_cst) ? 1 : 0);
    if (const s32 wake = std::min(static_cast<s32>(Ring{system + 0x190}.Ready(8)), asleep); wake > 0) {
        CallG(SignalSema, R<u64>(system + 0x1a8), static_cast<u64>(wake));
        c_told_wakes.fetch_add(static_cast<u64>(wake), std::memory_order_relaxed);
    }
    return 0;
}
void SetRingPeek(bool enabled) {
    ring_peek.store(enabled);
}
void SetNapYield(bool enabled) {
    nap_yield.store(enabled);
}
void SetStatsPerThread(bool enabled) {
    stats_pt.store(enabled);
}
void SetQueryWake(bool enabled, bool reset) {
    query_wake.store(reset ? default_query_wake : enabled);
}

void NotifyQueryLabel(u64 address) {
    if (GateOn() && address != 0) { // the physics answer is there: the job that reads it is parked on this word
        GateWake(1);
    }
    if (!query_wake || !address || WakeState().address.load() != address) {
        return;
    }
    auto& w = WakeState();
    {
        std::lock_guard lock{w.mutex};
        ++w.epoch;
    }
    w.changed.notify_all();
}

u64 PS4_SYSV_ABI TaskGraphRun(u64 manager, u64 flag_a, u64 flag_b, u64, u64, u64, u64, u64) {
    if (LegacyOn()) {
        return 0;
    }
    const u32 a = static_cast<u32>(flag_a), b = static_cast<u32>(flag_b);
    const u32 nodes = R<u32>(manager + 0x30);
    for (u32 i = 0; i < nodes; ++i) {
        const u64 node = R<u64>(R<u64>(manager + 0x28) + 8ull * static_cast<s32>(i));
        W<u32>(node + 0x80, 0);
        if (b == 0) {
            W<u32>(node + 0x24, 0);
        }
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Global(NodeAnnounce))(manager, node);
    }
    u32 all_ok = 1;
    for (;;) {
        u64 node = R<u64>(manager + 0x68);
        while (node == 0 && R<u64>(manager + 0x58) != 0) { // nothing ready, nodes still waiting: the manager polls
            CallSlot(manager, 0x78);
            graph_polls.fetch_add(1, std::memory_order_relaxed);
            node = R<u64>(manager + 0x68);
        }
        if (node == 0) {
            break;
        }
        W<u64>(manager + 0x68, R<u64>(node + 0x90));
        W<u64>(node + 0x90, 0);
        if (R<u64>(manager + 0x68) == 0) {
            W<u64>(manager + 0x70, 0);
        }
        Call1(NodeStart, node);
        if (R<u32>(node + 0x24) == 0) {
            const u32 ran = static_cast<u32>(reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u32, u32)>(Virtual(node, 0x30))(node, a, b)) != 0 ? 1u : 0u;
            all_ok &= ran;
            W<u32>(node + 0x24, ran);
            graph_ran.fetch_add(1, std::memory_order_relaxed);
            if (ran == 0) {
                graph_failed.fetch_add(1, std::memory_order_relaxed);
            }
        }
        W<u64>(GuestTcb() - 0x18, 0); // no current task on this thread
        W<u32>(node + 0x80, 4);
        Call1(NodeRelease, node + 0x58);
        if ((R<u8>(node + 0x84) & 6) == 0) {
            if (const u64 tail = R<u64>(manager + 0x80); tail != 0) {
                W<u64>(tail + 0x90, node);
            } else {
                W<u64>(manager + 0x78, node);
            }
            W<u64>(manager + 0x80, node);
            W<u64>(node + 0x90, 0);
        }
        graph_nodes.fetch_add(1, std::memory_order_relaxed);
    }
    while (R<u64>(manager + 0x78) != 0) { // the done list drained
        CallSlot(manager, 0x80);
    }
    Call1(GraphFinish, manager);
    graph_runs.fetch_add(1, std::memory_order_relaxed);
    return (1ull << 63) | all_ok;
}

// ---- The one that finishes goes on (/test_delay?graph_chain=1, TLG_GRAPH_CHAIN=1 at start; off) ----
// The game's graph run (0x01e4a040) hands out its tasks on the main thread alone: a worker that ends a task wakes the main thread, which looks for the tasks behind it and wakes a
// worker for each. Two sleeps, two wake-ups and two searches for a free core between two tasks that follow each other. Here the worker that ends a task looks itself, under a short
// lock, runs the first task that may go now and posts the others as before. What a task waits for, and when it counts as finished, is the game's own test. The main thread
// sleeps until nothing is waiting any more; then the game's code goes on as ever (the sweep of the done list).
namespace {
std::atomic<u32> graph_chain{[] { const char* e = std::getenv("TLG_GRAPH_CHAIN"); return e != nullptr ? static_cast<u32>(std::strtoul(e, nullptr, 10)) : 0u; }()}; ///< 1 tasks, 2 follow-up jobs
std::atomic<u32> job_workers{99}; ///< /test_delay?job_workers=N (test): only the first N workers take jobs
std::atomic<u64> chain_manager{0};            ///< the job system whose graph runs in ChainLoop now (0: none, everybody does as before)
std::atomic<u32> chain_lock{0}, chain_work{0}; ///< the lists' lock; raised by everybody who has news, so that the holder looks again
std::atomic<u64> c_chain_runs{0}, c_chain_looks{0}, c_chain_taken{0}, c_chain_posted{0}, c_chain_busy{0}, c_chain_net{0}, c_chain_left{0}, c_chain_sleeps{0};
thread_local bool t_keep = false; ///< a job set free now is the one this worker goes on with
thread_local u64 t_kept = 0;
std::atomic<u64> c_chain_kept{0};
thread_local bool t_node_over = false; ///< the job that ran last on this thread was the last one its task waited for

/// The game's own test (0x01e4b060): a task that still hands out its body (state 3) holds one count itself
bool NodeOver(u64 node) {
    const s32 pending = std::atomic_ref<s32>(*reinterpret_cast<s32*>(node + 0x78)).load(std::memory_order_acquire);
    return std::atomic_ref<u32>(*reinterpret_cast<u32*>(node + 0x80)).load(std::memory_order_acquire) == 3 ? pending == 1 : pending == 0;
}
/// Every waiting task whose inputs are finished goes to the end of the ready list, in the waiting list's order. Under the lock
void ChainPoll(u64 m) {
    u64 before = 0;
    for (u64 node = R<u64>(m + 0x58); node != 0;) {
        const u64 after = R<u64>(node + 0x90), inputs = R<u64>(node + 0x40);
        const u32 count = R<u32>(node + 0x48);
        bool ok = true;
        for (u32 i = 0; ok && i < count; ++i) {
            ok = NodeOver(R<u64>(inputs + 8ull * i));
        }
        if (!ok) {
            before = node;
            node = after;
            continue;
        }
        W<u64>(before == 0 ? m + 0x58 : before + 0x90, after);
        if (R<u64>(m + 0x60) == node) {
            W<u64>(m + 0x60, before);
        }
        W<u64>(node + 0x90, 0);
        if (const u64 tail = R<u64>(m + 0x70); tail == 0) {
            W<u64>(m + 0x68, node);
        } else {
            W<u64>(tail + 0x90, node);
        }
        W<u64>(m + 0x70, node);
        node = after;
    }
}
/// The front ready task handed out as the game does it (0x01e4a3b0 to 0x01e4a50f; its name for a profiler is not printed). `take`: its job is returned, not posted. Under the lock
u64 ChainDispatch(u64 m, u64 node, u64 tcb, bool take) {
    constexpr u64 NodeBody = 0x01e4a840, NewJob = 0x01e462c0, BodyRecord = 0x026d7090;
    W<u64>(m + 0x68, R<u64>(node + 0x90));
    W<u64>(node + 0x90, 0);
    if (R<u64>(m + 0x68) == 0) {
        W<u64>(m + 0x70, 0);
    }
    const u64 current = R<u64>(tcb - 0x18);
    Call1(NodeStart, node); // (state 3, this thread's current task)
    struct {
        u64 callback;
        u32 kind, pad0;
        u64 signal, sync;
        u32 mask, pad1;
    } const what{Global(NodeBody), (R<u32>(node + 0x84) & 0x20) * 2 + 0x10, 0, 0, R<u64>(node + 0x88), 0xffffffffu, 0};
    const u64 job = CallG(NewJob, reinterpret_cast<u64>(&what));
    W<u64>(job + 0x30, Global(BodyRecord));
    const u64 signal = R<u64>(job + 0x10);
    W<u64>(job + 0x38, signal != 0 ? (u64{R<u32>(signal + 0x1c)} << 32) | R<u32>(signal + 0x20) : 0);
    u64 mine = 0;
    if (std::atomic_ref<u32>(*reinterpret_cast<u32*>(job + 0x28)).fetch_sub(1) == 1) {
        const u64 system = R<u64>(Global(JobSystem));
        if ((R<u8>(system + 0x100) & 1) != 0) {
            CallG(RunJob, system, job, u64{0xffffffffu});
        } else if (take) {
            mine = job;
            c_chain_taken.fetch_add(1, std::memory_order_relaxed);
        } else {
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Virtual(system, 0x70))(system, job);
            c_chain_posted.fetch_add(1, std::memory_order_relaxed);
        }
    }
    W<u64>(tcb - 0x18, current);
    W<u32>(node + 0x80, 4);
    Call1(NodeRelease, node + 0x58);
    if ((R<u8>(node + 0x84) & 6) == 0) {
        if (const u64 tail = R<u64>(m + 0x80); tail != 0) {
            W<u64>(tail + 0x90, node);
        } else {
            W<u64>(m + 0x78, node);
        }
        W<u64>(m + 0x80, node);
        W<u64>(node + 0x90, 0);
    }
    return mine;
}
/// Somebody has news (a task is over, a run begins): everything that may go now is handed out. Returns the job a worker goes on with itself (0: none)
u64 ChainAdvance(u64 tcb, bool take, bool worker = true) {
    u64 mine = 0;
    bool tell = false;
    chain_work.fetch_add(1);
    for (;;) {
        u32 open = 0;
        if (!chain_lock.compare_exchange_strong(open, 1)) { // the one at it looks again before it leaves
            c_chain_busy.fetch_add(1, std::memory_order_relaxed);
            break;
        }
        const u32 seen = chain_work.load();
        if (const u64 m = chain_manager.load(); m != 0) {
            c_chain_looks.fetch_add(1, std::memory_order_relaxed);
            for (;;) {
                ChainPoll(m);
                const u64 node = R<u64>(m + 0x68);
                if (node == 0) {
                    break;
                }
                if (worker && (R<u8>(node + 0x84) & 2) != 0 && R<s32>(node + 0x78) > 1) { // its jobs of the run before still go: the game waits for them here, on the main thread
                    c_chain_left.fetch_add(1, std::memory_order_relaxed);
                    tell = true;
                    break;
                }
                if (const u64 job = ChainDispatch(m, node, tcb, take && mine == 0); job != 0) {
                    mine = job;
                }
            }
            tell = tell || (R<u64>(m + 0x58) == 0 && R<u64>(m + 0x68) == 0);
        }
        chain_lock.store(0);
        if (chain_work.load() == seen) {
            break;
        }
    }
    if (tell && worker) {
        CallG(SignalSema, R<u64>(R<u64>(Global(JobSystem)) + 0x1b0), u64{1});
    }
    return mine;
}
} // namespace
void SetGraphChain(u32 bits) {
    graph_chain.store(bits);
}
void SetJobWorkers(u32 n) {
    job_workers.store(std::max(n, 2u));
}
/// The game posts a job (0x01e4ac30): the first one that the end of a worker's job sets free stays with that worker: no ring, nobody woken. True: kept
bool KeepJob(u64 job) {
    if (!t_keep || t_kept != 0) {
        return false;
    }
    t_kept = job;
    c_chain_kept.fetch_add(1, std::memory_order_relaxed);
    return true;
}
/// 0x01e4ac30 (job system, job) with the gate on: the job on its ring (kind bit 0x10: + 0x160, 0x20: + 0x178, else + 0x148), one sleeper woken. False: the game's own runs
bool PostJob(u64 system, u64 job) {
    if (!GateOn() || system != R<u64>(Global(JobSystem))) {
        return false;
    }
    const Ring parked{system + 0x190};
    const bool park = (IsTold(job) || R<u64>(job + 8) == Global(CollectCallback)) && !Ring::MayRun(job); // locked, and whoever unlocks it tells us: aside at once, not by way of a worker
    const u32 kind = R<u32>(job + 0x24);
    const Ring ring = park ? parked : Ring{system + ((kind & 0x10) != 0 ? 0x160 : (kind & 0x20) != 0 ? 0x178 : 0x148)};
    ring.Acquire(GuestTcb());
    const u32 write = R<u32>(ring.base + 0x10), size = R<u32>(ring.base + 8);
    const bool room = static_cast<s32>(write - R<u32>(ring.base + 0xc)) < static_cast<s32>(size);
    if (room) {
        W<u64>(R<u64>(ring.base) + 8ull * static_cast<s32>((size - 1) & write), job);
        std::atomic_ref<u32>(*reinterpret_cast<u32*>(ring.base + 0x10)).store(write + 1, std::memory_order_release);
    }
    ring.ReleaseLock();
    if (!room) {
        return false;
    }
    if (park) {
        c_gate_parked.fetch_add(1, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_seq_cst);
        if (!Ring::MayRun(job)) {
            return true;
        }
    }
    if (const s32 old = sema_sleepers.load(std::memory_order_seq_cst); old > 0) {
        CallG(SignalSema, R<u64>(system + 0x1a8), u64{1});
    }
    GateWake(1);
    return true;
}
void SetJobGate(bool enabled) {
    job_gate.store(enabled);
}
/// In the game's loop over the ready tasks, where none is ready any more (0x01e4a385, r15 = the job system)
u64 PS4_SYSV_ABI ChainLoop(GuestHooks::MidContext* c) {
    const u64 m = c->r15, system = R<u64>(Global(JobSystem));
    if (LegacyOn() || (graph_chain.load(std::memory_order_relaxed) & 1) == 0 || m != system || R<u64>(m + 0x58) == 0) {
        return 0;
    }
    u64 none = 0;
    if (!chain_manager.compare_exchange_strong(none, m)) {
        return 0;
    }
    c_chain_runs.fetch_add(1, std::memory_order_relaxed);
    const u64 tcb = GuestTcb();
    for (;;) {
        ChainAdvance(tcb, false, false);
        bool over = false;
        for (u32 open = 0; !chain_lock.compare_exchange_strong(open, 1); open = 0) {
            _mm_pause();
        }
        if (R<u64>(m + 0x58) == 0 && R<u64>(m + 0x68) == 0) {
            chain_manager.store(0);
            over = true;
        }
        chain_lock.store(0);
        if (over) {
            break;
        }
        c_chain_sleeps.fetch_add(1, std::memory_order_relaxed);
        u32 timeout = 1000; // (a net: something that ends a task without a worker's job)
        if (static_cast<s32>(CallG(WaitSema, R<u64>(system + 0x1b0), u64{1}, reinterpret_cast<u64>(&timeout))) != 0) {
            c_chain_net.fetch_add(1, std::memory_order_relaxed);
        }
    }
    return 0; // nothing waits and nothing is ready: the game's loop ends at once
}

std::atomic<u32> watch_us{50}; ///< /test_delay?watch_us=N
/// 50 us off the core. Linux adds a thread's timer slack (50 us unless set) to each sleep: 1 us for the thread that watches
void WatcherNap() {
#ifdef __linux__
    thread_local const bool sharp = prctl(PR_SET_TIMERSLACK, 1000ul, 0ul, 0ul, 0ul) == 0;
    (void)sharp;
#endif
    std::this_thread::sleep_for(std::chrono::microseconds(watch_us.load(std::memory_order_relaxed)));
}
void SetWatchUs(u32 us) {
    watch_us.store(std::clamp(us, 1u, 1000u));
}

u64 PS4_SYSV_ABI WorkerMain(u64 start, u64, u64, u64, u64, u64, u64, u64) {
    if (LegacyOn()) {
        return 0;
    }
    const u64 tcb = GuestTcb();
    CallG(CreateEqueue, tcb - 0x28, Global(SleepQueueName));
    u64 system;
    while ((system = R<u64>(Global(JobSystem))) == 0) { // the job system not made yet
        Nap(tcb, 1000000, 1000);
    }
    CallG(WaitSema, R<u64>(system + 0x1a8), u64{1}, u64{0});
    W<u64>(tcb - 0x40, R<u64>(Global(ThreadOwner)));
    const s32 kind = R<s32>(start + 8);
    W<s32>(tcb - 0x20, kind);
    CallG(Srand, u64{static_cast<u32>(start) * 0x3f1u});
    if (const u64 on_start = R<u64>(system + 0xf0); on_start != 0) {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(on_start)(CallG(PthreadSelf), static_cast<u64>(static_cast<s64>(kind)));
    }
    std::atomic_ref<s32> awake(*reinterpret_cast<s32*>(system + 0x110));
    awake.fetch_add(1);
    worker_threads.fetch_add(1, std::memory_order_relaxed);
    const u32 seat = seats_given.fetch_add(1) & 31;
    bool look_often = false; // job_gate: this worker parked a job that nobody tells of
    const Ring main_ring{system + 0x160}, second{system + 0x148}, third{system + 0x178}, blocked{system + 0x190};
    const bool trace_queries = QueryTrace::On();
    u64 retry_start = 0, retries = 0, epoch = 0;
    bool parked_collect = false;
    // Charge contiguous retry runs, including empty scans. End the span
    // before running any job or sleeping on the ordinary idle semaphore.
    const auto finish_retries = [&] {
        if (retries) {
            const u64 end = WorkerCpuNs();
            if (retry_start && end >= retry_start) {
                collect_cpu_ns.fetch_add(end - retry_start, std::memory_order_relaxed);
            }
            collect_retries.fetch_add(retries, std::memory_order_relaxed);
            retries = 0;
        }
    };
    bool take_blocked = true;
    bool watching = false; // this worker is the blocked-job watcher
    const auto blocked_left = [&] { return static_cast<s32>(R<u32>(blocked.base + 0x10) - R<u32>(blocked.base + 0xc)); }; // a racy read: a hint only
    const auto leave_watch = [&] {
        if (!watching) {
            return;
        }
        watching = false;
        g_blocked_watch.store(false, std::memory_order_seq_cst);
        if (const s32 left = blocked_left(); left > 0) { // parked jobs remain: wake sleepers (one of them takes the watch)
            s32 wake = std::min(left, g_blocked_sleepers.load(std::memory_order_seq_cst));
            if (job_pick.load(std::memory_order_relaxed)) {
                const s32 enough = static_cast<s32>(blocked.Ready(6)) + 1;
                c_wakes_spared.fetch_add(static_cast<u64>(std::max(0, wake - enough)), std::memory_order_relaxed);
                wake = std::min(wake, enough);
            }
            if (GateOn()) {
                GateWake(blocked.Ready(6) + 1);
            } else if (wake > 0) {
                CallG(SignalSema, R<u64>(system + 0x1a8), static_cast<u64>(wake));
                c_watch_wakes.fetch_add(static_cast<u64>(wake), std::memory_order_relaxed);
            }
        }
    };
    // The main thread sleeps on system + 0x1b0 while a worker is awake (+ 0x110) and no task is ready. The game wakes it each time a worker goes idle. Cheap bit 4: only the last
    // one awake does; what the main thread waits for, a task's pending count at 1 or 0, changes on a worker in JobRun alone, which tells it (a lost wake-up cannot last: with
    // nobody awake it does not sleep)
    const auto idle_told = [&](bool last) {
        if (last || !render::cheap::On(16)) {
            CallG(SignalSema, R<u64>(system + 0x1b0), u64{1});
            render::cheap::idle_signals.fetch_add(1, std::memory_order_relaxed);
        } else {
            render::cheap::idle_quiet.fetch_add(1, std::memory_order_relaxed);
        }
    };
    const auto collect_told = [](u64 job) { return R<u64>(job + 8) == Global(CollectCallback); }; // (NotifyQueryLabel)
    t_jt_worker = true;
    u64 jt_mark = 0;
    u64 next = 0; // graph_chain: the job this worker goes on with, on no ring
    for (;;) {
        const bool jt = Core::TestDelay::JobTimesOn();
        if (jt) {
            const u64 now = JtNow();
            if (jt_mark != 0) {
                jt_loop_ns.fetch_add(now - jt_mark, std::memory_order_relaxed);
            }
            jt_mark = now;
        } else {
            jt_mark = 0;
        }
        if (kind == 7) { // a sync point with the holder of the app's recursive lock (app + 0x100: mutex + 0x170, owner + 0x178, depth + 0x180)
            const u64 lock = R<u64>(R<u64>(Global(App)) + 0x100);
            const u64 self = CallG(PthreadSelf);
            if (R<u64>(lock + 0x178) != self) {
                CallG(MutexLock, lock + 0x170);
                W<u64>(lock + 0x178, self);
            }
            W<s32>(lock + 0x180, R<s32>(lock + 0x180) + 1);
            W<u32>(lock + 0x188, 1);
            const u64 again = R<u64>(R<u64>(Global(App)) + 0x100);
            W<u32>(again + 0x188, 0);
            W<s32>(again + 0x180, R<s32>(again + 0x180) - 1);
            if (R<s32>(again + 0x180) == 0) {
                W<u64>(again + 0x178, 0);
                CallG(MutexUnlock, again + 0x170);
            }
        } else if (kind == 1) {
            const u64 object = R<u64>(R<u64>(Global(App)) + 0x48);
            // C8 JS leaves (TLG_C8_JS_LEAVES=1): the device's WaitRender (virtual + 0x48 = 0x01c4efb0) returns at once under its default skip hook
            // (WaitRenderChain: a jump to its lone `ret`, nothing else): once that skip has been seen, the call is left out (the census row 01c4efb0)
            const u64 wait = Virtual(object, 0x48);
            if (Core::NativeDraw::JsLeavesMode() == 1 && wait == Global(0x01c4efb0) && Core::NativeDraw::WaitRenderSkipSeen()) {
                Core::NativeDraw::NoteWaitRenderElided();
            } else {
                reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(wait)(object);
            }
        }
        const bool gate = GateOn();
        if (gate) {
            GateHere(true);
        }
        if (next == 0 && static_cast<u32>(kind) >= job_workers.load(std::memory_order_relaxed) && !watching) { // (test: this one stays away)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }
        u64 job = next;
        next = 0;
        bool got = job != 0 || (kind < 6 && main_ring.Pop(tcb, job));
        const bool pick = job_pick.load(std::memory_order_relaxed);
        if (!got && pick) {
            got = blocked.PopReady(tcb, job);
            c_picked.fetch_add(got, std::memory_order_relaxed);
            take_blocked = got || blocked_left() <= 0; // (parked jobs left, none may run: the watch, not the sleep of an idle worker)
            got = got || second.Pop(tcb, job) || third.Pop(tcb, job) || main_ring.Pop(tcb, job);
        } else if (!got) {
            got = (take_blocked && blocked.Pop(tcb, job)) || second.Pop(tcb, job) || third.Pop(tcb, job) || main_ring.Pop(tcb, job);
        }
        if (got) {
            const u64 sync = R<u64>(job + 0x18);
            const bool wake_enabled = query_wake.load(std::memory_order_relaxed);
            const bool collect = sync && (trace_queries || wake_enabled) && R<u64>(job + 8) == Global(CollectCallback);
            if (wake_enabled && collect) {
                auto& w = WakeState();
                w.address.store(sync);
                epoch = w.epoch.load();
            }
            if (!collect) {
                finish_retries();
            }
            if (sync != 0 && (R<u32>(sync) & R<u32>(job + 0x20)) != 0) { // still waiting on its sync word: parked on the blocked ring
                parked_collect = wake_enabled && collect;
                if (trace_queries && collect && retries++ == 0) {
                    retry_start = WorkerCpuNs();
                }
                blocked.Acquire(tcb);
                const u32 write = R<u32>(blocked.base + 0x10), size = R<u32>(blocked.base + 8);
                if (static_cast<s32>(write - R<u32>(blocked.base + 0xc)) < static_cast<s32>(size)) {
                    W<u32>(blocked.base + 0x10, write + 1);
                    W<u64>(R<u64>(blocked.base) + 8ull * static_cast<s32>((size - 1) & write), job);
                }
                blocked.ReleaseLock();
                if (gate) {
                    look_often = !IsTold(job) && !collect_told(job);
                    if (Ring::MayRun(job)) { // it opened while it was parked
                        GateWake(1);
                    }
                } else if (g_watch_asleep.load(std::memory_order_seq_cst) && !IsTold(job)) { // a job nobody tells of: the watcher has to look again
                    CallG(SignalSema, R<u64>(system + 0x1a8), static_cast<u64>(g_blocked_sleepers.load(std::memory_order_seq_cst) + 1));
                    c_told_other.fetch_add(1, std::memory_order_relaxed);
                } else if (job_told.load(std::memory_order_relaxed) && Ring::MayRun(job)) { // its lock opened while it was parked: told by nobody else
                    CallG(SignalSema, R<u64>(system + 0x1a8), u64{1});
                }
                take_blocked = false;
                Count(&PtStats::blocked, worker_blocked);
                if (jt) {
                    JtNote(R<u64>(job + 8), R<u64>(job + 0x30), 0, true);
                }
                continue;
            }
            finish_retries();
            if (trace_queries && collect) {
                QueryTrace::NoteCollectRun(job);
            }
            leave_watch();
            look_often = false;
            W<u64>(tcb - 0x40, 0);
            const u64 jt_cb = jt ? R<u64>(job + 8) : 0, jt_word = jt ? R<u64>(job + 0x30) : 0;
            const u64 j0 = jt ? JtNow() : 0;
            t_node_over = false;
            const bool told = static_cast<s32>(CallG(RunJob, system, job)) != 0;
            next = std::exchange(t_kept, u64{0});
            if (chain_manager.load(std::memory_order_acquire) != 0) {
                if (t_node_over) {
                    if (const u64 task = ChainAdvance(tcb, next == 0); task != 0) {
                        next = task;
                    }
                }
            } else if (told) {
                CallG(SignalSema, R<u64>(system + 0x1b0), u64{1});
            }
            if (jt) {
                const u64 dt = JtNow() - j0;
                jt_job_ns.fetch_add(dt, std::memory_order_relaxed);
                std::string task_name;
                if (const u64 run = NativeAi::TakeTaskRun(&task_name); run != 0) { // a task run by the scheduler's run step: keyed by the task's run function
                    {
                        std::scoped_lock lock{job_time_lock};
                        if (!task_name.empty()) {
                            job_task_names.try_emplace(run, task_name);
                        }
                    }
                    JtNote(jt_cb, run | (1ull << 62), dt, false);
                } else {
                    JtNote(jt_cb, jt_word, dt, false);
                }
            }
            Count(&PtStats::jobs, worker_jobs);
        } else if (gate) { // nothing to do: asleep in the seat. One worker looks after the parked jobs now and then; those who open them tell us
            finish_retries();
            const bool parked = blocked_left() > 0;
            if (!parked) {
                look_often = false;
            }
            if (watching && !parked) {
                watching = false;
                g_blocked_watch.store(false, std::memory_order_seq_cst);
            }
            u32 most = 100000;
            if (parked) {
                if (bool open = false; watching || g_blocked_watch.compare_exchange_strong(open, true, std::memory_order_acq_rel)) {
                    watching = true;
                    most = 1000;
                }
                if (look_often) {
                    most = watch_us.load(std::memory_order_relaxed);
                }
            }
            const u64 s0 = jt ? JtNow() : 0;
            const bool slept = GateSleep(seat, most, [&] { return main_ring.Any() || second.Any() || third.Any() || blocked.Ready(1) != 0; }, [&] { idle_told(awake.fetch_sub(1) == 1); });
            if (slept) {
                awake.fetch_add(1);
            }
            if (jt) {
                jt_sleep_ns.fetch_add(JtNow() - s0, std::memory_order_relaxed);
            }
            Count(&PtStats::idles, worker_idles);
        } else if (take_blocked) { // nothing to do: asleep until work is posted
            finish_retries();
            leave_watch();
            idle_told(awake.fetch_sub(1) == 1);
            const u64 s0 = jt ? JtNow() : 0;
            sema_sleepers.fetch_add(1);
            CallG(WaitSema, R<u64>(system + 0x1a8), u64{1}, u64{0});
            sema_sleepers.fetch_sub(1);
            if (jt) {
                jt_sleep_ns.fetch_add(JtNow() - s0, std::memory_order_relaxed);
            }
            awake.fetch_add(1);
            Count(&PtStats::idles, worker_idles);
        } else if (query_wake && parked_collect && blocked_left() == 1 && JobSpinLegacy()) {
            // A notification only prompts another normal ring scan. Bound the
            // wait for new work, cancellation, label reuse or alternate writers.
            auto& w = WakeState();
            std::unique_lock lock{w.mutex};
            ++collect_sleeps;
            if (w.changed.wait_for(lock, std::chrono::microseconds(200), [&] { return w.epoch.load() != epoch; })) {
                ++collect_woken;
            }
        } else if (!JobSpinLegacy()) { // this pass parked a job and found nothing else: only parked jobs are left
            bool free = false;
            if (watching || g_blocked_watch.compare_exchange_strong(free, true, std::memory_order_acq_rel)) {
                if (!watching) {
                    watching = true;
                    c_watch_takes.fetch_add(1, std::memory_order_relaxed);
                }
                bool told = false;
                if (pick && job_told.load(std::memory_order_relaxed)) {
                    g_watch_asleep.store(true, std::memory_order_seq_cst); // (before the last look: whoever parks or opens after it wakes us)
                    told = blocked.All(tcb, IsTold);
                    if (told && blocked.Ready(1) == 0) {
                        u32 timeout = ToldNetUs;
                        c_told_sleeps.fetch_add(1, std::memory_order_relaxed);
                        if (static_cast<s32>(CallG(WaitSema, R<u64>(system + 0x1a8), u64{1}, reinterpret_cast<u64>(&timeout))) != 0 && blocked.Ready(1) != 0) {
                            c_told_net.fetch_add(1, std::memory_order_relaxed);
                        }
                    }
                    g_watch_asleep.store(false, std::memory_order_seq_cst);
                }
                c_watch_looks.fetch_add(1, std::memory_order_relaxed);
                if (told) {
                    // (slept above, or a job may run: around again)
                } else if (render::WatcherNaps()) { // test, off: see render_core/empty_gpu.h
                    WatcherNap();
                } else {
                    for (int i = 0; i < 32; ++i) {
                        _mm_pause();
                    }
                }
            } else if (g_blocked_sleepers.fetch_add(1, std::memory_order_seq_cst), !g_blocked_watch.load(std::memory_order_seq_cst)) {
                g_blocked_sleepers.fetch_sub(1, std::memory_order_seq_cst); // the watcher left meanwhile: try again (never asleep with nobody watching)
            } else { // another worker watches: asleep as an idle worker until work is posted or the watcher wakes us (registered above, before the check)
                idle_told(awake.fetch_sub(1) == 1);
                const u64 s0 = jt ? JtNow() : 0;
                sema_sleepers.fetch_add(1);
                CallG(WaitSema, R<u64>(system + 0x1a8), u64{1}, u64{0});
                sema_sleepers.fetch_sub(1);
                if (jt) {
                    jt_sleep_ns.fetch_add(JtNow() - s0, std::memory_order_relaxed);
                }
                awake.fetch_add(1);
                g_blocked_sleepers.fetch_sub(1, std::memory_order_seq_cst);
                c_blocked_sleeps.fetch_add(1, std::memory_order_relaxed);
            }
        }
        take_blocked = true;
        if (R<u32>(system + 0x118) != 0) {
            break;
        }
    }
    leave_watch();
    awake.fetch_sub(1);
    if (const u64 on_exit = R<u64>(system + 0xf8); on_exit != 0) {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(on_exit)(CallG(PthreadSelf));
    }
    std::atomic_ref<s32>(*reinterpret_cast<s32*>(system + 0x114)).fetch_sub(1);
    CallG(DeleteEqueue, R<u64>(tcb - 0x28));
    worker_exits.fetch_add(1, std::memory_order_relaxed);
    return 1ull << 63; // the thread entry returns 0: the thread ends as after the engine's scePthreadExit(0)
}

namespace { void DropRef(u64 tcb, u64 object); }
/// 0x01e4b170 (the job system's virtual + 0x80; cheap bit 4): the done list (+ 0x78, tail + 0x80, next + 0x90) loses every task whose jobs all finished. The game's own then sleeps
/// once on + 0x1b0 even with the list empty, for a signal that need not come soon when workers do not signal for going idle: ours sleeps only while a task is left.
u64 PS4_SYSV_ABI GraphSweep(u64 manager, u64, u64, u64, u64, u64, u64, u64) {
    if (!render::cheap::On(16)) {
        return 0;
    }
    const u64 tcb = GuestTcb();
    u64 before = 0;
    for (u64 node = R<u64>(manager + 0x78); node != 0;) {
        const u64 next = R<u64>(node + 0x90);
        if (R<u32>(node + 8) != 0xdeadc0deu) { // (the game holds and drops a reference here: the last one frees the task)
            std::atomic_ref<u32>(*reinterpret_cast<u32*>(node + 8)).fetch_add(1);
            DropRef(tcb, node);
        }
        const s32 pending = std::atomic_ref<s32>(*reinterpret_cast<s32*>(node + 0x78)).load(std::memory_order_acquire);
        if (R<u32>(node + 0x80) == 3 ? pending == 1 : pending == 0) {
            W<u64>(before != 0 ? before + 0x90 : manager + 0x78, next);
            if (R<u64>(manager + 0x80) == node) {
                W<u64>(manager + 0x80, before);
            }
            W<u64>(node + 0x90, 0);
        } else {
            before = node;
        }
        node = next;
    }
    render::cheap::sweeps.fetch_add(1, std::memory_order_relaxed);
    if (R<u64>(manager + 0x78) != 0) {
        if (std::atomic_ref<s32>(*reinterpret_cast<s32*>(manager + 0x110)).load(std::memory_order_acquire) != 0) {
            render::cheap::sweep_waits.fetch_add(1, std::memory_order_relaxed);
            CallG(WaitSema, R<u64>(manager + 0x1b0), u64{1}, u64{0});
        } else {
            CallG(0x024bdb48); // (the yield)
        }
    }
    return 1ull << 63;
}
namespace {
/// A16c's loop body (shared by the mid hook in the engine's app run and our own app run, A16 rest): returns when the app quits.
void LoopBody(u64 app, u64 tcb) {
    constexpr u64 ObjectManager = 0x069ae948, CurrentFrame = 0x069a1608, FrameTriple = 0x069b1678;
    constexpr u64 ObjectsGather = 0x014f2e80, ObjectsUpdate = 0x0188d550, WorldStep = 0x01cd5a40, FrameEvents = 0x01d71f80, Log = 0x01d4cc10,
                  ReadTsc = 0x024bef68, Memmove = 0x024bf538;
    constexpr u64 DebugFrameFormat = 0x025927e1;
    using Fn1 = u64(PS4_SYSV_ABI*)(u64);
    // the object manager's recursive lock: mutex + 0x201028, owner thread + 0x201030, depth + 0x201038
    const auto lock_objects = [] {
        const u64 m = R<u64>(Global(ObjectManager));
        const u64 self = CallG(PthreadSelf);
        if (R<u64>(m + 0x201030) != self) {
            CallG(MutexLock, m + 0x201028);
            W<u64>(m + 0x201030, self);
        }
        W<s32>(m + 0x201038, R<s32>(m + 0x201038) + 1);
    };
    const auto unlock_objects = [] {
        const u64 m = R<u64>(Global(ObjectManager));
        W<s32>(m + 0x201038, R<s32>(m + 0x201038) - 1);
        if (R<s32>(m + 0x201038) == 0) {
            W<u64>(m + 0x201030, 0);
            CallG(MutexUnlock, m + 0x201028);
        }
    };
    const auto release_target = [](u64 target) { // a ring target in state 1 or 2: its fill reset, marked dirty
        if (target != 0 && R<u32>(target + 0x40) - 1u < 2u) {
            W<u32>(target + 0x48, 0);
            W<u8>(target + 0x80, R<u8>(target + 0x80) | 2);
        }
    };
    // runs while the app is not quitting (+ 0x1f8) or a restart is pending (+ 0x1c8)
    while (R<u32>(app + 0x1f8) == 0 || R<u32>(app + 0x1c8) != 0) {
        VkbVulkan::Reflex::SimStart(); // F2b G4b: Reflex's latency sleep, then the tick's id and SIMULATION_START (nothing unless Reflex runs)
        Core::TestDelay::NoteTick(); // decoupling stage 1: one simulation tick
        NativeRenderScene::SampleObjectListAtTick(Core::TestDelay::Twin()); // stage 2 census
        // objects: gathered, each marked for this frame (+ 0x16 bit 1), updated; the manager's "changed" flag cleared
        const u64 manager = R<u64>(Global(ObjectManager));
        W<u64>(tcb - 0x40, 0);
        const u64 list = manager + 0x201040;
        CallG(ObjectsGather, list);
        const s32 objects = R<s32>(manager + 0x201048);
        for (s32 i = 0; i < objects; ++i) {
            const u64 object = R<u64>(R<u64>(list) + 8ull * i);
            W<u16>(object + 0x16, R<u16>(object + 0x16) | 2);
        }
        CallG(ObjectsUpdate, list, u64{0});
        {
            u32 one = 1;
            std::atomic_ref<u32>(*reinterpret_cast<u32*>(manager + 0x201054)).compare_exchange_strong(one, 0);
        }
        // the world step under the object lock (a 2000 us budget unless app + 0x50 + 0x104 says unbounded)
        lock_objects();
        const u64 budget = R<u32>(R<u64>(app + 0x50) + 0x104) == 0 ? 2000 : 0;
        W<u32>(app + 0x1ac, static_cast<u32>(CallG(WorldStep, budget)));
        unlock_objects();
        CallG(FrameEvents, u64{0});
        if (R<u32>(app + 0x1c8) != 0 && R<u32>(R<u64>(app + 0x38) + 0x100) == 0) { // restart done
            W<u32>(app + 0x1c8, 0);
            W<u32>(R<u64>(app + 0x50) + 0x100, R<u32>(R<u64>(app + 0x50) + 0x100) & ~4u);
        }
        // the app's pending callbacks {function, argument} at + 8 (count + 0x10): one returning non-zero is done and removed
        u32 limit = R<u32>(app + 0x10);
        u32 left = 0;
        for (u32 i = 0; i < limit;) {
            const u64 entries = R<u64>(app + 8);
            const u64 entry = entries + 16ull * static_cast<s32>(i);
            if (static_cast<s32>(reinterpret_cast<Fn1>(R<u64>(entry))(R<u64>(entry + 8))) == 0) {
                ++i;
                left = R<u32>(app + 0x10);
                continue;
            }
            const u32 count = R<u32>(app + 0x10);
            CallG(Memmove, entry, entry + 16, u64{(count - i) * 16u - 16u});
            --limit;
            W<u32>(app + 0x10, count - 1);
            left = count - 1;
        }
        W<u32>(app + 0x20, left != 0 ? 1u : 0u);
        W<u32>(app + 0x1a8, R<u32>(app + 0x1a8) + 1);
        if (const u64 debug = R<u64>(app + 0x110); debug != 0 && (R<u8>(debug + 0x30) & 2) != 0) {
            CallG(Log, u64{0}, Global(DebugFrameFormat));
        }
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Virtual(app, 0xc0))(app); // the frame's update
        VkbVulkan::Reflex::SimEnd();                                           // F2b G4b: SIMULATION_END
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Virtual(app, 0xb8))(app); // and its render submission
        // flip the app's two frame records (+ 0x68 / + 0x70 by + 0x8c), the new one current
        const u64 a = R<u64>(Global(App));
        const u32 index = 1 - R<u32>(a + 0x8c);
        W<u32>(a + 0x8c, index);
        const u64 frame = R<u64>(a + 8ull * index + 0x68);
        W<u64>(Global(CurrentFrame), frame);
        const u64 targets = R<u64>(frame + 0x168);
        const u64 colour = R<u64>(targets + 0x48);
        const u32 per = R<u32>(colour + 0x58) / R<u32>(colour + 0x44);
        const float fill = static_cast<float>(R<u32>(colour + 0x48)) / static_cast<float>(per);
        W<float>(frame + 0x250, fill);
        // (the engine reloads the TCB from its frame here: the same value)
        release_target(colour);
        release_target(R<u64>(targets + 0x50));
        release_target(R<u64>(targets + 0x58));
        W<u32>(frame + 0x1e8, 0);
        W<u32>(frame + 0x254, 0xffffffffu);
        W<u32>(Global(FrameTriple), (R<u32>(Global(FrameTriple)) + 1) % 3);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Virtual(app, 0x80))(app); // end of frame
        CallG(ReadTsc);
        main_frames.fetch_add(1, std::memory_order_relaxed);
    }
    W<u32>(R<u64>(app + 0x38) + 0x108, 0);
}
} // namespace

void NoteStartup(u64 app, u64 tcb, bool ours);

u64 PS4_SYSV_ABI MainLoop(GuestHooks::MidContext* c) {
    if (LegacyOn()) {
        return 0;
    }
    NoteStartup(c->r12, c->r13, false); // the engine's start-up ran: its result noted for the cross-run check
    LoopBody(c->r12, c->r13);
    return Global(0x01d17b61); // the engine's shutdown path
}

// ---- A16 rest: the job system's calls (new group 0x01e45da0, new job 0x01e462c0, submit 0x01e46050, run 0x01e4baf0) ----
namespace {
constexpr u64 GetPrio = 0x024bf168, SetPrio = 0x024bdbe8, GroupRelease = 0x01e4bd50, NodeSignal = 0x01e4a8a0;
render::Tally job_groups{0}, job_made{0}, job_submits{0}, job_submit_skipped{0}, job_runs{0}, job_runs_raised{0}, job_pool_waits{0};
std::atomic<u64> jv_same{0}, jv_differ{0};
std::mutex jv_lock;
std::string jv_first;

/// Off per part: TLG_FRAME_OFF=jobs (the four calls back to the engine). Verify: TLG_VKB_FRAME_VERIFY=jobs (the engine's calls run; their results and
/// the fields they write are compared with ours).
bool PartOff(std::string_view part) {
    static const std::string off = [] { const char* e = std::getenv("TLG_FRAME_OFF"); return std::string(e != nullptr ? e : ""); }();
    return LegacyOn() || off.find(part) != std::string::npos;
}
bool VerifyOn(std::string_view part) {
    static const std::string on = [] { const char* e = std::getenv("TLG_VKB_FRAME_VERIFY"); return std::string(e != nullptr ? e : ""); }();
    return on.find(part) != std::string::npos;
}
void JvNote(bool same, const std::string& text) {
    (same ? jv_same : jv_differ).fetch_add(1, std::memory_order_relaxed);
    if (!same) {
        std::scoped_lock lock(jv_lock);
        if (jv_first.empty()) {
            jv_first = text;
        }
    }
}
/// A pop from one of the system's pools (the free jobs at + 0xb8, the free groups at + 0xd0: Ring layout), waiting 100 us at a time while it is empty.
u64 PopPool(u64 tcb, u64 ring) {
    const Ring pool{ring};
    u64 item = 0;
    while (!pool.Pop(tcb, item) || item == 0) {
        item = 0;
        job_pool_waits.fetch_add(1, std::memory_order_relaxed);
        Nap(tcb, 100000, 1);
    }
    return item;
}
/// The engine's spin lock on a word: 0 -> 1, a 100 us nap between tries.
void SpinLock(u64 tcb, u64 word) {
    u32 tries = 0;
    for (u32 free = 0; !std::atomic_ref<u32>(*reinterpret_cast<u32*>(word)).compare_exchange_strong(free, 1); free = 0) {
        if (GateOn()) {
            if (++tries % 256 == 0) {
                std::this_thread::yield();
            } else {
                _mm_pause();
            }
            continue;
        }
        Nap(tcb, 100000, 1);
    }
}
void SpinUnlock(u64 word) {
    u32 held = 1;
    std::atomic_ref<u32>(*reinterpret_cast<u32*>(word)).compare_exchange_strong(held, 0);
}
/// The job record a new job gets from its description {callback, u32 kind, signal group entry, sync word, u32 mask}: owner task + 0, callback + 8,
/// signal + 0x10, sync + 0x18, mask + 0x20, kind + 0x24, references + 0x28 = 1. The owner is the running task (TCB - 0x18) unless kind & 0xd.
struct JobFields {
    u64 owner, callback, signal, sync;
    u32 mask, kind;
};
JobFields FieldsOf(u64 desc, u64 tcb) {
    JobFields f{};
    f.owner = (R<u8>(desc + 8) & 0xd) == 0 ? R<u64>(tcb - 0x18) : 0;
    f.callback = R<u64>(desc);
    f.kind = R<u32>(desc + 8);
    f.signal = R<u64>(desc + 0x10);
    f.sync = R<u64>(desc + 0x18);
    f.mask = R<u32>(desc + 0x20);
    return f;
}
bool SameFields(u64 job, const JobFields& f) {
    return R<u64>(job) == f.owner && R<u64>(job + 8) == f.callback && R<u32>(job + 0x24) == f.kind && R<u64>(job + 0x10) == f.signal &&
           R<u64>(job + 0x18) == f.sync && R<u32>(job + 0x20) == f.mask;
}
template <class... A>
u64 CallOriginal(const char* name, A... a) {
    return reinterpret_cast<u64(PS4_SYSV_ABI*)(A...)>(GuestHooks::OriginalEntry(name))(a...);
}
} // namespace

u64 PS4_SYSV_ABI JobNewGroup(u64, u64, u64, u64, u64, u64, u64, u64) {
    // 0x01e45da0: a free group from the system's pool (+ 0xd0 ring, lock + 0xe4); its handle = generation (+ 0x1c, kept in 1..0x7fffffff by the release)
    // << 32 | index (+ 0x20), so bit 63 is never set.
    if (PartOff("jobs")) {
        return 0;
    }
    const u64 tcb = GuestTcb();
    const u64 system = R<u64>(Global(JobSystem));
    if (VerifyOn("jobs")) {
        const u64 handle = CallOriginal("JobNewGroup");
        const u64 entry = R<u64>(system + 0xa0) + 0x28ull * static_cast<s32>(static_cast<u32>(handle));
        JvNote(R<u32>(entry + 0x1c) == static_cast<u32>(handle >> 32) && R<u32>(entry + 0x20) == static_cast<u32>(handle),
               fmt::format("group {:#x}", handle));
        return (1ull << 63) | handle;
    }
    const u64 group = PopPool(tcb, system + 0xd0);
    job_groups.fetch_add(1, std::memory_order_relaxed);
    return (1ull << 63) | (u64{R<u32>(group + 0x1c)} << 32) | R<u32>(group + 0x20);
}

u64 PS4_SYSV_ABI JobNew(u64 desc, u64, u64, u64, u64, u64, u64, u64) {
    // 0x01e462c0: the owner task's pending count (+ 0x78) and the signal group's count (+ 0x18) raised, a free job (+ 0xb8 ring, lock + 0xcc) filled.
    if (PartOff("jobs")) {
        return 0;
    }
    const u64 tcb = GuestTcb();
    const JobFields f = FieldsOf(desc, tcb);
    if (VerifyOn("jobs")) {
        const u64 job = CallOriginal("JobNew", desc);
        JvNote(SameFields(job, f) && R<u32>(job + 0x28) >= 1, fmt::format("job {:#x} owner {:#x} / {:#x}", job, R<u64>(job), f.owner));
        return (1ull << 63) | job;
    }
    if (f.owner != 0) {
        std::atomic_ref<u32>(*reinterpret_cast<u32*>(f.owner + 0x78)).fetch_add(1);
    }
    if (f.signal != 0) {
        std::atomic_ref<u32>(*reinterpret_cast<u32*>(f.signal + 0x18)).fetch_add(1);
    }
    const u64 job = PopPool(tcb, R<u64>(Global(JobSystem)) + 0xb8);
    W<u64>(job, f.owner);
    W<u64>(job + 8, f.callback);
    W<u32>(job + 0x24, f.kind);
    W<u32>(job + 0x28, 1);
    W<u64>(job + 0x10, f.signal);
    W<u64>(job + 0x18, f.sync);
    W<u32>(job + 0x20, f.mask);
    job_made.fetch_add(1, std::memory_order_relaxed);
    return (1ull << 63) | job;
}

u64 PS4_SYSV_ABI JobSubmit(u64 handle, u64 job_slot, u64, u64, u64, u64, u64, u64) {
    // 0x01e46050: a job (*job_slot) added to a live group (handle: generation << 32 | index into the system's group table + 0xa0, 0x28 an entry, live
    // while + 0x18 counts): its references (+ 0x28) raised, appended to the group's list (+ 0, count + 8, capacity + 0xc, allocator index + 0x10) under
    // the group's lock (+ 0x14). The job runs when the group is released.
    if (PartOff("jobs")) {
        return 0;
    }
    const u64 tcb = GuestTcb();
    if (VerifyOn("jobs")) {
        u64 entry = 0;
        if (handle != 0) {
            entry = R<u64>(R<u64>(Global(JobSystem)) + 0xa0) + 0x28ull * static_cast<s32>(static_cast<u32>(handle));
        }
        const bool live = entry != 0 && R<u32>(entry + 0x1c) == static_cast<u32>(handle >> 32) && R<u32>(entry + 0x18) != 0;
        const u64 job = R<u64>(job_slot);
        CallOriginal("JobSubmit", handle, job_slot);
        bool same = true;
        if (live) { // the job is in the group's list (others may have added after it)
            same = false;
            SpinLock(tcb, entry + 0x14);
            for (u32 i = R<u32>(entry + 8); i-- > 0 && !same;) {
                same = R<u64>(R<u64>(entry) + 8ull * i) == job;
            }
            SpinUnlock(entry + 0x14);
        }
        JvNote(same, fmt::format("submit {:#x} job {:#x}", handle, job));
        return 1;
    }
    if (handle == 0) {
        job_submit_skipped.fetch_add(1, std::memory_order_relaxed);
        return 1;
    }
    const u64 entry = R<u64>(R<u64>(Global(JobSystem)) + 0xa0) + 0x28ull * static_cast<s32>(static_cast<u32>(handle));
    if (R<u32>(entry + 0x1c) != static_cast<u32>(handle >> 32) || entry == 0 || R<u32>(entry + 0x18) == 0) {
        job_submit_skipped.fetch_add(1, std::memory_order_relaxed);
        return 1;
    }
    const u64 job = R<u64>(job_slot);
    std::atomic_ref<u32>(*reinterpret_cast<u32*>(job + 0x28)).fetch_add(1);
    SpinLock(tcb, entry + 0x14);
    const u64 count_capacity = R<u64>(entry + 8);
    const u32 old = static_cast<u32>(count_capacity), count = old + 1;
    W<u32>(entry + 8, count);
    u64 items;
    if (count > static_cast<u32>(count_capacity >> 32)) {
        u32 capacity = (count >> 1) + 1;
        if (capacity >= 0x80000) {
            capacity = 0x80000;
        }
        capacity += count;
        if (capacity >= 0x1fffffff) {
            capacity = 0x1fffffff;
        }
        W<u32>(entry + 0xc, capacity);
        const u64 bytes = static_cast<u32>(capacity << 3);
        if (const u64 storage = R<u64>(entry); storage != 0) {
            const u64 allocator = R<u64>(Global(ThreadOwner) + 8ull * R<u16>(storage - 0xe));
            items = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(Virtual(allocator, 0x28))(allocator, storage, bytes, 8, 1);
        } else {
            const u64 allocator = R<u64>(Global(ThreadOwner) + 8ull * R<u32>(entry + 0x10));
            items = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Virtual(allocator, 0x20))(allocator, bytes, 8, 1);
        }
        W<u64>(entry, items);
    } else {
        items = R<u64>(entry);
    }
    W<u64>(items + 8ull * old, job);
    SpinUnlock(entry + 0x14);
    job_submits.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

u64 PS4_SYSV_ABI JobRun(u64 system, u64 job, u64, u64, u64, u64, u64, u64) {
    // 0x01e4baf0 (system, job): the job's owner task is this thread's current task (TCB - 0x18) while its callback (+ 8) and then its record's first slot
    // (*(job + 0x30)) run on job + 0x30 (kind bit 0x40: one priority step higher meanwhile); its signal group released (0x01e4bd50); the job back on the
    // free ring (if there is room); the owner told (0x01e4a8a0 on + 0x58). Returns 1 when the owner has nothing pending left (+ 0x78 <= 0), else 0.
    if (PartOff("jobs")) {
        return 0;
    }
    const u64 tcb = GuestTcb();
    if (VerifyOn("jobs")) {
        const u64 before = R<u64>(tcb - 0x18);
        const u64 result = CallOriginal("JobRunOurs", system, job);
        JvNote(R<u64>(tcb - 0x18) == before && result <= 1, fmt::format("run {:#x} result {}", job, result));
        return (1ull << 63) | result;
    }
    const u64 owner = R<u64>(job);
    t_node_over = false;
    Core::GraphCensus::OnJobStart(owner); // stage 2b census (off unless TLG_GRAPH_CENSUS=1)
    const u64 previous = R<u64>(tcb - 0x18);
    W<u64>(tcb - 0x18, owner);
    using Body = void(PS4_SYSV_ABI*)(u64);
    if ((R<u8>(job + 0x24) & 0x40) == 0) {
        reinterpret_cast<Body>(R<u64>(job + 8))(job + 0x30);
        Core::GraphCensus::OnBodyStart(owner);
        reinterpret_cast<Body>(R<u64>(R<u64>(job + 0x30)))(job + 0x30);
    } else {
        s32 priority = 0;
        CallG(GetPrio, CallG(PthreadSelf), reinterpret_cast<u64>(&priority));
        CallG(SetPrio, CallG(PthreadSelf), static_cast<u64>(static_cast<u32>(priority - 1)));
        reinterpret_cast<Body>(R<u64>(job + 8))(job + 0x30);
        Core::GraphCensus::OnBodyStart(owner);
        reinterpret_cast<Body>(R<u64>(R<u64>(job + 0x30)))(job + 0x30);
        CallG(SetPrio, CallG(PthreadSelf), static_cast<u64>(static_cast<u32>(priority)));
        job_runs_raised.fetch_add(1, std::memory_order_relaxed);
    }
    W<u64>(tcb - 0x18, previous);
    if (const u64 signal = R<u64>(job + 0x10); signal != 0) {
        t_keep = t_jt_worker && (graph_chain.load(std::memory_order_relaxed) & 2) != 0;
        CallG(GroupRelease, system, signal);
        t_keep = false;
    }
    SpinLock(tcb, system + 0xcc);
    const u32 write = R<u32>(system + 0xc8), size = R<u32>(system + 0xc0);
    if (static_cast<s32>(write - R<u32>(system + 0xc4)) < static_cast<s32>(size)) {
        W<u32>(system + 0xc8, write + 1);
        W<u64>(R<u64>(system + 0xb8) + 8ull * static_cast<s32>((size - 1) & write), job);
    }
    SpinUnlock(system + 0xcc);
    u64 result = 0;
    if (owner != 0) {
        CallG(NodeSignal, owner + 0x58);
        Core::GraphCensus::OnJobEnd(owner);
        t_node_over = NodeOver(owner);
        result = R<s32>(owner + 0x78) > (render::cheap::On(16) ? 1 : 0) ? 0 : 1; // (1: a task that still runs its own body (state 3) counts as finished for those behind it)
    }
    job_runs.fetch_add(1, std::memory_order_relaxed);
    return (1ull << 63) | result;
}

// ---- A16 rest: the app's run 0x01d169b0 (start-up: memory config, heaps, object manager, config, arguments; then A16c's loop; then shutdown) ----
namespace {
constexpr u64 Strcmp = 0x024bd8f8, Strtoul = 0x024bd968, Strstr = 0x024bda38, Strncpy = 0x024bda78, Strlen = 0x024bd938, Strrchr = 0x024bda28,
              Time = 0x024bee08, Malloc = 0x024bdc18, New = 0x024bd918, Delete = 0x024bd8a8, Memset = 0x024bf4e8, AttrInit = 0x024bec88,
              AttrType = 0x024bed78, AttrProtocol = 0x024befa8, MutexInit = 0x024bed98, AttrDestroy = 0x024becd8, MutexDestroy = 0x024bec78,
              Tsc = 0x024bef68;
constexpr u64 Sprintf = 0x018c6850, SprintfB = 0x01ac3560, Tokenize = 0x01d912f0, LoadFile = 0x01f43cd0, Register = 0x01d67b50, SpaceInit = 0x01d718b0,
              PrintLog = 0x01d4cc10, NameHash = 0x01e45080, NameId = 0x01e45240, NameFree = 0x01e45a60, NameTable2 = 0x02716230, ObjMgr = 0x069ae948,
              HeapsMade = 0x069ae2c0, Allocators = 0x069ac2c0, DefaultAllocator = 0x069ac2d0;
std::atomic<u64> startup_runs{0}, startup_user_heaps{0}, startup_bails{0}, startup_args{0}, shutdowns{0};
std::mutex startup_lock;
std::string startup_digest[2]; // [0] the engine's start-up, [1] ours
std::string startup_fail;

bool StrEq(u64 a, u64 b) {
    return static_cast<s32>(CallG(Strcmp, a, b)) == 0;
}
/// The engine's text-to-size: a decimal number, "MB" in it -> << 20, else "KB" -> << 10.
u32 SizeOf(u64 text) {
    const u32 n = static_cast<u32>(CallG(Strtoul, text, u64{0}, u64{10}));
    if (CallG(Strstr, text, Global(0x025940d2)) != 0) {
        return n << 20;
    }
    return CallG(Strstr, text, Global(0x025940d5)) != 0 ? n << 10 : n;
}
/// Drops one reference of an engine object (count + 8; 0xdeadc0de = dead): the last one deletes it (its slot + 0x10 on a thread marked TCB - 0x48 bit 0,
/// after marking it dead, else 0x01cd54c0).
void DropRef(u64 tcb, u64 object) {
    if (object == 0 || R<u32>(object + 8) == 0xdeadc0deu) {
        return;
    }
    std::atomic_ref<u32> count(*reinterpret_cast<u32*>(object + 8));
    if (count.fetch_sub(1) != 1) {
        return;
    }
    if ((R<u8>(tcb - 0x48) & 1) == 1) {
        for (u32 v = count.load(); !count.compare_exchange_strong(v, 0xdeadc0deu);) {
        }
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Virtual(object, 0x10))(object);
    } else {
        CallG(0x01cd54c0, object);
    }
}
void NameRelease(u32 id) {
    if (id != 0 && std::atomic_ref<u32>(*reinterpret_cast<u32*>(Global(NameTable2) + 0x20ull * id + 0x10)).fetch_sub(1) == 1) {
        CallG(NameFree, u64{id});
    }
}
/// Copies an argument without one leading and one trailing quote (' or ") into `out`.
void Unquote(u64 arg, u64 out) {
    if (R<u8>(arg) == 0x27 || R<u8>(arg) == 0x22) {
        ++arg;
    }
    u64 len = CallG(Strlen, arg);
    if (R<u8>(arg + len - 1) == 0x27 || R<u8>(arg + len - 1) == 0x22) {
        --len;
    }
    CallG(Strncpy, out, arg, len);
    W<u8>(out + len, 0);
}

/// One heap of a memory record (name + 0, kind + 0x44: 0 a plain allocator (vtable 026ea090), 1 a dlmalloc space of + 0x48 bytes (026ea040) on memory
/// from the app (slot + 0x70)): made, registered (0x01d67b50), 0 when it cannot be.
u64 MakeHeap(u64 record) {
    const u32 kind = R<u32>(record + 0x44);
    const bool space = kind == 1;
    if (space) {
        TLG_C_PATH("a16_space_heap", "memory record of kind 1 (a dlmalloc space of {:#x} bytes)", R<u32>(record + 0x48));
    }
    if (kind > 1 || (space && R<u32>(record + 0x48) == 0)) {
        return 0;
    }
    const u64 block = CallG(Malloc, u64{space ? 0x58u : 0x38u});
    u64 heap = 0;
    if (block != 0) {
        W<u8>(block, 0xc);
        W<u16>(block + 2, 0);
        W<u8>(block + 1, 0);
        W<u64>(block + 4, space ? 0x5800000048ull : 0x3800000028ull);
        heap = block + 0x10;
    }
    CallG(Register, heap, record);
    if (heap == 0) {
        return 0;
    }
    if (!space) {
        W<u64>(heap, Global(0x026ea090));
        W<u32>(heap + 0x1c, 0);
        return heap;
    }
    W<u64>(heap, Global(0x026ea040));
    W<u64>(heap + 0x28, 0);
    W<u32>(heap + 0x30, 0);
    W<u64>(heap + 0x38, 0);
    W<u32>(heap + 0x40, 0);
    W<u32>(heap + 0x1c, 1);
    const u32 size = R<u32>(record + 0x48);
    const u64 app = R<u64>(Global(App));
    const u64 memory = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64)>(Virtual(app, 0x70))(app, size);
    if (memory == 0) {
        return 0;
    }
    CallG(SpaceInit, heap, memory, u64{size}, u64{1});
    return heap;
}

/// The memory.cfg parser on the engine's tokenizer (0x01d912f0; struct at t: text + 0x19, flags byte + 0x440, bit 2 = give the current token again).
/// `system { name { [DougLea] size } ... }` sets the six default records; `user { name { [DougLea] size } ... }` adds user records; other blocks are
/// skipped by their braces. Returns false on a syntax error; `count` gets the user records.
bool ParseMemoryConfig(u64 t, u64 defaults, u64 users, u64 name, u32& count) {
    const u64 text = t + 0x19, flags = t + 0x440;
    const u64 open = Global(0x024d8fca), close = Global(0x024d8fcc), dl = Global(0x025940ca);
    const auto next = [t] { return static_cast<s32>(CallG(Tokenize, t, u64{0})) != 0; };
    const auto peek_close = [&] { // a token that closes the block ends it; any other is given again to the next read
        const u8 old = R<u8>(flags);
        W<u8>(flags, old | 4);
        if (StrEq(close, text)) {
            W<u8>(flags, old & 0xfb);
            return true;
        }
        return false;
    };
    count = 0;
    for (;;) {
        if (StrEq(text, Global(0x024da39c))) { // system
            if (!next() || !StrEq(open, text)) {
                return false;
            }
            for (;;) {
                if (next() && peek_close()) {
                    break;
                }
                next();
                reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, ...)>(Global(SprintfB))(name, text);
                if (!next() || !StrEq(open, text) || !next()) {
                    return false;
                }
                const bool is_dl = StrEq(text, dl);
                if (!next()) {
                    return false;
                }
                const u32 size = SizeOf(text);
                for (u32 i = 0; i < 6; ++i) {
                    if (StrEq(name, defaults + 0x4cull * i)) {
                        W<u32>(defaults + 0x4cull * i + 0x44, is_dl ? 1u : 0u);
                        W<u32>(defaults + 0x4cull * i + 0x48, size);
                        break;
                    }
                }
                if (!next() || !StrEq(close, text)) {
                    return false;
                }
            }
        } else if (StrEq(text, Global(0x025940d8))) { // user
            if (!next() || !StrEq(open, text)) {
                return false;
            }
            if (!(next() && peek_close())) {
                for (;;) {
                    next();
                    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, ...)>(Global(SprintfB))(name, text);
                    if (!next() || !StrEq(open, text) || !next()) {
                        return false;
                    }
                    const bool is_dl = StrEq(text, dl);
                    if (!next()) {
                        return false;
                    }
                    const u32 size = SizeOf(text);
                    const u64 record = users + 0x4cull * count;
                    ++count;
                    CallG(Strncpy, record, name, u64{0x3f});
                    W<u32>(record + 0x40, static_cast<u32>(CallG(Strlen, record)));
                    W<u32>(record + 0x44, is_dl ? 1u : 0u);
                    W<u32>(record + 0x48, size);
                    if (!next() || !StrEq(close, text)) {
                        return false;
                    }
                    if (next() && peek_close()) {
                        break;
                    }
                }
            }
        } else { // any other block: skipped by its braces
            bool opened = false;
            u32 depth = 0;
            for (;;) {
                if (!next()) {
                    if (depth != 0) {
                        return false;
                    }
                    break;
                }
                if (StrEq(open, text)) {
                    ++depth;
                    opened = true;
                } else if (StrEq(close, text)) {
                    if (depth == 0) {
                        return false;
                    }
                    --depth;
                }
                if (opened && depth == 0) {
                    break;
                }
            }
        }
        if (!next()) {
            return true;
        }
    }
}

/// The start-up's result without pointers (for the cross-run check): the allocators made (vtable, index, kind, references, name), the app's
/// switches and display values, the config object's values, the object manager's sizes.
std::string Digest(u64 app) {
    std::string d;
    const auto ghidra = [](u64 a) { const u64 b = NativeDraw::ImageBase(); return a >= b && a < b + 0x6000000 ? a - b + 0x1000000 : (a != 0 ? 1 : 0); };
    for (u32 i = 0; i < 0x400; ++i) {
        const u64 heap = R<u64>(Global(Allocators) + 8ull * i);
        if (heap != 0) {
            d += fmt::format("h{}:{:x},{},{},{};", i, ghidra(R<u64>(heap)), R<u32>(heap + 0x18), R<u32>(heap + 0x1c), R<u32>(heap + 8));
        }
    }
    d += fmt::format("made {} app {:x} {:x} {:x} {:x} {:x} {:x} {:x} {:x} {:x} {:x} {:x} {:x} {:x} {:x} {:x} {};", R<u8>(Global(HeapsMade)),
                     R<u32>(app + 0x1fc), R<u32>(app + 0x1c8), R<u32>(app + 0xf3c), R<u32>(app + 0x1d8), R<u32>(app + 0x1dc), R<u32>(app + 0x1e0),
                     R<u32>(app + 0x1e4), R<u32>(app + 0x1e8), R<u32>(app + 0x1ec), R<u32>(app + 0x1f0), R<u32>(app + 0x204), R<u32>(app + 0x208),
                     R<u32>(app + 0x20c), R<u32>(app + 0x210), R<u32>(R<u64>(app + 0x50) + 0x100),
                     std::string(reinterpret_cast<const char*>(R<u64>(app + 0xf48)), strnlen(reinterpret_cast<const char*>(R<u64>(app + 0xf48)), 64)));
    if (const u64 cfg = R<u64>(app + 0xe8); cfg != 0) {
        d += fmt::format("cfg {:x} {:x} {:x} {:x} {:x} {:x} {:x} {:x} {:x};", R<u32>(cfg + 0x30), R<u64>(cfg + 0x38), R<u64>(cfg + 0x40), R<u64>(cfg + 0x48),
                         R<u32>(cfg + 0x64), R<u64>(cfg + 0x68), R<u32>(cfg + 0x88) != 0 ? 1 : 0, ghidra(R<u64>(cfg)), R<u32>(cfg + 8));
    }
    if (const u64 m = R<u64>(Global(ObjMgr)); m != 0) {
        d += fmt::format("objmgr {:x} {:x} {:x} {:x} {:x};", R<u32>(m + 0x1010), R<u32>(m + 0x1014), R<u64>(m + 0x1020), R<u32>(m + 0x20103c),
                         R<u32>(m + 0x201050));
    }
    d += fmt::format("spill {:x} {:x};", R<u64>(app + 0xf30) != 0 ? 1 : 0, R<u64>(app + 0xf70) != 0 ? 1 : 0);
    return d;
}
} // namespace

void NoteStartup(u64 app, u64, bool ours) {
    std::scoped_lock lock(startup_lock);
    if (startup_digest[ours ? 1 : 0].empty()) {
        startup_digest[ours ? 1 : 0] = Digest(app);
    }
}

u64 PS4_SYSV_ABI AppRun(u64 app, u64 argc, u64 argv, u64, u64, u64, u64, u64) {
    // 0x01d169b0 (app, argc, argv): start-up, A16c's main loop, shutdown; returns app + 0x1fc (0 = a normal end, -1 while the start-up did not finish).
    if (PartOff("startup")) {
        return 0;
    }
    const u64 tcb = GuestTcb();
    // the engine's frame as one byte array (the parts other calls see: the tokenizer, the file system object, the memory records); F - off = rbp - off
    std::vector<u8> frame(0x13700, 0);
    const u64 F = reinterpret_cast<u64>(frame.data()) + 0x13650;
    const auto at = [F](u64 off) { return F - off; };
    W<u32>(app + 0xf3c, static_cast<u32>(argc));
    W<u64>(app + 0xf40, argv);
    u64 program = R<u64>(argv);
    W<u64>(app + 0xf48, program);
    if (const u64 slash = CallG(Strrchr, program, u64{0x5c}); slash != 0) {
        program = slash + 1;
        W<u64>(app + 0xf48, program);
    }
    if (const u64 slash = CallG(Strrchr, program, u64{0x2f}); slash != 0) {
        W<u64>(app + 0xf48, slash + 1);
    }
    W<u32>(app + 0x1fc, 0xffffffffu);
    W<u32>(app + 0x1c8, 1);
    const u64 started = CallG(Tsc);
    u64 saved = R<u64>(tcb - 0x40); // the thread's allocator on entry (the default one when none), given back at the end of the start-up
    if (saved == 0) {
        saved = R<u64>(Global(Allocators));
        W<u64>(tcb - 0x40, saved);
    }
    W<u64>(tcb - 0x40, R<u64>(Global(DefaultAllocator)));
    CallG(Srand, CallG(Time, u64{0}) & 0xffffffffu);
    bool ok = false;
    do {
        if ((R<u8>(Global(HeapsMade)) & 1) != 0) {
            break;
        }
        // the six default memory records (0x4c each: name, + 0x44 kind, + 0x48 size) and the user records (1018 cleared, room for 0x400)
        const u64 defaults = at(0x790), users = at(0x135d0);
        static constexpr u64 names[6] = {0x024c0e74, 0x025a0990, 0x0259409b, 0x025940a5, 0x025940ac, 0x025940b6};
        for (u32 i = 0; i < 6; ++i) {
            if (i > 0) {
                W<u64>(defaults + 0x4cull * (i - 1) + 0x44, 0);
            }
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, ...)>(Global(Sprintf))(defaults + 0x4cull * i, Global(names[i]));
        }
        W<u64>(defaults + 0x4cull * 5 + 0x44, 0);
        for (u64 off = 0x40; off != 0x12e78; off += 0x4c) {
            W<u32>(users + off, 0);
            W<u8>(users + off - 0x40, 0);
            W<u8>(users + off - 1, 0);
        }
        // the file system object (vtable 026f08d8, 32 slots 0..0x1f, -1, a recursive mutex "FileSystemStd") reading memory.cfg
        const u64 fs = at(0x180), attr = at(0x5c8), mutex = at(0x70);
        W<u64>(fs, Global(0x026f08d8));
        W<u32>(fs + 8, 0);
        W<u32>(fs + 0xc, 0);
        for (u32 k = 1; k <= 0x1f; ++k) {
            W<u32>(fs + 8 + 8ull * k, k);
        }
        W<u32>(at(0x78), 0xffffffffu);
        W<u64>(at(0x68), 0);
        W<u32>(at(0x60), 0);
        W<u32>(at(0x5c), 0);
        W<u64>(mutex, 0);
        CallG(AttrInit, attr);
        CallG(AttrType, attr, u64{3});
        CallG(AttrProtocol, attr, u64{0});
        const s32 made = static_cast<s32>(CallG(MutexInit, mutex, attr, Global(0x025a00dc)));
        CallG(AttrDestroy, attr);
        W<u32>(at(0x5c), made == 0 ? 1u : 0u);
        W<u32>(at(0x135d4), 0);
        const u64 data = CallG(LoadFile, fs, Global(0x025940bf), at(0x135d4));
        bool parsed = true;
        u32 user_count = 0;
        if (data != 0) {
            const u64 t = at(0x5c8);
            W<u64>(t, data);
            W<u32>(t + 8, R<u32>(at(0x135d4)));
            W<u32>(t + 0xc, 0);
            W<u32>(t + 0x10, 0);
            W<u8>(t + 0x18, 0);
            W<u32>(t + 0x14, 1);
            W<u8>(t + 0x440, R<u8>(t + 0x440) & 0x80);
            W<u32>(t + 0x43c, 2);
            W<u16>(t + 0x419, 0x920);
            if (static_cast<s32>(CallG(Tokenize, t, u64{0})) != 0) {
                parsed = ParseMemoryConfig(t, defaults, users, at(0x58), user_count);
            }
        }
        W<u64>(fs, Global(0x026f08d8));
        if (R<u32>(at(0x5c)) != 0) {
            CallG(MutexDestroy, mutex);
            W<u64>(mutex, 0);
            W<u32>(at(0x5c), 0);
        }
        if (!parsed || user_count + 6 > 0x400) {
            break;
        }
        // the heaps: the six defaults must land at allocator indices 0-5 (each kept by one reference), then the user ones
        bool heaps = true;
        for (u32 i = 0; i < 6 && heaps; ++i) {
            const u64 heap = MakeHeap(defaults + 0x4cull * i);
            heaps = heap != 0 && R<u32>(heap + 0x18) == i;
            if (heaps && R<u32>(heap + 8) != 0xdeadc0deu) {
                std::atomic_ref<u32>(*reinterpret_cast<u32*>(heap + 8)).fetch_add(1);
            }
        }
        if (!heaps) {
            break;
        }
        u64 keep = R<u64>(Global(DefaultAllocator));
        W<u64>(tcb - 0x40, keep);
        for (u32 i = 0; i < user_count && heaps; ++i) {
            heaps = MakeHeap(users + 0x4cull * i) != 0;
        }
        if (!heaps) {
            break;
        }
        startup_user_heaps.store(user_count);
        if (user_count != 0) {
            TLG_C_PATH("a16_user_heaps", "memory.cfg user heaps: {}", user_count);
        }
        if (user_count != 0) {
            keep = R<u64>(tcb - 0x40);
        }
        W<u8>(Global(HeapsMade), 1);
        if (keep == 0) {
            keep = R<u64>(Global(Allocators));
            W<u64>(tcb - 0x40, keep);
        }
        W<u64>(tcb - 0x40, R<u64>(Global(DefaultAllocator)));
        if (R<u64>(Global(ObjMgr)) == 0) { // the object manager: 0x201070 bytes, lists sized 0x200 x 0x18, its recursive mutex "objmgrMutex"
            const u64 m = CallG(New, u64{0x201070});
            CallG(Memset, m, u64{0}, u64{0x1010});
            W<u32>(m + 0x1010, 0x200);
            W<u32>(m + 0x1014, 0x18);
            W<u32>(m + 0x1018, 0);
            W<u64>(m + 0x201030, 0);
            W<u32>(m + 0x201038, 0);
            W<u64>(m + 0x201028, 0);
            W<u64>(m + 0x20103c, 0);
            W<u64>(m + 0x201044, 0);
            W<u32>(m + 0x20104c, 0);
            const u64 current = R<u64>(tcb - 0x40);
            W<u32>(m + 0x201050, current != 0 ? R<u32>(current + 0x18) : 0);
            W<u32>(m + 0x201054, 0);
            W<u64>(m + 0x201058, 0);
            W<u64>(m + 0x201060, 0);
            const u64 current2 = R<u64>(tcb - 0x40);
            W<u32>(m + 0x201068, current2 != 0 ? R<u32>(current2 + 0x18) : 0);
            W<u32>(m + 0x20106c, 0);
            if (R<u32>(m + 0x20103c) == 0) {
                const u64 a = at(0x135d0);
                CallG(AttrInit, a);
                CallG(AttrType, a, u64{3});
                CallG(AttrProtocol, a, u64{0});
                const s32 r = static_cast<s32>(CallG(MutexInit, m + 0x201028, a, Global(0x02594778)));
                CallG(AttrDestroy, a);
                W<u32>(m + 0x20103c, r == 0 ? 1u : 0u);
            }
            W<u64>(m + 0x1020, 0x100000000ull);
            CallG(Memset, m + 0x1028, u64{0}, u64{0x200000});
            W<u64>(Global(ObjMgr), m);
        }
        const u64 spill = CallG(New, u64{0x220}); // the spill table
        W<u32>(spill, 0);
        W<u32>(spill + 0x208, 0);
        W<u64>(spill + 0x210, 0);
        W<u32>(spill + 0x218, 0);
        CallG(Memset, spill + 8, u64{0}, u64{0x200});
        W<u64>(app + 0xf30, spill);
        CallG(0x01f00dd0);
        const u64 log = CallG(New, u64{0x30});
        CallG(0x01d4c960, log);
        W<u64>(app + 0xf70, log);
        W<u64>(tcb - 0x40, keep);
        if (static_cast<s32>(reinterpret_cast<u64(PS4_SYSV_ABI*)(u64)>(Virtual(app, 0xa0))(app)) == 0) {
            break;
        }
        CallG(0x01d8c400);
        for (const u64 key : {0x0259277dull, 0x02592783ull}) {
            W<u64>(at(0x135d0), 0);
            if (static_cast<s32>(CallG(0x01d18790, R<u64>(app + 0xf30), Global(key), at(0x135d0))) == 0) {
                CallG(0x01d18a30, R<u64>(app + 0xf30), Global(key), Global(0x02714900));
            }
        }
        // the config object "_config" made by the object manager and kept at app + 0xe8 (references moved over)
        const u64 manager = R<u64>(Global(ObjMgr));
        const u64 config_name = Global(0x025927aa);
        const u32 config_id = static_cast<u32>(CallG(NameId, config_name, CallG(NameHash, config_name) & 0xffffffffu, u64{7}, u64{1}));
        W<u32>(at(0x135d8), config_id);
        const u64 config = CallG(0x01d8ed90, manager, R<u64>(Global(0x069f5a40)), at(0x135d8), u64{0});
        const u64 old = std::atomic_ref<u64>(*reinterpret_cast<u64*>(app + 0xe8)).exchange(config);
        if (config != old) {
            if (config != 0 && R<u32>(config + 8) != 0xdeadc0deu) {
                std::atomic_ref<u32>(*reinterpret_cast<u32*>(config + 8)).fetch_add(1);
            }
            DropRef(tcb, old);
        }
        if (config_id != 0) {
            NameRelease(config_id);
            W<u32>(at(0x135d8), 0);
        }
        const u64 cfg = R<u64>(app + 0xe8);
        if (cfg == 0) {
            break;
        }
        W<u64>(cfg + 0x38, R<u64>(Global(0x02525480)));
        W<u64>(cfg + 0x40, R<u64>(Global(0x02525488)));
        W<u64>(cfg + 0x48, 0);
        W<u64>(cfg + 0x68, 0x500000001ull);
        const s32 buffers = R<s32>(cfg + 0x30);
        W<s32>(cfg + 0x30, buffers <= 0 ? 1 : (buffers < 4 ? buffers : 4));
        W<u32>(app + 0x1d8, R<u32>(cfg + 0x38));
        W<u32>(app + 0x1dc, R<u32>(cfg + 0x3c));
        W<u32>(app + 0x1e0, R<u32>(cfg + 0x64));
        W<u32>(app + 0x1e4, R<s32>(cfg + 0x68) > 0 ? 1u : 0u);
        W<u32>(app + 0x1e8, R<s32>(cfg + 0x68) > 1 ? 1u : 0u);
        W<u32>(app + 0x1ec, R<s32>(cfg + 0x68) == 3 ? 1u : 0u);
        W<u32>(app + 0x1f0, R<u32>(cfg + 0x6c) & 1);
        // arguments: -M <name> (the config's mode name), -W, -N (+ 0x204 = 0), -copy (+ 0x208), -reboot (+ 0x20c), -force2k (+ 0x210)
        s32 count = R<s32>(app + 0xf3c);
        for (s32 i = 0; i < count;) {
            const u64 args = R<u64>(app + 0xf40);
            const u64 arg = R<u64>(args + 8ull * i);
            startup_args.fetch_add(1, std::memory_order_relaxed);
            if (StrEq(arg, Global(0x025927b2))) {
                if (i + 1 >= count) {
                    i = i + 1;
                    continue;
                }
                const u64 value = R<u64>(args + 8ull * (i + 1));
                i += 2;
                if (value == 0) {
                    continue;
                }
                const u64 buffer = at(0x135d0);
                Unquote(value, buffer);
                u32 id = 0;
                const u64 c = R<u64>(app + 0xe8);
                if (R<u8>(buffer) != 0) {
                    const u64 h = CallG(NameHash, buffer) & 0xffffffffu;
                    id = static_cast<u32>(CallG(NameId, buffer, h, CallG(Strlen, buffer), u64{0}));
                }
                if (R<u32>(c + 0x88) != id) {
                    std::atomic_ref<u32>(*reinterpret_cast<u32*>(Global(NameTable2) + 0x20ull * id + 0x10)).fetch_add(1);
                    if (R<u32>(c + 0x88) != 0) {
                        NameRelease(R<u32>(c + 0x88));
                        W<u32>(c + 0x88, 0);
                    }
                    W<u32>(c + 0x88, id);
                }
                NameRelease(id);
                count = R<s32>(app + 0xf3c);
                continue;
            }
            if (StrEq(arg, Global(0x025927b5))) { // -W: nothing here
                TLG_C_PATH("a16_argument_w", "-W argument");
            } else if (StrEq(arg, Global(0x025927b8))) {
                TLG_C_PATH("a16_argument_n", "-n argument");
                W<u32>(app + 0x204, 0);
            } else if (StrEq(arg, Global(0x025927bb))) {
                TLG_C_PATH("a16_argument_copy", "-copy argument");
                W<u32>(app + 0x208, 1);
            } else if (StrEq(arg, Global(0x02595ac3))) {
                TLG_C_PATH("a16_argument_reboot", "-reboot argument");
                W<u32>(app + 0x20c, 1);
            } else if (StrEq(arg, Global(0x025927c1))) {
                TLG_C_PATH("a16_argument_force2k", "-force2k argument");
                W<u32>(app + 0x210, 1);
            }
            ++i;
        }
        if (static_cast<s32>(reinterpret_cast<u64(PS4_SYSV_ABI*)(u64)>(Virtual(app, 0x88))(app)) == 0) {
            break;
        }
        // -S <name>: a script or setting handed to app + 0x40 (0x01d542a0, -5)
        count = R<s32>(app + 0xf3c);
        for (s32 i = 1; i < count;) {
            const u64 args = R<u64>(app + 0xf40);
            const bool is_s = StrEq(R<u64>(args + 8ull * i), Global(0x025927ca));
            const s32 next = i + 1;
            if (next >= count || !is_s) {
                i = next;
                continue;
            }
            const u64 value = R<u64>(args + 8ull * next);
            i += 2;
            if (value == 0) {
                continue;
            }
            Unquote(value, at(0x135d0));
            CallG(0x01d542a0, R<u64>(app + 0x40), at(0x135d0), u64{0xfffffffbu});
            count = R<s32>(app + 0xf3c);
        }
        W<u64>(tcb - 0x40, saved);
        const u64 ticks = CallG(Tsc) - started;
        const float seconds = R<float>(Global(0x069afc80)) * static_cast<float>(ticks);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, ...)>(Global(PrintLog))(u64{0}, Global(0x025927cd), static_cast<double>(seconds));
        W<u32>(app + 0x1fc, 0);
        W<u32>(R<u64>(app + 0x50) + 0x100, R<u32>(R<u64>(app + 0x50) + 0x100) | 4);
        ok = true;
    } while (false);
    startup_runs.fetch_add(1, std::memory_order_relaxed);
    if (ok) {
        NoteStartup(app, tcb, true);
        LoopBody(app, tcb);
    } else {
        startup_bails.fetch_add(1, std::memory_order_relaxed);
        TLG_C_PATH("a16_startup_bail", "start-up did not finish");
        W<u64>(tcb - 0x40, saved);
    }
    // shutdown: log, app slot + 0x90, the object manager deleted, then (when the heaps were made) the six defaults dropped, frame events (1), every
    // allocator slot emptied and dropped, the allocator counters cleared
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, ...)>(Global(PrintLog))(u64{0}, Global(0x025927f2));
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Virtual(app, 0x90))(app);
    if (const u64 m = R<u64>(Global(ObjMgr)); m != 0) {
        CallG(0x01d8c150, m);
        CallG(Delete, m);
    }
    const bool made = (R<u8>(Global(HeapsMade)) & 1) == 1;
    W<u64>(Global(ObjMgr), 0);
    if (made) {
        W<u8>(Global(HeapsMade), 0);
        for (s64 i = 5; i >= 0; --i) {
            DropRef(tcb, R<u64>(Global(Allocators) + 8ull * i));
        }
        CallG(0x01d71f80, u64{1});
        for (s64 i = 0x3ff; i >= 0; --i) {
            DropRef(tcb, std::atomic_ref<u64>(*reinterpret_cast<u64*>(Global(Allocators) + 8ull * i)).exchange(0));
        }
        W<u32>(Global(0x069ae2cc), 0);
        W<u32>(Global(0x069ae2c4), 0);
        W<u32>(Global(0x069ae2d0), 0);
        W<u32>(Global(0x069ae2c8), 0);
    }
    shutdowns.fetch_add(1, std::memory_order_relaxed);
    TLG_C_PATH("a16_shutdown", "app shutdown");
    return (1ull << 63) | R<u32>(app + 0x1fc);
}

u64 FindHandler(const char* name) {
    const std::string_view n{name};
    if (n == "frame_app_run") {
        return reinterpret_cast<u64>(&AppRun);
    }
    if (n == "job_locks_opened") {
        return reinterpret_cast<u64>(&JobLocksOpened);
    }
    if (n == "frame_job_group") {
        return reinterpret_cast<u64>(&JobNewGroup);
    }
    if (n == "frame_job_new") {
        return reinterpret_cast<u64>(&JobNew);
    }
    if (n == "frame_job_submit") {
        return reinterpret_cast<u64>(&JobSubmit);
    }
    if (n == "frame_job_run") {
        return reinterpret_cast<u64>(&JobRun);
    }
    if (n == "frame_graph_sweep") {
        return reinterpret_cast<u64>(&GraphSweep);
    }
    if (n == "frame_graph_chain") {
        return reinterpret_cast<u64>(&ChainLoop);
    }
    if (n == "frame_graph_run") {
        return reinterpret_cast<u64>(&TaskGraphRun);
    }
    if (n == "frame_main_loop") {
        return reinterpret_cast<u64>(&MainLoop);
    }
    if (n == "frame_worker_main") {
        return reinterpret_cast<u64>(&WorkerMain);
    }
    return 0;
}

nlohmann::json Report() {
    return {{"enabled", !LegacyOn()},
            {"main_frames", main_frames.load()},
            {"graph", {{"runs", graph_runs.load()}, {"nodes", graph_nodes.load()}, {"ran", graph_ran.load()}, {"polls", graph_polls.load()},
                       {"failed", graph_failed.load()}}},
            {"gate", {{"on", GateOn()}, {"wakes", c_gate_wakes.load()}, {"free_core", c_gate_free.load()}, {"nobody", c_gate_nobody.load()}, {"sleeps", c_gate_sleeps.load()}, {"spared", c_gate_spared.load()}, {"nets", c_gate_nets.load()}, {"parked", c_gate_parked.load()}}},
            {"chain", {{"on", graph_chain.load()}, {"runs", c_chain_runs.load()}, {"looks", c_chain_looks.load()}, {"taken", c_chain_taken.load()}, {"posted", c_chain_posted.load()},
                       {"busy", c_chain_busy.load()}, {"sleeps", c_chain_sleeps.load()}, {"net", c_chain_net.load()}, {"kept", c_chain_kept.load()}, {"left", c_chain_left.load()}}},
            {"startup", {{"enabled", !PartOff("startup")}, {"runs", startup_runs.load()}, {"user_heaps", startup_user_heaps.load()},
                         {"bails", startup_bails.load()}, {"args", startup_args.load()}, {"shutdowns", shutdowns.load()},
                         {"digest_engine", [] { std::scoped_lock lock(startup_lock); return startup_digest[0]; }()},
                         {"digest_ours", [] { std::scoped_lock lock(startup_lock); return startup_digest[1]; }()}}},
            {"jobs", {{"enabled", !PartOff("jobs")}, {"groups", job_groups.load()}, {"made", job_made.load()}, {"submits", job_submits.load()},
                      {"submit_skipped", job_submit_skipped.load()}, {"runs", job_runs.load()}, {"runs_raised", job_runs_raised.load()},
                      {"pool_waits", job_pool_waits.load()}, {"verify", VerifyOn("jobs")}, {"verify_same", jv_same.load()}, {"verify_differ", jv_differ.load()},
                      {"verify_first", [] { std::scoped_lock lock(jv_lock); return jv_first; }()}}},
            {"workers", {{"query_wake", query_wake.load()}, {"collect_retries", collect_retries.load()}, {"collect_cpu_ns", collect_cpu_ns.load()},
                         {"collect_sleeps", collect_sleeps.load()}, {"collect_woken", collect_woken.load()}, {"threads", worker_threads.load()}, {"jobs", worker_jobs.load() + PtSum(&PtStats::jobs)}, {"blocked", worker_blocked.load() + PtSum(&PtStats::blocked)}, {"idles", worker_idles.load() + PtSum(&PtStats::idles)},
                         {"exits", worker_exits.load()}, {"watch_takes", c_watch_takes.load()}, {"blocked_sleeps", c_blocked_sleeps.load()},
                         {"watch_wakes", c_watch_wakes.load()}, {"legacy_spin", JobSpinLegacy()}, {"ring_peek", RingPeek()}, {"job_pick", job_pick.load()}, {"picked", c_picked.load()}, {"job_told", job_told.load()}, {"told_sleeps", c_told_sleeps.load()}, {"told_net", c_told_net.load()}, {"told_opened", c_told_opened.load()}, {"told_wakes", c_told_wakes.load()}, {"told_other", c_told_other.load()}, {"watch_looks", c_watch_looks.load()}, {"wakes_spared", c_wakes_spared.load()}, {"peek_skips", c_peek_skips.load() + PtSum(&PtStats::peek_skips)}, {"stats_perthread", stats_pt.load()}, {"nap_yield", NapYield()}, {"naps", jt_naps.load()}}},
            {"job_times", [] {
                 std::scoped_lock lock{job_time_lock};
                 nlohmann::json list = nlohmann::json::array();
                 std::vector<std::pair<u64, JobTime>> v(job_times.begin(), job_times.end());
                 std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.second.ns > b.second.ns; });
                 for (size_t i = 0; i < v.size() && i < 80; ++i) {
                     const auto [cb, word] = job_time_keys[v[i].first];
                     const auto nm = job_task_names.find(word & ~(1ull << 62));
                     list.push_back({{"callback", fmt::format("{:#x}", cb)}, {"word", fmt::format("{:#x}", word)}, {"task", (word >> 62) == 1 && nm != job_task_names.end() ? nm->second : std::string{}}, {"runs", v[i].second.runs},
                                     {"ns", v[i].second.ns}, {"max_ns", v[i].second.max_ns}, {"blocked", v[i].second.blocked}});
                 }
                 return nlohmann::json{{"loop_ns", jt_loop_ns.load()}, {"job_ns", jt_job_ns.load()}, {"sleep_ns", jt_sleep_ns.load()}, {"nap_ns", jt_nap_ns.load()},
                                       {"naps", jt_naps.load()}, {"top", list}};
             }()}};
}

} // namespace Core::NativeFrame
