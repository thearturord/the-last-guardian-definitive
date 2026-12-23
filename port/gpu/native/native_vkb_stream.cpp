// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "render_core/empty_gpu.h"
#include "native/native_vkb_objects.h"
#include "native/native_debug_server.h" // RareEvents::OpenItem
#include "native/native_flight.h"
#include "native/native_timeline.h"
#include "native/native_framewalk.h"
#include "native/native_vkb_stream.h"
#include "native/shadow_live/depth_choice.h"
#include "native/frame_passes/depth_stage.h"
#include "native/native_vkb_aa.h"
#include "native/vkb_core/vkb_reflex.h"
#include "native/native_test_delay.h"
#include "native/native_vkb.h"
#include "native/native_m5_seal.h"
#include "native/native_m5_head.h"
#include "render_core/first_batch.h"
#include "native/render_core/tally.h"

#include <ctime>
#include <cmath>
#include <tuple>
#include <map>
#include <algorithm>
#include <array>
#include <atomic>
#include <immintrin.h>
#include <cstdlib>
#include <cstring>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <typeinfo>
#include <string>
#include <mutex>
#include <bit>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
#include <nlohmann/json.hpp>

#include "common/logging/log.h"
#include "common/path_util.h"
#include "common/thread.h"
#include "native/shadps4/video_core/renderer_vulkan/vk_instance.h"
#include "native/shadps4/video_core/renderer_vulkan/vk_scheduler.h"
#include "native/native_query_trace.h"
#include "native/native_g0_census.h"
#include "native/native_coord_trace.h"
#include "native/native_m5_inputs.h"
#include "native/native_m5_producers.h"
#include "render_core/frame_seal.h"
#include "native/render_core/submission.h"
#include "native/native_gpu_costs.h"
#include "render_core/cheap.h"
#include "render_core/hazards.h"
#include "render_core/release.h"
#include "render_core/side_lane.h"
#include "native/native_vkb_upload.h"
#include "native/native_coord.h"
#include "native/native_coord_frame.h"
#include "native/native_coord_late.h"
#include "native/native_c8_graph.h" // r3g5 H1: Reads::JobScope

#include <vk_mem_alloc.h>
#ifdef _WIN32
#include <windows.h> // QueryPerformanceFrequency: the timeline capture's GPU clock calibration
#endif

namespace Core::Vkb::Stream {
namespace {
std::atomic<bool> frame_capture{false};    ///< note 91: draws made now belong to the frame capture
std::atomic<u64> capture_jobs_left{0};      ///< note 91: captured draws not yet recorded
std::atomic<u32> capture_passes{0};         ///< note 91: passes of the capture
std::mutex capture_mutex;                   ///< note 91: the capture's tables
nlohmann::json capture_rows = nlohmann::json::array();
std::map<std::tuple<VkBuffer, u64, u64>, u32> capture_buffer_index;
std::unordered_map<u64, double> capture_draw_ms; ///< draw id -> GPU ms
u64 capture_buffer_bytes = 0;
constexpr u64 CaptureBufferLimit = 2048ull << 20, CaptureBufferMax = 128ull << 20;
u64 SteadyNs() {
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}
} // namespace
bool StampsForcedFull();

namespace {

const VkbVulkan::Instance* instance = nullptr;
std::mutex mutex; ///< the command buffer, the pool and the ring
vk::Semaphore timeline{};
// COORD-1212-bazzite C5b: the coordination compute queue's own timeline; units routed to it are done only when both timelines passed them. CompletedValue (and
// so every lifetime in the backend) never passes a routed unit's value before its compute work is done: SafeCompleted.
vk::Semaphore compute_timeline{};
bool route_ready = false;          ///< the queue and its timeline exist
bool route_same_family = false;    ///< the compute queue is a queue of the graphics family (no ownership transfers)
u32 route_family = ~0u;
std::atomic<bool> route_active{false};  ///< routed units not seen complete yet, or compute-owned resources not joined yet
std::atomic<bool> route_join_request{false}; ///< the game's graphics submit: the owner joins everything at its next graphics submission
std::atomic<bool> route_failed{false};
std::mutex route_mutex;
std::deque<std::pair<u64, u64>> routed_pending; ///< (route_mutex) (graphics value, compute value) of routed units whose compute work may still run
u64 ComputeDone() {
    return route_ready ? instance->GetDevice().getSemaphoreCounterValue(compute_timeline).value : 0;
}
// The game's async compute (its queues 3, 4 and 5 in turn: particles, fog, wetness; the console ran it beside the picture) on a queue of its own, TLG_ASYNC_LANE=1 at start and
// /test_delay?async_lane=1. As with the query lane a submission keeps its place and value in the stream (an empty submission there); its work goes to the other queue, behind
// the newest work it really depends on, and later work of the picture waits only for the newest unit of it that it depends on
bool async_started = false;               ///< (Init) there is such a queue
vk::Semaphore async_timeline{};
std::atomic<u32> async_out{0};            ///< units on their way or running
std::atomic<bool> async_used{false};      ///< there was one
std::deque<std::pair<u64, u64>> async_pending; ///< (route_mutex) (stream value, ticket) of units that may still run
std::atomic<u64> c_async_units{0}, c_async_jobs{0}, c_async_waits{0}, c_async_free{0}, c_async_joins{0}, c_async_unknown{0};
std::array<std::atomic<u64>, 6> c_async_refused{};
u64 AsyncDone() {
    return async_started ? instance->GetDevice().getSemaphoreCounterValue(async_timeline).value : 0;
}
bool AsyncOn();
/// The ticket that must be done before stream value `value` and all in front of it count as done (0: none)
u64 AsyncNeededFor(u64 value) {
    if (async_out.load(std::memory_order_acquire) == 0) [[likely]] {
        return 0;
    }
    std::scoped_lock lock{route_mutex};
    u64 need = 0;
    for (const auto& [v, ticket] : async_pending) {
        if (v <= value) need = std::max(need, ticket);
    }
    return need;
}
u64 SafeOfRouted();
/// The graphics timeline's value, held below the first routed unit whose compute work is not done
u64 SafeCompleted() {
    const u64 g = SafeOfRouted();
    if (async_out.load(std::memory_order_acquire) == 0) [[likely]] {
        return g;
    }
    const u64 done = AsyncDone();
    std::scoped_lock lock{route_mutex};
    while (!async_pending.empty() && async_pending.front().second <= done) {
        async_pending.pop_front();
        async_out.fetch_sub(1, std::memory_order_acq_rel);
    }
    return async_pending.empty() ? g : std::min(g, async_pending.front().first - 1);
}
u64 SafeOfRouted() {
    const u64 g = instance->GetDevice().getSemaphoreCounterValue(timeline).value;
    if (!route_active.load(std::memory_order_acquire)) [[likely]] {
        return g;
    }
    std::scoped_lock lock{route_mutex};
    if (routed_pending.empty()) {
        return g;
    }
    const u64 c = ComputeDone();
    while (!routed_pending.empty() && routed_pending.front().second <= c) {
        routed_pending.pop_front();
    }
    return routed_pending.empty() ? g : std::min(g, routed_pending.front().first - 1);
}
/// The compute value that must be done before graphics value `value` counts as done (0: none)
u64 ComputeNeededFor(u64 value) {
    if (!route_active.load(std::memory_order_acquire)) [[likely]] {
        return 0;
    }
    std::scoped_lock lock{route_mutex};
    u64 need = 0;
    for (const auto& [v, cv] : routed_pending) {
        if (v <= value) {
            need = std::max(need, cv);
        }
    }
    return need;
}
// exp-shadow-scene: the query lane. A submission of it keeps its stream value (lifetimes: routed_pending, as any routed unit's) and runs on the compute queue; its value
// on the graphics queue is an empty submission
constexpr u8 LaneQueue = 1, LaneTestQueue = 55; ///< the game's queue of the physics queries; the self-test's
bool lane_started = false;  ///< (Init) TLG_QUERY_LANE=1 at the start and there is a compute queue: the lane could be used. Whether it is: lane_gate
render::LaneGate lane_gate;
bool dedicated_lane = false; // immutable after stream initialization
std::atomic<u64> lane_seals{};
std::atomic<u64> c_lane_first{0}; ///< runs whose question went to the driver in front of the picture's work
std::atomic<u32> lane_unsent{0}; ///< lane units opened by the resolver and not yet on the queue (from then on route_active says it)
render::Watch lane_watch;
std::condition_variable lane_sent;
std::array<std::pair<u64, u64>, 64> lane_values{}; ///< (route_mutex) the newest submissions of the lane: stream value, compute value (0: not on the queue yet)
u32 lane_values_next = 0;
std::atomic<u64> lane_last_ticket{0};
std::atomic<u64> c_lane_units{0}, c_lane_game_units{0}, c_lane_waits[3]{}, c_lane_joins{0}, c_lane_joins_free{0}, c_lane_images{0}, c_lane_behind_upload{0};
std::array<std::atomic<u64>, 10> c_lane_refused{};
std::array<std::atomic<u64>, 16> c_lane_undeclared{};
std::mutex undeclared_names_mutex;
std::map<std::string, u64> undeclared_names; ///< (report) by the job's type, which names the function it was made in
u32 Recorders();
/// Submissions note what they touch (the self-test runs, or it passed and the switch is on)
bool LaneOn() {
    return lane_started && lane_gate.Notes(Core::TestDelay::QueryLane());
}
/// The game's async compute goes to its own queue now (only while the query lane is on: that one's self-test vouches for the way both work)
bool AsyncOn() {
    return async_started && LaneOn() && Core::TestDelay::AsyncLane() != 0 && !route_failed.load(std::memory_order_relaxed);
}
/// The game's (or the self-test's) submit of `queue` may go to the lane
bool LaneMayTake(u32 queue) {
    return lane_started && (queue == LaneQueue || queue == LaneTestQueue) && lane_gate.Takes(queue == LaneTestQueue, Core::TestDelay::QueryLane());
}
std::atomic<u64> recording_generation{0}; ///< note 60: one per command buffer begun (a recycled handle is a new recording)
std::atomic<u64> next_value{0}; ///< R4a: the last timeline value handed out (a submission closed); last_value: the last one submitted
std::atomic<u64> last_value{0};

struct OwnedBuffer {
    VkBuffer buffer{};
    VmaAllocation allocation{};
    void* mapped{};
};
OwnedBuffer ring_buffer, gds_buffer, null_buffer, scratch_buffer, tick_copy_buffer;
u64 TickCopyBytes() {
    static const u64 b = [] { const char* e = std::getenv("TLG_VKB_TEST_TICK_COPY_MB"); return e != nullptr ? std::strtoull(e, nullptr, 10) << 20 : 0ull; }();
    return b;
}
std::atomic<u64> c_tick_copies{0};
// V4h staging: a device ring the submissions' read-only in-place ranges are copied into
OwnedBuffer stage_buffer;
constexpr u64 StageBytes = 512ull << 20, StageMaxRange = 8ull << 20;
u64 stage_head = 0;
struct StageKey {
    u64 handle, offset, size;
    bool operator==(const StageKey&) const = default;
};
struct StageKeyHash {
    size_t operator()(const StageKey& k) const noexcept {
        return std::hash<u64>{}(k.handle * 0x9E3779B97F4A7C15ull ^ k.offset * 0xC2B2AE3D27D4EB4Full ^ k.size);
    }
};
struct StageRegion {
    u64 begin, end, value;
    u64 seq{}; ///< (C3) registration order: the regions are kept in it, so a segment finds its own by binary search
};
u64 stage_seq = 0; ///< (stage_mutex)
std::deque<StageRegion> stage_in_flight; ///< R4a: registered at the copy, in ring order, with the value of the submission that carries it
std::mutex stage_mutex; ///< R4a: the staging ring, its regions and its stamps (several recording threads)
std::atomic<u64> c_stage_ring{0}, c_stage_ring_bytes{0}; ///< R3 census: copies whose source is the frame ring
std::atomic<u64> c_stage_own_overlap{0};
std::atomic<u64> c_staged{0}, c_staged_bytes{0}, c_stage_reused{0}, c_stage_written{0}, c_stage_too_big{0}, c_stage_waits{0};
std::atomic<u64> c_stage_covered{0}, c_stage_merged{0}, c_stage_merge_too_big{0}; ///< issue 111: reads inside a staged region, copies that took in overlapping regions, unions over the size limit
// V5b occlusion queries
constexpr u32 QuerySlots = 2048;
vk::QueryPool occlusion_pool{};
struct QuerySlot {
    u64 address{};
    u64 value{}; ///< the timeline value of the submission that ended it
    bool pending{};
    bool cut{};     ///< D4-10: ended at a submission's end while the engine's query goes on (its count is part of the interval's)
    bool chained{}; ///< D4-10: begun at the next submission's start to carry an interval on (its answer adds the earlier parts)
};
/// D4-10 (open-items.md): the engine's occlusion query counts every draw between its begin and its end, whatever is submitted in between (on PS4 the Z pass
/// counters are dumped at both ends, across submits). A Vulkan query lives in one command buffer, so an interval cut by a submission goes on in a new query at
/// the next submission's start; the block is "seen" when any part was. LEGACY(query_cut): TLG_LEGACY_QUERY_CUT=1 ends the query at the submit (a part count).
bool QueryCarryOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_LEGACY_QUERY_CUT"); return !(e != nullptr && e[0] == '1'); }();
    return on;
}
std::unordered_map<u64, bool> query_chain_seen; ///< D4-10: per block, "seen" so far over the cut parts of its open interval (blocks_mutex)
std::atomic<u64> c_q_carried{0}, c_q_chained_answers{0};
std::array<std::atomic<u64>, 3> c_q_carried_by{}; ///< D4-10: submissions closed inside a query, by who asked for the submit (other, graphics, async compute)
std::array<QuerySlot, QuerySlots> query_slots{};
u32 query_next = 0;
struct QueryBlock {
    u64 base{};
    u32 pairs{8};
    bool answered{};
};
std::mutex blocks_mutex;
std::unordered_map<u64, QueryBlock> query_blocks;
std::atomic<u64> c_q_begun{0}, c_q_ended{0}, c_q_seen{0}, c_q_hidden{0}, c_q_nested{0}, c_q_dropped{0}, c_q_cut_by_submit{0}, c_q_first{0}, c_q_unmatched_end{0};
constexpr u64 QueryValidBit = 1ull << 63, PlainlyVisible = 0x2FFFFFFull;
void WriteAnswerLocked(u64 address, bool seen) {
    QueryBlock& block = query_blocks[address];
    block.base += 2 * PlainlyVisible;
    auto* words = reinterpret_cast<u64*>(address);
    for (u32 pair = 0; pair < block.pairs; ++pair) {
        words[2 * pair + 1] = ((block.base + (seen ? PlainlyVisible : 0)) & ~QueryValidBit) | QueryValidBit;
    }
    for (u32 pair = 0; pair < block.pairs; ++pair) {
        words[2 * pair] = (block.base & ~QueryValidBit) | QueryValidBit;
    }
}
bool StageOn() {
    // default on since 2026-11-14 (gameplay 58.6 -> 84.2 fps); =0 LEGACY(vkb_stage): read in place over the bus
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_STAGE"); return e == nullptr || e[0] != '0'; }();
    return on;
}
/// Issue 111: a staged read reuses this submission's copy of the memory around it, not only a copy of the very same range. All copies of a submission run in front
/// of it, so a covering copy holds the same bytes as a copy of its own. =0 LEGACY(vkb_stage_merge): a copy is reused only for the same offset and size.
bool StageMergeOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_STAGE_MERGE"); return e == nullptr || e[0] != '0'; }();
    return on;
}
bool HostScratchOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_HOST_SCRATCH"); return e != nullptr && e[0] == '1'; }();
    return on;
}
} // namespace
bool HostCacheOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_HOST_CACHE"); return e != nullptr && e[0] == '1'; }();
    return on;
}
namespace {
OwnedBuffer cache_arena;
bool NoPassBarrier() {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_NO_PASS_BARRIER"); return e != nullptr && e[0] == '1'; }();
    return on;
}
constexpr u64 RingBytes = 64ull << 20;
/// C6a (D24): the ring in sections. Per section: the owners (jobs not recorded yet, recordings not submitted yet) that pin it, and the highest value its data
/// was submitted with. A section is entered again (its data overwritten) only when nothing pins it and that value is done; a section still needed is skipped.
constexpr u64 RingSection = 1ull << 20;
constexpr u32 RingSections = static_cast<u32>(RingBytes / RingSection);
static_assert(RingSections <= 64, "one bit per section in RingPins");
std::array<std::atomic<u32>, RingSections> ring_unsub{};
std::array<std::atomic<u64>, RingSections> ring_value{};
/// C8 guest ring: the same per section (one bit per section in RingPins::guest; 64 sections at most)
constexpr u32 GuestSections = 64;
std::array<std::atomic<u32>, GuestSections> guest_unsub{};
std::array<std::atomic<u64>, GuestSections> guest_value{};
std::atomic<u64> c_guest_pins{0}, c_guest_value_waits{0}, c_guest_pins_released{0};
u32 ring_cur_sec = ~0u; ///< (ring_mutex) the section the head is in
std::atomic<u64> c_ring_skips{0}, c_ring_value_waits{0}, c_ring_full_waits{0}, c_ring_forced{0}, c_ring_pins_released{0}, c_ring_pins_retaken{0};
u64 ring_head = 0;
u64 frame_ring_bytes = 0;
/// V4d: what the commands since the last barrier wrote and read, by handle (ranges; more than 32 ranges of one handle merge into one)
using RangeSet = render::Outstanding; ///< (kinds of work: Agent bits; exp-shadow-scene: render_core/hazards.h)
constexpr u8 EveryKind = 7;
RangeSet frame_written; ///< V4i: engine memory our GPU work wrote in place this frame
std::mutex frame_written_mutex; ///< R4a: noted by the recording threads
std::mutex ring_mutex; ///< V4g: the host ring (filled where calls are resolved, reset at the submit)
thread_local std::vector<Transition> pending_transitions;
thread_local Splice* t_sink = nullptr; ///< P1: this thread's jobs go into a placeholder
/// C8 rev. 3 (StageBegin): this thread's privately staged jobs (in the order made)
struct Stage {
    bool active{};
    bool split{};
    std::vector<std::unique_ptr<Job>> jobs;
};
thread_local Stage t_stage;
std::atomic<u64> c_stage_begun{0}, c_stage_refused{0}, c_stage_commits{0}, c_stage_commit_jobs{0}, c_stage_into_sink{0}, c_stage_discards{0},
    c_stage_discard_jobs{0}, c_stage_split{0}, c_stage_transitions_returned{0}, c_stage_most{0};
std::atomic<u64> c_splices{0}, c_splice_jobs{0}, c_splice_waits{0}, c_splice_wait_us{0};
std::array<std::atomic<u64>, 16> c_splice_wait_us_by{}, c_splice_by{}; ///< census: the wait and the placeholders by Splice::label
/// note 60: the hand-over from the engine's threads to the recording thread is a lock-free multi-producer queue (Vyukov's intrusive MPSC: a producer links its job
/// with one atomic exchange, call order kept); the recorder is woken only when it sleeps, and the flip's Drain waits on an idle counter. Before: a mutex, a deque and
/// two condition variables, locked and notified per job by both threads (note 59: about 9 % of the render thread in lock waits and SRW locks).
struct StubJob final : Job {
    void Run(vk::CommandBuffer) override {}
};
StubJob queue_stub;
std::atomic<Job*> queue_head{&queue_stub}; ///< producers: the newest job
Job* queue_tail = &queue_stub;              ///< the recorder only: the oldest
std::atomic<u64> queue_size{0};
std::atomic<bool> recorder_sleeping{false}, job_running{false};
std::atomic<u64> recorder_idle_gen{0};
void QueuePush(Job* j) {
    j->queue_next.store(nullptr, std::memory_order_relaxed);
    Job* prev = queue_head.exchange(j, std::memory_order_acq_rel);
    prev->queue_next.store(j, std::memory_order_release);
}
/// The recorder: the oldest job, or null (empty, or a producer between its exchange and its link: the caller tries again)
Job* QueuePop() {
    Job* tail = queue_tail;
    Job* next = tail->queue_next.load(std::memory_order_acquire);
    if (tail == &queue_stub) {
        if (next == nullptr) {
            return nullptr;
        }
        queue_tail = next;
        tail = next;
        next = next->queue_next.load(std::memory_order_acquire);
    }
    if (next != nullptr) {
        queue_tail = next;
        return tail;
    }
    if (tail != queue_head.load(std::memory_order_acquire)) {
        return nullptr; // a producer is linking
    }
    QueuePush(&queue_stub);
    next = tail->queue_next.load(std::memory_order_acquire);
    if (next != nullptr) {
        queue_tail = next;
        return tail;
    }
    return nullptr;
}
thread_local bool on_recorder = false;
thread_local bool t_on_pool = false; ///< C5f: a graph pool thread
thread_local Job* t_preparing = nullptr; ///< issue 111: the job whose Prepare runs now on the resolver (CopyInStream goes with it)
thread_local bool t_in_locked_run = false; ///< issue 111: a locked job's Run on this recording thread (its lock held, its command buffer begun)
std::atomic<u64> c_copies_first{0}, c_copies_first_mb{0}, c_copies_first_in_run{0}, c_copies_first_own_job{0};
std::atomic<u64> c_jobs{0}, c_job_waits_full{0}, c_drains{0}, c_drain_us{0}, c_jobs_most{0};
/// note 45: the recording thread's time: running jobs by kind (unlocked jobs = submits under "submit"), asleep on an empty queue, and the producers' enqueue
std::atomic<u64> c_rec_run_ns[static_cast<u32>(Work::Count) + 1]{}, c_rec_run_n[static_cast<u32>(Work::Count) + 1]{}, c_rec_sleep_ns{0}, c_rec_sleeps{0}, c_enqueue_ns{0};
std::atomic<u64> c_rec_spin_hits{0}; ///< note 82: jobs that arrived while the resolver spun (no sleep, no wake-up)
bool RecTimesOn() { static const bool on = [] { const char* e = std::getenv("TLG_VKB_TIMES"); return e != nullptr && e[0] == '1'; }(); return on; } ///< TLG_VKB_TIMES=1 only
u64 RecNs() { return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count()); }
// ---------------------------------------------------------------------------------------------------- pass trace (TLG_PASS_TRACE=1, capture only, 2026-12-12)
// Per placeholder (parallel pass): when the render thread opened it (in the frame: since the last flip drain), when a pass worker took it, its first job, the
// worker's end (and the thread cycles it used), the close, when the resolver reached it, how long it waited there, when it left, the jobs queued behind it,
// and when the submission holding its jobs went to the queue. Samples kept per label (the newest 4096), summarised in Report().
std::atomic<u64> g_trace_frame_ns{0}; ///< the end of the last flip drain
struct TraceSample {
    u64 open_in_frame, pick_lat, first_lat, worker_wall, worker_cpu, close_lat, reach_after_open, wait, leave_after_close, reach_before_close;
    u32 q_reach, q_leave, jobs;
};
struct TraceRing {
    std::vector<TraceSample> s;
    size_t next = 0;
    std::vector<u64> submit_after_leave;
    size_t next_sub = 0;
};
std::mutex trace_mutex;
std::array<TraceRing, 16> trace_rings;
struct TracePending {
    u32 label;
    u64 target, leave;
};
std::vector<TracePending> trace_pending; ///< (trace_mutex) placeholders left by the resolver whose submission is not on the queue yet
std::array<std::atomic<u64>, static_cast<u32>(Work::Count) + 1> c_trace_behind{}; ///< kinds of the jobs that were queued behind a placeholder while the resolver waited
std::atomic<u64> c_trace_behind_left{0};
double TraceCyclesPerNs() {
    static const double r = [] {
        const u64 c0 = __rdtsc();
        const auto t0 = std::chrono::steady_clock::now();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        const u64 c1 = __rdtsc();
        const double ns = static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
        return static_cast<double>(c1 - c0) / ns;
    }();
    return r;
}
u64 TraceThreadCycles() {
#ifdef _WIN32
    ULONG64 c = 0;
    QueryThreadCycleTime(GetCurrentThread(), &c);
    return c;
#else
    // C8 probe P2: the thread's CPU time (ns) in TSC cycles, the unit the trace converts with TraceCyclesPerNs (was 0 on Linux)
    timespec t{};
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
    return static_cast<u64>((static_cast<double>(t.tv_sec) * 1e9 + static_cast<double>(t.tv_nsec)) * TraceCyclesPerNs());
#endif
}
void TraceDone(Splice* sp) {
    if (!PassTraceOn() || sp->t_open == 0 || sp->t_reach == 0 || sp->t_close == 0) {
        return;
    }
    const auto d = [](u64 a, u64 b) { return b > a ? b - a : 0; };
    TraceSample t{d(sp->t_frame, sp->t_open), d(sp->t_open, sp->t_pick), d(sp->t_pick, sp->t_first), d(sp->t_pick, sp->t_wend),
                  static_cast<u64>(static_cast<double>(sp->cpu_cycles) / TraceCyclesPerNs()), d(sp->t_wend, sp->t_close), d(sp->t_open, sp->t_reach), sp->wait_ns,
                  d(sp->t_close, sp->t_leave), d(sp->t_reach, sp->t_close), sp->q_reach, sp->q_leave, sp->jobs_total};
    std::scoped_lock lock{trace_mutex};
    TraceRing& r = trace_rings[sp->label & 15];
    if (r.s.size() < 4096) {
        r.s.push_back(t);
    } else {
        r.s[r.next] = t;
    }
    r.next = (r.next + 1) % 4096;
}
/// C8 rev. 3 §5 (evidence only): when each submission value reached vkQueueSubmit2 (ring of the last 1024) and each game release (ring of the last 256)
struct GpuSubmitMark {
    u64 value{}, ns{};
};
std::mutex release_marks_mutex;
std::array<GpuSubmitMark, 1024> gpu_submit_marks{};
u64 gpu_submit_count = 0; ///< (release_marks_mutex)
std::array<ReleaseMark, 256> release_marks{};
std::array<u64, 65> release_seq{}; ///< (release_marks_mutex) per game queue: releases so far
u64 release_count = 0;             ///< (release_marks_mutex)
u64 MarkNs() {
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}
void NoteGpuSubmit(u64 value) {
    const u64 now = MarkNs();
    std::scoped_lock lock{release_marks_mutex};
    gpu_submit_marks[gpu_submit_count++ % gpu_submit_marks.size()] = {value, now};
}
void TraceSubmitted(u64 value) {
    NoteGpuSubmit(value);
    if (Core::QueryTrace::On()) {
        Core::QueryTrace::NoteQueueSubmit(value);
    }
    if (!PassTraceOn()) {
        return;
    }
    const u64 now = RecNs();
    std::scoped_lock lock{trace_mutex};
    std::erase_if(trace_pending, [&](const TracePending& p) {
        if (p.target > value) {
            return false;
        }
        TraceRing& r = trace_rings[p.label & 15];
        if (r.submit_after_leave.size() < 4096) {
            r.submit_after_leave.push_back(now > p.leave ? now - p.leave : 0);
        } else {
            r.submit_after_leave[r.next_sub] = now > p.leave ? now - p.leave : 0;
        }
        r.next_sub = (r.next_sub + 1) % 4096;
        return true;
    });
}
nlohmann::json TraceReport() {
    static constexpr const char* names[] = {"open_in_frame", "pick_latency", "first_job_after_pick", "worker_wall", "worker_cpu", "close_after_worker_end",
                                            "resolver_reach_after_open", "resolver_wait", "resolver_leave_after_close", "resolver_reached_before_close"};
    nlohmann::json out = nlohmann::json::object();
    std::scoped_lock lock{trace_mutex};
    for (u32 label = 0; label < 16; ++label) {
        const TraceRing& r = trace_rings[label];
        if (r.s.empty()) {
            continue;
        }
        nlohmann::json j = nlohmann::json::object();
        j["n"] = r.s.size();
        for (u32 m = 0; m < 10; ++m) {
            std::vector<u64> v;
            v.reserve(r.s.size());
            for (const TraceSample& t : r.s) {
                const u64* f = &t.open_in_frame;
                v.push_back(f[m]);
            }
            std::sort(v.begin(), v.end());
            double sum = 0;
            for (u64 x : v) {
                sum += static_cast<double>(x);
            }
            j[names[m]] = {{"mean_ms", sum / static_cast<double>(v.size()) / 1e6}, {"p50_ms", static_cast<double>(v[v.size() / 2]) / 1e6},
                           {"p90_ms", static_cast<double>(v[v.size() * 9 / 10]) / 1e6}};
        }
        double qr = 0, ql = 0, jobs = 0;
        for (const TraceSample& t : r.s) {
            qr += t.q_reach, ql += t.q_leave, jobs += t.jobs;
        }
        j["queued_behind_at_reach_mean"] = qr / static_cast<double>(r.s.size());
        j["queued_behind_at_leave_mean"] = ql / static_cast<double>(r.s.size());
        j["jobs_in_the_pass_mean"] = jobs / static_cast<double>(r.s.size());
        if (!r.submit_after_leave.empty()) {
            std::vector<u64> v = r.submit_after_leave;
            std::sort(v.begin(), v.end());
            j["submit_after_resolver_leave"] = {{"p50_ms", static_cast<double>(v[v.size() / 2]) / 1e6}, {"p90_ms", static_cast<double>(v[v.size() * 9 / 10]) / 1e6}};
        }
        out[std::to_string(label)] = std::move(j);
    }
    static constexpr const char* kinds[] = {"draw", "dispatch", "copy", "clear", "other", "upload", "copy_buffer", "copy_gds", "fill", "upload_initial", "upload_cpu_written", "query", "unknown"};
    nlohmann::json behind = nlohmann::json::object();
    for (u32 k = 0; k < c_trace_behind.size(); ++k) {
        if (const u64 n = c_trace_behind[k].load(); n != 0) {
            behind[k < std::size(kinds) ? kinds[k] : "other_kind"] = n;
        }
    }
    out["jobs_queued_behind_a_waiting_placeholder_by_kind"] = std::move(behind);
    out["cycles_per_ns"] = TraceCyclesPerNs();
    return out;
}
constexpr size_t MaxJobs = 16384;
render::Tally c_hazard_checks{0}, c_hazard_barriers{0}, c_begin_barriers{0};
std::atomic<u64> c_sched_step_ns{0}, c_sched_step_n{0}, c_declare_ns{0}, c_declare_n{0}; ///< C6d (D25): the submitter's scheduling step; a held segment's declaration
/// what made a barrier: [the command's kind][0 read after write, 1 write after write, 2 write after read][0 GDS, 1 null buffer, 2 other buffer, 3 image]
std::atomic<u64> c_hazard_cause[6][3][4];
bool LegacyBarriers() {
    static const bool on = [] { const char* e = std::getenv("TLG_LEGACY_VKB_BARRIERS"); return e != nullptr && e[0] == '1'; }(); // LEGACY(vkb_barriers)
    return on;
}
/// The kinds of work that touched a range overlapping `u` and that work of kind `kind` does not wait for yet (0: none)
u8 Touches(const RangeSet& set, const Use& u, u8 kind = EveryKind) {
    return set.Touching(u.handle, u.begin, u.end, kind);
}
void Note(RangeSet& set, const Use& u, u8 cls) {
    set.Note(u.handle, u.begin, u.end, cls);
}
vk::PipelineStageFlags2 StagesOf(u8 cls) {
    vk::PipelineStageFlags2 stages{};
    if (cls & 1) {
        stages |= vk::PipelineStageFlagBits2::eAllGraphics;
    }
    if (cls & 2) {
        stages |= vk::PipelineStageFlagBits2::eComputeShader | vk::PipelineStageFlagBits2::eDrawIndirect;
    }
    if (cls & 4) {
        stages |= vk::PipelineStageFlagBits2::eAllTransfer;
    }
    return stages;
}
bool FullBarriers() {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_FULL_BARRIERS"); return e != nullptr && e[0] == '1'; }();
    return on;
}
std::atomic<u64> c_narrow_barriers{0}; ///< exp-shadow-scene: of them, those that serve dispatches and copies only
std::atomic<u64> c_barrier_src[8]{}; ///< barriers by the kinds they waited for
std::atomic<u64> c_passes{0}; ///< used since the last submit (the frame before it has finished: SubmitGraphics waits for it)
VkImage null_image{};
VmaAllocation null_allocation{};
vk::ImageView null_view{};
constexpr u32 MaxStamps = 4096, StampPools = 48; // V4g: split submits keep many in flight
std::array<vk::QueryPool, StampPools> stamp_pools{};
std::array<bool, StampPools> pool_busy{}; ///< submitted and not yet read
/// R5 TLG_VKB_PASS_STATS=1: one pipeline statistics query around each timed render pass (vertex shader invocations, clipping primitives, fragment shader invocations)
constexpr u32 MaxPassStats = 1024;
std::array<vk::QueryPool, StampPools> stat_pools{};
bool PassStatsOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_PASS_STATS"); return e != nullptr && e[0] == '1'; }();
    return on;
}
std::atomic<u64> generations{0}; ///< R4a: command buffers begun (each recording thread takes the next one: its stamp pool)
std::mutex stamp_mutex; ///< R4a: the stamp pools in use and the stamped submissions
struct Segment {
    u32 stamp;
    Work work;
};
/// note 91: debugger mode: a timestamp after every draw; the draw's GPU time runs from the stamp before it in the same command buffer
struct DrawStamp {
    u32 stamp, prev;
    u64 id, vs, ps;
    u32 count, instances;
};
/// R5 meter: one render pass of the command buffer, between its two timestamps (begin before beginRendering, end after endRendering)
struct PassStamp {
    u32 begin{~0u}, end{~0u};
    u32 width{}, height{};
    u32 draws{};
    u8 kind{}; ///< 0 depth only, 1 color (1 to 3 targets), 2 g-buffer (4 or more)
    u32 flags{}, format{};
    u64 ps{};
    u32 colors{};
    u64 target{}; ///< its depth image, or its first colour image without one
    vk::Viewport viewport{};
    vk::Rect2D scissor{};
    u32 stat{~0u}; ///< R5 TLG_VKB_PASS_STATS=1: its pipeline statistics query in the pool of its command buffer
};
/// R4a (note 65): what one recording thread records into: its command pool, the command buffer of the submission it records, that buffer's pass, barrier tracking,
/// stamps, staging copies and open query. The single recorder (and every thread before the recorder starts) shares one; each R4a recording thread has its own.
struct Rec {
    RingPins ring_pins; ///< C6a (D24): the host ring sections its recording since its last submission uses
    vk::CommandPool pool{};
    vk::CommandBuffer current{};
    bool current_has_work = false;
    struct Submitted {
        u64 value;
        vk::CommandBuffer cmd;
        std::vector<std::shared_ptr<const void>> keep{};
    };
    std::vector<std::shared_ptr<const void>> keep;
    std::deque<Submitted> in_flight;
    vk::CommandBuffer stage_cmd{}; ///< the copies for `current`, submitted in front of it
    std::unordered_map<StageKey, u64, StageKeyHash> stage_map; ///< this submission's copies
    /// issue 111 (TLG_VKB_STAGE_MERGE): this submission's copies as regions that do not overlap: (buffer handle, start in it) -> (end, offset in the ring)
    std::map<std::pair<u64, u64>, std::pair<u64, u64>> stage_regions;
    u32 stage_stamp_open = ~0u;
    bool query_open = false;
    u32 query_open_index = 0;
    u64 query_open_address = 0;
    bool pass_open = false;
    Pass open_pass{};
    RangeSet written_since, read_since; ///< V4d: what the commands since the last barrier wrote and read
    bool quiet_chain = false;           ///< every write noted since the last full release came from a QuietChain shader (lantern waits)
    std::vector<std::pair<u32, u32>> chain_records; ///< exact rule: the record ranges the chain's dispatches since the last full release wrote
    std::vector<u32> chain_slots;                  ///< exact rule: the particle slots (not 0) they wrote
    RangeSet cmd_written;               ///< V4h: what this command buffer's GPU work wrote (not cleared by barriers)
    u32 stat_count = 0;
    bool stat_open = false;
    u32 stamp_count = 0;
    bool stamping = false; ///< the current command buffer has a free pool
    bool lean = true;      ///< the current command buffer's stamps are lean (decided at its begin: full with TLG_VKB_STAMPS=1 or in debugger mode, note 87)
    u64 generation = 0;
    std::vector<Segment> segments; ///< the current command buffer's: where each run of one kind of work begins (its timestamp)
    Work current_work = Work::Count;
    std::vector<PassStamp> pass_stamps; ///< the current command buffer's
    std::vector<DrawStamp> draw_stamps; ///< note 91: the current command buffer's (debugger mode)
    u32 cost_level = 0;                         ///< exp-shadow-scene: GPU costs (native_gpu_costs.h), decided at its begin
    std::vector<Core::Vkb::GpuCosts::Label> costs; ///< ... one per timestamp
    u32 last_stamp = ~0u;               ///< note 91: the newest stamp written in the current command buffer
    std::vector<vk::Image> pass_images; ///< note 91: the open pass's attachments (colours, then depth)
    u32 capture_pass = ~0u;             ///< note 91: the open pass's index in the frame capture (~0: no captured draw in it yet)
    std::vector<std::tuple<vk::Buffer, u64, u64, u32>> capture_buffers; ///< note 91: buffer ranges of captured draws, copied at the pass end (with their file index)
    u32 jobs_in_cmd = 0;
    std::unordered_set<u64> census_touched; ///< census: handles the current command buffer's commands touched
    std::vector<std::pair<u64, u64>> touched; ///< U1: (handle, generation) of what the current command buffer's commands touched (open addressing, reset by generation)
    u64 census_generation = 0;
    u64 value = 0; ///< R4a: the timeline value of the submission this thread records (0: the shared recorder, which takes the next value at its submit)
    u64 ticket = 0; ///< COORD-1212 C3: a pre-recorded segment's ticket while its value is not known (0: none)
    std::vector<u64> ticket_regions; ///< C3: seq of the staging regions registered with that ticket (given the value at the release)
    std::vector<std::function<void(u64)>> at_value; ///< what its jobs do once its value is known (WhenValue), before it is submitted
    u32 chunk_index = 0;  ///< C4: parts of this submission already handed to the owner (a part never goes twice)
    u32 chunk_weight = 0; ///< C4: draws recorded since the last part
    bool chunk_held_noted = false; ///< C4: the not-released hold was counted for this part
    Core::Vkb::Coord::Footprint fp; ///< C5a: what this submission's GPU work declared so far (all its parts), while footprints are on
    bool route = false; ///< C5b: recorded for the compute queue (its pool is of the compute queue's family; no stamps; barriers in compute / transfer stages)
    u8 game_queue = 0xff; ///< C5b: a pre-recorded segment's game queue
    bool lane = false;         ///< exp-shadow-scene: the query lane's recording (route and pool_compute with it): what it touches is watched from now on
    bool lane_image = false;   ///< ... and it used an image: it goes the routed units' way (ownership transfer, behind everything)
    bool aside = false;        ///< the recording of the game's async compute for its own queue (route and pool_compute with it)
    render::Touches touches;   ///< exp-shadow-scene: what it did to memory the lane uses
    u32 touch_calls = 0;
    bool pool_compute = false; ///< C5b: `pool` is of the compute queue's family (its command buffers may go to the compute queue only, and only they may)
};
Rec shared_rec;
thread_local Rec* t_rec = &shared_rec;
thread_local u32 t_in_run = 0;      ///< C6a (D24): inside RunJob (a recording owns what the ring hands out)
thread_local RingPins t_pending_pins; ///< C6a (D24): ring data made outside a recording (a texture upload), for the next job this thread enqueues
/// C6a (D24): who owns ring data handed out now: the recording, on a recording thread or inside a job's recording; else the next job this thread enqueues
RingPins& RingOwner() {
    return t_in_run != 0 || on_recorder ? t_rec->ring_pins : t_pending_pins;
}
void PinSection(RingPins& p, u32 s) {
    const u64 bit = 1ull << s;
    if ((p.mask & bit) == 0) {
        p.mask |= bit;
        ring_unsub[s].fetch_add(1, std::memory_order_seq_cst);
    }
}
template <typename F>
void ForEachPin(u64 mask, F&& f) {
    while (mask != 0) {
        const u32 s = static_cast<u32>(std::countr_zero(mask));
        mask &= mask - 1;
        f(s);
    }
}
/// `src`'s pins become `dst`'s (a pin both hold counts once)
void MergePins(RingPins& dst, RingPins& src) {
    if (&dst == &src || (src.mask == 0 && src.guest == 0)) {
        return;
    }
    ForEachPin(src.mask, [&](u32 s) {
        if ((dst.mask & (1ull << s)) != 0) {
            ring_unsub[s].fetch_sub(1, std::memory_order_seq_cst);
        }
    });
    ForEachPin(src.guest, [&](u32 s) {
        if ((dst.guest & (1ull << s)) != 0) {
            guest_unsub[s].fetch_sub(1, std::memory_order_seq_cst);
        }
    });
    dst.mask |= src.mask, dst.guest |= src.guest;
    src.mask = 0, src.guest = 0;
}
/// (SubmitLocked) the recording's pins end: its sections are free once `value` is done
void ConvertPins(RingPins& p, u64 value) {
    const auto convert = [value](std::atomic<u64>& slot, std::atomic<u32>& unsub) {
        for (u64 v = slot.load(std::memory_order_relaxed); value > v && !slot.compare_exchange_weak(v, value, std::memory_order_seq_cst);) {
        }
        unsub.fetch_sub(1, std::memory_order_seq_cst);
    };
    ForEachPin(p.mask, [&](u32 s) { convert(ring_value[s], ring_unsub[s]); });
    ForEachPin(p.guest, [&](u32 s) { convert(guest_value[s], guest_unsub[s]); });
    p.mask = 0, p.guest = 0;
}
/// COORD-1212 C3: tickets stand for the value of a pre-recorded segment until its release (TicketBase + segment id; ticket_values: its value, 0 until known)
constexpr u64 TicketBase = 1ull << 62;
std::array<std::atomic<u64>, 8192> ticket_values{};
thread_local bool t_ticket_ok = false; ///< the caller of RecValue takes a ticket (a lifetime it resolves later)
struct PrerecSegment;
/// (resolver) C3: the segment of each held token, with its id. The id is kept here, not read through the pointer: the first release of a
/// segment lets its lane submit and delete it while its other tokens are still in this map (use after free; glibc reuses the freed
/// block's first 16 bytes, where id and lane are, so the old by-id check crashed on Linux: lanes[garbage]; 2026-12-14)
struct TokenSeg {
    PrerecSegment* seg;
    u64 id;
};
std::unordered_map<const void*, TokenSeg> token_segment;
/// (resolver) per segment id: its tokens not released yet, and its value once released. Only the first release reads the segment.
struct SegTokens {
    u32 left = 0;
    u32 query_seq = 0;
    bool released = false;
    u64 value = 0;
};
std::unordered_map<u64, SegTokens> seg_tokens;
std::atomic<u64> c_prerec_ticket_uses{0}, c_prerec_value_unhandled{0}, c_prerec_stage_skipped{0};
std::atomic<u64> c_prerec_jobs{0}, c_prerec_segments{0}, c_prerec_old_way{0}, c_prerec_cut_queue{0}, c_prerec_cut_mark{0}, c_prerec_cut_submit{0}, c_prerec_cut_old{0},
    c_prerec_cut_cap{0}, c_prerec_released{0}, c_prerec_submit_wait_us{0}, c_prerec_open_query_at_release{0}, c_prerec_rec_us{0};
std::atomic<u64> c_prerec_cut_route{0}; ///< C5b: a segment ended where the compute route changes (routable work and other work are never in one segment)
std::array<std::atomic<u64>, 6> c_prerec_old_by{}; ///< C3: held the old way because: 0 query job, 1 inside an open query, 2 no_prerecord, 3 not locked / placeholder / token, 4 debugger mode, 5 other
thread_local bool t_no_prerecord_next = false, t_order_only_next = false;
void PrerecClose(std::atomic<u64>& why); ///< C3 (resolver): the open segment ends
void PrerecFlush(); ///< C3 (resolver): posted items go to their lanes now
render::InTurn<std::function<void()>> in_turn; ///< what runs right behind a submission (InTurn)
std::atomic<u64> c_turns_asked{0}, c_turns_done{0}, c_turns_at_once{0}, c_turns_us{0}, c_turns_waited{0}, c_turns_waited_us{0};
thread_local u64 t_through = 0; ///< while such a step runs: the submission it runs behind (it is on the queue, the next one is not let on yet)
void RunInTurn(const std::function<void()>& then) {
    const auto t0 = std::chrono::steady_clock::now();
    then();
    c_turns_us.fetch_add(static_cast<u64>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count()), std::memory_order_relaxed);
    c_turns_done.fetch_add(1, std::memory_order_release);
    c_turns_done.notify_all();
}
/// The submissions up to `value` are on the queue: what belongs right behind them runs, then the next one may go
void PublishThrough(u64 value) {
    t_through = value;
    in_turn.Through(value, RunInTurn);
    t_through = 0;
    last_value.store(value, std::memory_order_release);
    last_value.notify_all();
}
/// the timeline value the command buffer being recorded will signal
u64 RecValue() {
    if (t_rec->value == 0 && t_rec->ticket != 0) [[unlikely]] { // C3: recorded ahead, its value comes at the release
        (t_ticket_ok ? c_prerec_ticket_uses : c_prerec_value_unhandled).fetch_add(1, std::memory_order_relaxed); // (unhandled must stay 0: such a job is excluded)
        return t_rec->ticket;
    }
    return t_rec->value != 0 ? t_rec->value : next_value.load(std::memory_order_relaxed) + 1;
}
u64 ResolveTicket(u64 v) {
    if (v < TicketBase) {
        return v;
    }
    const u64 r = ticket_values[(v - TicketBase) & 8191].load(std::memory_order_acquire);
    return r != 0 ? r : ~0ull;
}
/// COORD-1212-bazzite C5a: footprints are collected while the scheduler or the compute route is on
bool FootprintsOn() {
    return Core::Vkb::Coord::Sched() != 0 || Core::Vkb::Coord::ComputeRoute() || t_rec->route || // (a routed recording always: its ownership transfers need it)
           Core::Vkb::Coord::LateWrite::On();                                                    // (C6a: the late-write audit reads the recorded uses)
}
render::Tally c_publish_ns{0}, c_publish_n{0}; ///< C6d (D25): held jobs' publication into their segment's declaration (resolver)
std::atomic<u64> c_fp_calls{0}, c_fp_uses{0}, c_fp_sampled_ns{0}, c_fp_sampled{0}; ///< C6d (D25): footprint collection while recording (1 call in 64 timed)
thread_local u32 t_fp_tick = 0;
void NoteFootprint(std::span<const Use> uses, u8 agents) {
    const bool timed = (++t_fp_tick & 63) == 0;
    const u64 t0 = timed ? RecNs() : 0;
    for (const Use& u : uses) {
        t_rec->fp.Add(u.handle, u.begin, u.end, u.write, agents, u.image);
    }
    if (timed) {
        c_fp_sampled_ns.fetch_add(RecNs() - t0, std::memory_order_relaxed), c_fp_sampled.fetch_add(1, std::memory_order_relaxed);
        c_fp_calls.fetch_add(64, std::memory_order_relaxed), c_fp_uses.fetch_add(uses.size() * 64, std::memory_order_relaxed);
    }
}
/// exp-shadow-scene: every place where recorded GPU work says what it uses (Hazard, UsePass, StageRead)
void NoteTouches(std::span<const Use> uses) {
    if (!lane_started) {
        return;
    }
    Rec& r = *t_rec;
    ++r.touch_calls;
    if (!r.lane && !r.aside && !LaneOn()) {
        r.touches.unknown = true; // (switched off live: nothing is noted)
        return;
    }
    r.touches.Open(lane_watch.Places());
    for (const Use& u : uses) {
        if (u.handle == 0) {
            continue;
        }
        if (u.image) {
            if (r.lane) {
                r.lane_image = true;
            } else if (r.aside) { // (an image is one place, known by its handle: no two share memory)
                lane_watch.NoteLane(r.touches, u.handle, 0, ~0ull, u.write);
            } else if (async_started) {
                lane_watch.Note(r.touches, u.handle, 0, ~0ull, u.write);
            }
        } else if (r.lane || r.aside) {
            lane_watch.NoteLane(r.touches, u.handle, u.begin, u.end, u.write);
        } else {
            lane_watch.Note(r.touches, u.handle, u.begin, u.end, u.write);
        }
    }
}
void FullBarrierLocked(vk::CommandBuffer cmd) {
    const vk::MemoryBarrier2 barrier{.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands, .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
                                     .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands, .dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite};
    cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &barrier});
    if (Core::Vkb::CoordTrace::Armed()) [[unlikely]] {
        Core::Vkb::CoordTrace::Ev(Core::Vkb::CoordTrace::Checked, Core::Vkb::CoordTrace::Current(), 7u | 7u << 8 | 1u << 25);
    }
    t_rec->written_since.Clear(render::cheap::On(512));
    t_rec->read_since.Clear(render::cheap::On(512));
    t_rec->quiet_chain = true; // nothing is outstanding
    t_rec->chain_records.clear();
    t_rec->chain_slots.clear();
}
struct PassKey {
    u8 kind;
    u32 width, height;
    bool operator==(const PassKey&) const = default;
};
struct PassKeyHash {
    size_t operator()(const PassKey& k) const noexcept {
        return (static_cast<size_t>(k.kind) << 40) ^ (static_cast<size_t>(k.width) << 20) ^ k.height;
    }
};
struct PassTotal {
    u64 ns{}, passes{}, draws{};
    u64 vs{}, prims{}, fs{}, counted{}; ///< TLG_VKB_PASS_STATS=1: vertex shader invocations, primitives that reached the rasterizer, fragment shader invocations; passes counted
};
std::unordered_map<PassKey, PassTotal, PassKeyHash> pass_totals; ///< finished passes by kind and size (under the stream lock)
struct Submitted {
    u64 value, generation;
    u32 pool, count;
    std::vector<Segment> segments; ///< closed by the stamp at index count - 1 (written at the submit)
    std::vector<PassStamp> passes;
    bool lean = true;
    std::vector<DrawStamp> draws;
    u32 cost_level = 0;
    std::vector<Core::Vkb::GpuCosts::Label> costs;
};
constexpr u32 WorkKinds = static_cast<u32>(Work::Count);
constexpr const char* WorkNames[WorkKinds] = {"draws", "dispatches", "copies_texture", "clears", "other", "uploads_first_bind", "copies_buffer", "copies_gds", "fills",
                                              "uploads_initial", "uploads_unmap"};
std::array<std::atomic<u64>, WorkKinds> work_bytes{}, work_jobs{};
bool IsCopyKind(Work w) {
    return w == Work::Copy || w == Work::CopyBuffer || w == Work::CopyGds || w == Work::Fill;
}
bool IsUploadKind(Work w) {
    return w == Work::Upload || w == Work::UploadInitial || w == Work::UploadCpuWritten;
}
constexpr u64 WorkWindow = 500; ///< finished submissions per window of the per-kind report
std::array<u64, WorkKinds> work_ns{}, work_window_ns{}, work_last_window_ns{};
u64 work_window_first_ns = 0, work_window_last_ns = 0, work_last_window_span_ns = 0; ///< GPU clock: the window's first stamp and last end
u64 work_total_ns = 0, work_window_total_ns = 0, work_last_window_total_ns = 0, work_submits = 0, work_window_submits = 0, work_window_max_ns = 0, work_last_window_max_ns = 0;
std::deque<Submitted> stamped;
double stamp_period_ns = 1.0;
// V4l meter: the staging command buffer's own GPU time (it is submitted in front of the stamped one, so the per-kind meter never saw it)
constexpr u32 StageStampPairs = 512;
vk::QueryPool stage_stamp_pool{};
u32 stage_stamp_next = 0;
struct StageStamped {
    u64 value;
    u32 index;
};
std::deque<StageStamped> stage_stamped;
u64 stage_gpu_ns_total = 0, stage_gpu_timed = 0;

std::atomic<u64> c_submits{0}, c_empty_submits{0}, c_waits{0}, c_wait_us_total{0}, c_ring_bytes{0}, c_ring_wraps{0}, c_ring_overrun{0}, c_wait_ms_max{0};

bool MakeBuffer(u64 size, VkBufferUsageFlags usage, bool host, OwnedBuffer& out) {
    VkBufferCreateInfo ci{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size, .usage = usage, .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    instance->ShareBuffer(ci);
    VmaAllocationCreateInfo alloc{};
    alloc.usage = host ? VMA_MEMORY_USAGE_AUTO_PREFER_HOST : VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    if (host) {
        alloc.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
    }
    VmaAllocationInfo info{};
    if (vmaCreateBuffer(instance->GetAllocator(), &ci, &alloc, &out.buffer, &out.allocation, &info) != VK_SUCCESS) {
        return false;
    }
    out.mapped = info.pMappedData;
    return true;
}

u64 SubmitLocked(bool partial = false);
void MakePool() {
    if (!t_rec->pool) {
        t_rec->pool = instance->GetDevice().createCommandPool({.flags = vk::CommandPoolCreateFlagBits::eResetCommandBuffer, .queueFamilyIndex = instance->GetGraphicsQueueFamilyIndex()}).value;
    }
}
vk::CommandBuffer Begin() {
    if (!t_rec->current) {
        MakePool();
        const vk::CommandBufferAllocateInfo ai{.commandPool = t_rec->pool, .level = vk::CommandBufferLevel::ePrimary, .commandBufferCount = 1};
        t_rec->current = instance->GetDevice().allocateCommandBuffers(ai).value[0];
        (void)t_rec->current.begin(vk::CommandBufferBeginInfo{.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
        recording_generation.fetch_add(1, std::memory_order_relaxed); // note 60: the draw state cache starts over
        if (lane_started) {
            t_rec->touches.Open(lane_watch.Places());
        }
        t_rec->generation = generations.fetch_add(1, std::memory_order_relaxed) + 1;
        const u32 pool = static_cast<u32>(t_rec->generation % StampPools);
        static const bool no_stamps = [] { const char* e = std::getenv("TLG_VKB_NO_STAMPS"); return e != nullptr && e[0] == '1'; }(); // kill-experiment: no GPU timestamps
        {
            std::scoped_lock stamp_lock{stamp_mutex};
            t_rec->stamping = !no_stamps && !t_rec->route && stamp_pools[pool] && !pool_busy[pool]; // (C5b: none on the compute queue)
            if (t_rec->stamping) {
                pool_busy[pool] = true; // R4a: taken now (a second recording thread must not begin in it); its stamps are read after the submission
            }
        }
        if (t_rec->stamping) {
            t_rec->current.resetQueryPool(stamp_pools[pool], 0, MaxStamps);
            if (stat_pools[pool]) {
                t_rec->current.resetQueryPool(stat_pools[pool], 0, MaxPassStats);
            }
        }
        t_rec->cost_level = t_rec->stamping ? Core::Vkb::GpuCosts::Level() : 0;
        t_rec->costs.clear();
        t_rec->lean = !StampsForcedFull() && !Core::FrameWalk::DebuggerMode() && t_rec->cost_level == 0; // note 87: debugger mode records full GPU stamps (one relaxed load otherwise)
        t_rec->stamp_count = 0;
        t_rec->stat_count = 0;
        t_rec->stat_open = false;
        t_rec->segments.clear();
        t_rec->pass_stamps.clear();
        t_rec->draw_stamps.clear();
        t_rec->last_stamp = ~0u;
        t_rec->current_work = Work::Count;
        t_rec->cmd_written.Clear(render::cheap::On(512));
        // V4d: what earlier submissions (the upload batch, the frame before) wrote is visible to this one
        if (t_rec->ticket != 0 && Core::TestDelay::SegBarrierOff()) [[unlikely]] {
            // KILL EXPERIMENT only (/test_delay?seg_barrier_off=1, never a default, results may be wrong): a pre-recorded segment starts without the full barrier;
            // only the tracking is reset (as the barrier would), so its own hazards are still covered inside it. Bounds the GPU cost of those barriers.
            t_rec->written_since.Clear(render::cheap::On(512));
            t_rec->read_since.Clear(render::cheap::On(512));
            t_rec->quiet_chain = true;
            t_rec->chain_records.clear();
            t_rec->chain_slots.clear();
        } else {
            FullBarrierLocked(t_rec->current);
        }
        c_begin_barriers.fetch_add(1, std::memory_order_relaxed);
    }
    return t_rec->current;
}

u32 StampLocked(vk::CommandBuffer cmd);

void MarkWork(vk::CommandBuffer cmd, Work work) {
    if (work == t_rec->current_work) {
        return;
    }
    // note 32: the kind is kept whether or not a stamp is written; Hazard takes the stages its barriers wait for from it (lean stamps left it stale: a compute
    // write could be noted as graphics, and a later barrier then waited for the graphics stages only)
    t_rec->current_work = work;
    if (!t_rec->stamping || (StampsLean() && !t_rec->segments.empty())) {
        return; // lean: the first segment runs to the submission's end stamp
    }
    const u32 stamp = StampLocked(cmd);
    if (stamp != ~0u) {
        t_rec->segments.push_back({stamp, work});
    }
}

void Collect() {
    const u64 done = SafeCompleted(); // (C5b: a routed unit's command buffers and staging live until its compute work is done)
    while (!t_rec->in_flight.empty() && t_rec->in_flight.front().value <= done) {
        instance->GetDevice().freeCommandBuffers(t_rec->pool, t_rec->in_flight.front().cmd);
        t_rec->in_flight.pop_front();
    }
}

} // namespace

/// D24: an owner goes away with pins. During recording (a job recorded, then deleted on its recording thread, or a batch's draws): its data went into the
/// recording, which keeps them. Otherwise its data was never recorded: free.
RingPins::~RingPins() {
    if (mask == 0 && guest == 0) {
        return;
    }
    if ((t_in_run != 0 || on_recorder) && &t_rec->ring_pins != this && &t_pending_pins != this) {
        MergePins(t_rec->ring_pins, *this);
        return;
    }
    if (mask != 0) {
        ForEachPin(mask, [](u32 s) { ring_unsub[s].fetch_sub(1, std::memory_order_seq_cst); });
        c_ring_pins_released.fetch_add(1, std::memory_order_relaxed);
    }
    if (guest != 0) {
        ForEachPin(guest, [](u32 s) { guest_unsub[s].fetch_sub(1, std::memory_order_seq_cst); });
        c_guest_pins_released.fetch_add(1, std::memory_order_relaxed);
    }
    mask = 0, guest = 0;
}

void RegisterCoordSelfTest();
nlohmann::json PublicationReport();
void Init(const VkbVulkan::Instance& instance_) {
    std::scoped_lock lock{mutex};
    if (instance != nullptr) {
        return;
    }
    instance = &instance_;
    const vk::Device device = instance->GetDevice();
    MakePool();
    const vk::SemaphoreTypeCreateInfo type{.semaphoreType = vk::SemaphoreType::eTimeline, .initialValue = 0};
    timeline = device.createSemaphore({.pNext = &type}).value;
    Core::Vkb::Coord::Init(); // COORD-1212-bazzite: /coord
    if (instance->HasCoordComputeQueue()) { // C5b: the compute route's queue (TLG_COORD_COMPUTE_QUEUE=1 at start)
        compute_timeline = device.createSemaphore({.pNext = &type}).value;
        route_family = instance->GetCoordComputeFamily();
        route_same_family = route_family == instance->GetGraphicsQueueFamilyIndex();
        route_ready = true;
        const char* e = std::getenv("TLG_QUERY_LANE");
        lane_started = e != nullptr && e[0] == '1' && Recorders() > 1;
        const char* dedicated = std::getenv("TLG_M5_QUERY_LANE");
        dedicated_lane = lane_started && dedicated && dedicated[0] == '1';
        async_started = lane_started && !route_same_family && instance->GetAsyncLaneQueue();
        if (async_started) async_timeline = device.createSemaphore({.pNext = &type}).value;
    }
    Core::Vkb::Coord::SetComputeQueue(route_ready, route_family, route_same_family);
    RegisterCoordSelfTest();
    Core::Vkb::Coord::AddReport("c5c", PublicationReport);
    Core::Vkb::Coord::AddReport("graph", Core::Vkb::Coord::Graph::Report); // C5d-C5g
    Core::Vkb::Coord::AddReport("late_write", Core::Vkb::Coord::LateWrite::Report); // C6a
    Core::Vkb::Coord::LateWrite::Init([](u64 handle, u64 begin, u64 bytes) { return Core::Vkb::InPlaceBytes(handle, begin, bytes); }, [] { return SafeCompleted(); });
    const VkBufferUsageFlags usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    MakeBuffer(RingBytes, usage | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT, true, ring_buffer); // (G2: the indirect commands of the shadow groups ride in it too)
    MakeBuffer(64 << 10, usage, false, gds_buffer);
    MakeBuffer(64 << 10, usage, false, null_buffer);
    if (StageOn()) {
        MakeBuffer(StageBytes, usage | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT, false, stage_buffer);
    }
    if (HostCacheOn()) {
        MakeBuffer(HostCacheBytes, usage | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT, false, cache_arena);
    }
    if (TickCopyBytes() != 0) {
        MakeBuffer(2 * TickCopyBytes(), usage, false, tick_copy_buffer);
    }
    if (HostScratchOn()) {
        MakeBuffer(HostScratchBytes, usage | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT, false, scratch_buffer);
    }
    // the 1x1 image for empty image slots, kept in the general layout
    const VkImageCreateInfo ici{.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_R8G8B8A8_UNORM, .extent = {1, 1, 1},
                                .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                                .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                .sharingMode = VK_SHARING_MODE_EXCLUSIVE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    const VmaAllocationCreateInfo ialloc{.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    vmaCreateImage(instance->GetAllocator(), &ici, &ialloc, &null_image, &null_allocation, nullptr);
    Core::Vkb::Coord::NoteImage(reinterpret_cast<u64>(null_image), static_cast<u32>(vk::ImageAspectFlagBits::eColor)); // C5b
    null_view = device.createImageView({.image = vk::Image{null_image}, .viewType = vk::ImageViewType::e2D, .format = vk::Format::eR8G8B8A8Unorm,
                                        .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}}).value;
    occlusion_pool = device.createQueryPool({.queryType = vk::QueryType::eOcclusion, .queryCount = QuerySlots}).value;
    for (auto& pool : stamp_pools) {
        pool = device.createQueryPool({.queryType = vk::QueryType::eTimestamp, .queryCount = MaxStamps}).value;
    }
    if (PassStatsOn() && instance->GetPhysicalDevice().getFeatures().pipelineStatisticsQuery) {
        for (auto& pool : stat_pools) {
            pool = device.createQueryPool({.queryType = vk::QueryType::ePipelineStatistics,
                                           .queryCount = MaxPassStats,
                                           .pipelineStatistics = vk::QueryPipelineStatisticFlagBits::eVertexShaderInvocations | vk::QueryPipelineStatisticFlagBits::eClippingPrimitives |
                                                                 vk::QueryPipelineStatisticFlagBits::eFragmentShaderInvocations})
                       .value;
        }
    }
    stage_stamp_pool = device.createQueryPool({.queryType = vk::QueryType::eTimestamp, .queryCount = 2 * StageStampPairs}).value;
    stamp_period_ns = instance->GetPhysicalDevice().getProperties().limits.timestampPeriod;
    const vk::CommandBuffer cmd = Begin();
    cmd.fillBuffer(vk::Buffer{gds_buffer.buffer}, 0, VK_WHOLE_SIZE, 0);
    cmd.fillBuffer(vk::Buffer{null_buffer.buffer}, 0, VK_WHOLE_SIZE, 0);
    if (scratch_buffer.buffer) {
        cmd.fillBuffer(vk::Buffer{scratch_buffer.buffer}, 0, VK_WHOLE_SIZE, 0);
    }
    const vk::ImageMemoryBarrier2 to_general{.dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                                             .dstAccessMask = vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite,
                                             .oldLayout = vk::ImageLayout::eUndefined, .newLayout = vk::ImageLayout::eGeneral, .image = vk::Image{null_image},
                                             .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}};
    cmd.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &to_general});
    t_rec->current_has_work = true;
    (void)SubmitLocked(); // R4a: these first commands go now (the recording threads never submit the shared state)
    LOG_INFO(Render_Vulkan, "vkb: frame stream ready (ring {} MiB)", RingBytes >> 20);
}

bool Ready() {
    return instance != nullptr;
}

/// R5 census (note 34): why open passes end, [reason][0 all, 1 shadow: depth only, 2048x2048]
namespace EndWhy {
constexpr u32 Break = 0, Barrier = 1, OtherDepth = 2, OtherSize = 3, OtherColors = 4, Submit = 5, Transition = 6, Job = 7, Count = Job + static_cast<u32>(Work::Count) + 1;
} // namespace EndWhy
std::atomic<u64> c_pass_ends[EndWhy::Count][2]{};
void EndPassLocked(u32 why = EndWhy::Break) {
    if (t_rec->pass_open && t_rec->current) {
        const bool shadow = t_rec->open_pass.color_count == 0 && t_rec->open_pass.depth && t_rec->open_pass.extent.width == 2048 && t_rec->open_pass.extent.height == 2048;
        c_pass_ends[std::min<u32>(why, EndWhy::Count - 1)][0].fetch_add(1, std::memory_order_relaxed);
        if (shadow) {
            c_pass_ends[std::min<u32>(why, EndWhy::Count - 1)][1].fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (t_rec->pass_open && t_rec->current) {
        t_rec->current.endRendering();
        if (t_rec->stat_open && !t_rec->pass_stamps.empty()) {
            t_rec->current.endQuery(stat_pools[t_rec->generation % StampPools], t_rec->pass_stamps.back().stat);
        }
        t_rec->stat_open = false;
        if (!t_rec->pass_stamps.empty() && t_rec->pass_stamps.back().end == ~0u && t_rec->pass_stamps.back().begin != ~0u) {
            t_rec->pass_stamps.back().end = StampLocked(t_rec->current);
        }
        if (t_rec->capture_pass != ~0u) { // note 91: the frame capture: this pass's targets as they are after it, and the buffers its draws read
            for (u32 a = 0; a < t_rec->pass_images.size(); ++a) {
                Core::Vkb::DumpImageHandle(t_rec->current, t_rec->pass_images[a],
                                           fmt::format("capture/pass{:04}_{}{}", t_rec->capture_pass, a < t_rec->open_pass.color_count ? "color" : "depth", a));
            }
            for (const auto& [buffer, offset, range, index] : t_rec->capture_buffers) {
                Core::Vkb::DumpBuffer(t_rec->current, buffer, offset, range, fmt::format("capture/buffers/b{:05}", index));
            }
            t_rec->capture_buffers.clear();
            t_rec->capture_pass = ~0u;
        }
    }
    t_rec->pass_open = false;
}

Recording Record(Work work) {
    Recording r{std::unique_lock{mutex}, {}};
    r.cmd = Begin();
    EndPassLocked(EndWhy::Job + static_cast<u32>(work));
    MarkWork(r.cmd, work);
    t_rec->current_has_work = true;
    return r;
}

Recording RecordDraw() {
    Recording r{std::unique_lock{mutex}, {}};
    r.cmd = Begin();
    MarkWork(r.cmd, Work::Draw);
    t_rec->current_has_work = true;
    return r;
}

void BreakPass(vk::CommandBuffer) {
    EndPassLocked(EndWhy::Break);
}

bool LegacyBarriersOn() {
    return LegacyBarriers();
}

thread_local u64 hazard_tag = 0;
void SetHazardTag(u64 tag) {
    hazard_tag = tag;
}
thread_local bool t_job_async = false;
void SetJobAsync(bool async) {
    t_job_async = async;
}
/// GPU census (TLG_VKB_OVERLAP_CENSUS=1, run with one recording thread: TLG_VKB_RECORDERS=1, so the hazard checks come in stream order):
/// (1) overlap: for each run of async compute dispatches (a batch), the ranges it writes and reads; then the graphics work after it, job by job, until the first job that
///     reads or writes what the batch wrote, or writes what it read (that job and all after it depend on the batch: the rest could run beside it on a second queue);
/// (2) uploads: a CPU-written buffer copy whose destination no earlier command of its command buffer touched could move to the front of that command buffer.
namespace OverlapCensus {
bool On() {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_OVERLAP_CENSUS"); return e != nullptr && e[0] == '1'; }();
    return on;
}
struct Span {
    u64 begin{~0ull}, end{0};
};
struct Sample {
    u32 batch_dispatches{}, draw_jobs{}, dispatch_jobs{}, other_jobs{};
    bool conflict{};
    u32 conflict_kind{}; // 0 reads a batch write, 1 writes a batch write, 2 writes a batch read
    u32 conflict_work{};
    u64 conflict_tag{};
    bool conflict_image{};
};
std::mutex m;
std::unordered_map<u64, Span> written, read;
bool in_batch = false, in_prefix = false;
Sample cur;
std::vector<Sample> samples;
u64 batches = 0, big_batches = 0, big_draw_jobs = 0, big_dispatch_jobs = 0, big_other_jobs = 0, big_conflicts = 0;
u64 up_total = 0, up_front = 0, up_bytes = 0, up_front_bytes = 0;
std::unordered_set<u64> images; // handles noted as images (ImageUse: the whole range)
void Close() {
    ++batches;
    if (cur.batch_dispatches >= 50) {
        ++big_batches;
        big_draw_jobs += cur.draw_jobs;
        big_dispatch_jobs += cur.dispatch_jobs;
        big_other_jobs += cur.other_jobs;
        big_conflicts += cur.conflict ? 1 : 0;
        if (samples.size() < 64) {
            samples.push_back(cur);
        }
    }
    in_prefix = false;
}
bool Hit(const std::unordered_map<u64, Span>& set, const Use& u) {
    const auto it = set.find(u.handle);
    return it != set.end() && u.begin < it->second.end && it->second.begin < u.end;
}
// v2: per frame, every range each side wrote (a few spans per buffer, merged); each job is checked against what the other side wrote earlier in the frame
struct Spans {
    std::vector<Span> v;
    void Add(u64 b, u64 e) {
        for (Span& x : v) {
            if (b <= x.end && x.begin <= e) {
                x.begin = std::min(x.begin, b);
                x.end = std::max(x.end, e);
                return;
            }
        }
        if (v.size() < 256) {
            v.push_back({b, e});
        } else {
            v[0].begin = std::min(v[0].begin, b), v[0].end = std::max(v[0].end, e);
        }
    }
    bool Hit(u64 b, u64 e) const {
        for (const Span& x : v) {
            if (b < x.end && x.begin < e) {
                return true;
            }
        }
        return false;
    }
};
std::unordered_map<u64, Spans> fa_written, fg_written; // this frame: async writes, graphics writes
u64 frame_seen = 0;
std::atomic<u64> frame_now{0};
u64 v2_frames = 0, g_jobs = 0, g_dep = 0, g_dep_first_job = 0, a_jobs = 0, a_dep = 0, g_jobs_this = 0, g_first_dep_this = ~0ull;
std::map<u64, u64> g_dep_by_tag, a_dep_by_tag;
void NoteV2(std::span<const Use> uses, u32 work, bool async, u64 tag) {
    const u64 f = frame_now.load(std::memory_order_relaxed);
    if (f != frame_seen) {
        frame_seen = f;
        fa_written.clear();
        fg_written.clear();
        ++v2_frames;
        if (g_first_dep_this != ~0ull) {
            g_dep_first_job += g_first_dep_this;
        }
        g_jobs_this = 0;
        g_first_dep_this = ~0ull;
    }
    auto& other = async ? fg_written : fa_written;
    bool dep = false;
    for (const Use& u : uses) {
        if (u.handle == 0) {
            continue;
        }
        if (const auto it = other.find(u.handle); it != other.end() && it->second.Hit(u.begin, u.end)) {
            dep = true;
            break;
        }
    }
    if (async) {
        ++a_jobs;
        if (dep) {
            ++a_dep;
            ++a_dep_by_tag[tag];
        }
    } else {
        ++g_jobs;
        ++g_jobs_this;
        if (dep) {
            ++g_dep;
            ++g_dep_by_tag[work == static_cast<u32>(Work::Dispatch) ? tag : (u64{work} << 56)];
            if (g_first_dep_this == ~0ull) {
                g_first_dep_this = g_jobs_this;
            }
        }
    }
    auto& mine = async ? fa_written : fg_written;
    for (const Use& u : uses) {
        if (u.handle != 0 && u.write) {
            mine[u.handle].Add(u.begin, u.end);
        }
    }
}
void Note(std::span<const Use> uses, u32 work, bool async, u64 tag) {
    std::scoped_lock lock{m};
    NoteV2(uses, work, async, tag);
    if (async) {
        if (!in_batch) {
            if (in_prefix) {
                Close(); // the next batch came first: everything since the last one was independent of it
            }
            written.clear();
            read.clear();
            cur = Sample{};
            in_batch = true;
        }
        ++cur.batch_dispatches;
        for (const Use& u : uses) {
            if (u.handle == 0) {
                continue;
            }
            Span& sp = (u.write ? written : read)[u.handle];
            sp.begin = std::min(sp.begin, u.begin);
            sp.end = std::max(sp.end, u.end);
        }
        return;
    }
    if (in_batch) {
        in_batch = false;
        in_prefix = true;
    }
    if (!in_prefix) {
        return;
    }
    for (const Use& u : uses) {
        if (u.handle == 0) {
            continue;
        }
        const bool raw = Hit(written, u);
        const bool war = u.write && Hit(read, u);
        if (raw || war) {
            cur.conflict = true;
            cur.conflict_kind = raw ? (u.write ? 1 : 0) : 2;
            cur.conflict_work = work;
            cur.conflict_tag = tag;
            cur.conflict_image = u.end == ~0ull && u.begin == 0;
            Close();
            return;
        }
    }
    (work == static_cast<u32>(Work::Draw) ? cur.draw_jobs : work == static_cast<u32>(Work::Dispatch) ? cur.dispatch_jobs : cur.other_jobs) += 1;
}
nlohmann::json Report() {
    std::scoped_lock lock{m};
    nlohmann::json list = nlohmann::json::array();
    for (const Sample& x : samples) {
        list.push_back({{"batch", x.batch_dispatches}, {"independent_draw_jobs", x.draw_jobs}, {"independent_dispatch_jobs", x.dispatch_jobs}, {"independent_other_jobs", x.other_jobs},
                        {"ended_by", x.conflict ? (x.conflict_kind == 0 ? "reads a batch write" : x.conflict_kind == 1 ? "writes a batch write" : "writes a batch read") : "next batch"},
                        {"by_work", x.conflict_work}, {"by_tag", fmt::format("{:#x}", x.conflict_tag)}, {"whole_resource", x.conflict_image}});
    }
    const auto top = [](const std::map<u64, u64>& by) {
        std::vector<std::pair<u64, u64>> v(by.begin(), by.end());
        std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
        nlohmann::json out = nlohmann::json::object();
        for (size_t i = 0; i < v.size() && i < 12; ++i) {
            out[fmt::format("{:#x}", v[i].first)] = v[i].second;
        }
        return out;
    };
    const double fr = static_cast<double>(std::max<u64>(v2_frames, 1));
    nlohmann::json v2 = {{"frames", v2_frames}, {"graphics_jobs_per_frame", g_jobs / fr}, {"graphics_jobs_reading_or_writing_async_writes_per_frame", g_dep / fr},
                         {"first_such_graphics_job_mean_index", g_dep_first_job / fr}, {"async_jobs_per_frame", a_jobs / fr},
                         {"async_jobs_reading_or_writing_graphics_writes_per_frame", a_dep / fr}, {"graphics_dep_by_kind_or_shader", top(g_dep_by_tag)},
                         {"async_dep_by_shader", top(a_dep_by_tag)}};
    return {{"v2", v2}, {"batches", batches}, {"big_batches", big_batches}, {"big_independent_draw_jobs", big_draw_jobs}, {"big_independent_dispatch_jobs", big_dispatch_jobs},
            {"big_independent_other_jobs", big_other_jobs}, {"big_ended_by_conflict", big_conflicts}, {"samples", list},
            {"uploads", {{"cpu_written_copies", up_total}, {"movable_to_front", up_front}, {"mb", up_bytes >> 20}, {"movable_mb", up_front_bytes >> 20}}}};
}
} // namespace OverlapCensus
void SetLanternFootprint(const LanternFootprint* footprint);
namespace {
/// Lantern waits (live issue #98): the game updates the lantern flames with ~150 tiny dispatches of these shaders per frame on the terrace
/// (s04 FA_b01). Each one writes buffers the ones before it wrote, so each got a full wait, ~2.7 ms per frame on an RTX 5090.
/// Measured 11-21: the dispatches never touch the same particle records or the per-particle side records (readback of every
/// dispatch's range, 451 submissions, 0 shared), so among themselves they need no wait. What they do need is the work before
/// them: the first one after any other command keeps its wait, made full so that only these shaders' writes stay outstanding.
/// After that, a write-after-write between two of them is skipped. TLG_VKB_LANTERN_WAITS=0 turns it off.
constexpr std::array<u64, 4> kQuietChain{0x1171c360, 0xa4f2ed2d, 0x82c47ba4, 0x7a83ef95};
bool QuietChainOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_LANTERN_WAITS"); return e == nullptr || e[0] != '0'; }();
    return on;
}
bool IsQuietChain(u64 tag) {
    return std::find(kQuietChain.begin(), kQuietChain.end(), tag) != kQuietChain.end();
}
std::atomic<u64> c_quiet_skipped{0}, c_quiet_overlap{0}, c_quiet_unknown{0};
thread_local const LanternFootprint* t_lantern = nullptr;
/// Exact rule: does this dispatch's footprint miss everything the chain wrote since its last full release?
bool LanternDisjoint(const LanternFootprint& f) {
    for (const auto& [b, e] : t_rec->chain_records) {
        if (f.record_begin < e && b < f.record_end) {
            return false;
        }
    }
    for (u32 i = 0; i < f.slot_count; ++i) {
        if (std::find(t_rec->chain_slots.begin(), t_rec->chain_slots.end(), f.slots[i]) != t_rec->chain_slots.end()) {
            return false;
        }
    }
    return true;
}
/// R5 census (note 70, `TLG_VKB_BARRIER_BY_SHADER=1`, debug only): per dispatch shader (the hazard tag), the commands checked, the barriers they got and the first cause
struct ShaderBarriers {
    u64 checked{}, barriers{};
    std::array<u64, 3> how{}; ///< read after write, write after write, write after read
};
bool BarrierByShaderOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_BARRIER_BY_SHADER"); return e != nullptr && e[0] == '1'; }();
    return on;
}
std::mutex bbs_mutex;
std::unordered_map<u64, ShaderBarriers> bbs;
} // namespace
namespace {
/// R5 census (note 32): barriers 150,000 to 150,400 of a run (gameplay), what made them
void LogHazard(std::span<const Use> uses) {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_HAZARD_LOG"); return e != nullptr && e[0] == '1'; }();
    const u64 n = c_hazard_barriers.load(std::memory_order_relaxed);
    if (!on || n < 150000 || n >= 150400) {
        return;
    }
    static const char* kinds[] = {"draw", "dispatch", "copy", "clear", "other", "upload", "copy_buffer", "copy_gds", "fill", "upload_initial", "upload_unmap", "none"};
    std::string text = fmt::format("{} {} tag {:#x}:", n, kinds[std::min<u32>(static_cast<u32>(t_rec->current_work), 11)], hazard_tag);
    const auto ranges_of = [](const RangeSet& set, const Use& u) {
        std::string t;
        if (const auto* ranges = set.Of(u.handle); ranges != nullptr) {
            for (const RangeSet::Range& r : *ranges) {
                if (u.begin < r.e && r.b < u.end) {
                    t += fmt::format(" [{:#x},{:#x}) cls{}", r.b, r.e == ~0ull ? 0ull : r.e, r.by);
                }
            }
        }
        return t;
    };
    for (const Use& u : uses) {
        if (u.handle == 0) {
            continue;
        }
        const std::string w = ranges_of(t_rec->written_since, u), r = u.write ? ranges_of(t_rec->read_since, u) : std::string{};
        if (!w.empty() || !r.empty()) {
            text += fmt::format(" | {:#x} [{:#x},{:#x}) {}{}{}{}{}", u.handle, u.begin, u.end == ~0ull ? 0ull : u.end, u.write ? "W" : "R", w.empty() ? "" : " after write", w,
                                r.empty() ? "" : " after read", r);
        }
    }
    if (FILE* f = std::fopen((Common::FS::GetUserPath(Common::FS::PathType::LogDir) / "vkb_hazards.txt").string().c_str(), "a")) {
        std::fputs(text.c_str(), f);
        std::fputc(10, f); // newline
        std::fclose(f);
    }
}
} // namespace

void SetLanternFootprint(const LanternFootprint* footprint) {
    t_lantern = footprint;
}
bool IsLanternShader(u64 hash) {
    return IsQuietChain(hash);
}
bool HoistOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_HOIST_UPLOADS"); return e != nullptr && e[0] == '1'; }();
    return on;
}
constexpr u64 TouchedSlots = 1u << 14;
inline u64 TouchHash(u64 h) {
    return ((h >> 4) * 0x9e3779b97f4a7c15ull) >> 50; // 14 bits
}
/// U1: true if the current command buffer touched `handle`; `mark` adds it
bool Touched(u64 handle, bool mark) {
    auto& t = t_rec->touched;
    if (t.empty()) {
        t.assign(TouchedSlots, {0, 0});
    }
    const u64 gen = t_rec->generation;
    for (u64 i = 0, at = TouchHash(handle); i < 16; ++i, at = (at + 1) & (TouchedSlots - 1)) {
        auto& e = t[at];
        if (e.second != gen) { // free in this command buffer
            if (mark) {
                e = {handle, gen};
            }
            return false;
        }
        if (e.first == handle) {
            return true;
        }
    }
    return true; // a full probe run: say touched (the copy stays in place: always correct)
}
void Touch(u64 handle) {
    (void)Touched(handle, true);
}
std::atomic<u64> c_hoisted{0}, c_hoisted_bytes{0}, c_hoist_in_place{0};
void EnsureStageCmd();
bool HoistCopy(vk::Buffer src, u64 src_offset, vk::Buffer dst, u64 dst_offset, u64 size) {
    if (!HoistOn() || !t_rec->current) {
        return false;
    }
    const u64 handle = reinterpret_cast<u64>(static_cast<VkBuffer>(dst));
    if (Touched(handle, false) || Touches(t_rec->cmd_written, BufferUse(src, src_offset, size, false)) != 0) { // (the source: our GPU work in this command buffer wrote it)
        c_hoist_in_place.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    EnsureStageCmd();
    t_rec->stage_cmd.copyBuffer(src, dst, vk::BufferCopy{src_offset, dst_offset, size});
    Touch(handle); // a second copy into it in this command buffer goes in place (after the first, behind the current command buffer's first barrier)
    c_hoisted.fetch_add(1, std::memory_order_relaxed);
    c_hoisted_bytes.fetch_add(size, std::memory_order_relaxed);
    return true;
}
thread_local u64 t_job_census_tag = 0, t_job_census_program = 0; ///< owner-2 census: the job being recorded on this thread
thread_local bool t_recorded_nothing = false;
void RecordedNothing() {
    t_recorded_nothing = true;
}
bool InQuery() {
    return t_rec->query_open;
}
void OwnMemoryOnly() {
    t_recorded_nothing = true;
}
void SayUses(std::span<const Use> uses) {
    NoteTouches(uses);
}
void NoteWindow(vk::Buffer buffer, u64 memory, u64 base, u64 bytes) {
    lane_watch.Window(reinterpret_cast<u64>(static_cast<VkBuffer>(buffer)), memory, base, bytes);
}
bool AsyncUsed() {
    return async_used.load(std::memory_order_acquire);
}
bool OnLane(u64 value) {
    if (!lane_started) {
        return false;
    }
    std::scoped_lock lock{route_mutex};
    return std::ranges::any_of(lane_values, [&](const auto& v) { return v.first == value; });
}
bool LaneStillRuns(vk::Semaphore& semaphore, u64& value) {
    if (!lane_started) {
        return false;
    }
    semaphore = compute_timeline, value = lane_last_ticket.load(std::memory_order_acquire);
    return value != 0 && ComputeDone() < value;
}
bool WaitLane(u64 value) {
    if (!lane_started) {
        return false;
    }
    u64 ticket = 0;
    {
        std::unique_lock lock{route_mutex};
        const auto it = std::ranges::find_if(lane_values, [&](const auto& v) { return v.first == value; });
        if (it == lane_values.end()) {
            return false;
        }
        lane_sent.wait(lock, [&] { return it->second != 0 || it->first != value; });
        if (it->first != value) {
            return false; // (64 newer ones: long done)
        }
        ticket = it->second;
    }
    const vk::Device device = instance->GetDevice();
    for (u32 tenths = 0; ComputeDone() < ticket; ++tenths) {
        const vk::SemaphoreWaitInfo wait{.semaphoreCount = 1, .pSemaphores = &compute_timeline, .pValues = &ticket};
        if (device.waitSemaphores(wait, 100'000'000ull) == vk::Result::eErrorDeviceLost) {
            LOG_ERROR(Render_Vulkan, "vkb: device lost while waiting for the query lane");
            lane_gate.Fault();
            route_failed.store(true);
            break;
        }
        if (tenths == 10) {
            LOG_ERROR(Render_Vulkan, "vkb: a unit of the query lane took more than a second (value {}): the lane is closed", value);
            lane_gate.Fault(); // (this unit is still waited for)
        }
    }
    return true;
}
namespace {
struct WriteWatch {
    std::vector<u64> handles;
    void (*seen)(u64){};
};
std::atomic<const WriteWatch*> write_watch{nullptr};
} // namespace
void WatchWrites(std::vector<u64> handles, void (*seen)(u64 handle)) {
    static std::mutex m;
    static std::array<std::unique_ptr<WriteWatch>, 64> kept; // (a recording thread looks at one for the length of a Hazard call: the 64th before this is out of use)
    static u32 next = 0;
    std::scoped_lock lock{m};
    if (handles.empty()) {
        write_watch.store(nullptr, std::memory_order_release);
        return;
    }
    auto w = std::make_unique<WriteWatch>(WriteWatch{std::move(handles), seen});
    write_watch.store(w.get(), std::memory_order_release);
    kept[next++ % kept.size()] = std::move(w);
}
bool Hazard(vk::CommandBuffer cmd, std::span<const Use> uses, Agent agent) {
    NoteTouches(uses);
    if (const WriteWatch* w = write_watch.load(std::memory_order_acquire); w != nullptr) [[unlikely]] {
        for (const Use& u : uses) {
            if (u.write && std::binary_search(w->handles.begin(), w->handles.end(), u.handle)) {
                w->seen(u.handle);
            }
        }
    }
    if (Core::Vkb::CoordTrace::Armed()) [[unlikely]] {
        for (const Use& u : uses) {
            Core::Vkb::CoordTrace::Ev(Core::Vkb::CoordTrace::Use, Core::Vkb::CoordTrace::Current(), u.handle, u.begin | (u.write ? 1ull << 63 : 0ull) | (u.image ? 1ull << 62 : 0ull), u.end | (u.write ? 1ull << 63 : 0ull));
        }
    }
    if (LegacyBarriers()) {
        EndPassLocked(EndWhy::Barrier);
        FullBarrierLocked(cmd); // the old rule: every command but a draw (draws call UsePass only)
        return true;
    }
    c_hazard_checks.fetch_add(1, std::memory_order_relaxed);
    if (Core::TestDelay::OwnCensusOn()) [[unlikely]] {
        for (const Use& u : uses) {
            Core::TestDelay::OwnUse(u.handle, u.begin, u.end, u.write, t_job_census_tag, t_job_census_program);
        }
    }
    if (HoistOn()) {
        for (const Use& u : uses) {
            if (u.handle != 0) {
                Touch(u.handle);
            }
        }
    }
    if (OverlapCensus::On()) [[unlikely]] {
        OverlapCensus::Note(uses, static_cast<u32>(t_rec->current_work), t_job_async, hazard_tag);
        if (t_rec->census_generation != t_rec->generation) {
            t_rec->census_generation = t_rec->generation;
            t_rec->census_touched.clear();
        }
        if (t_rec->current_work == Work::UploadCpuWritten) {
            for (const Use& u : uses) {
                if (u.write && u.handle != 0) {
                    const bool front = t_rec->census_touched.count(u.handle) == 0;
                    std::scoped_lock lock{OverlapCensus::m};
                    ++OverlapCensus::up_total;
                    OverlapCensus::up_bytes += u.end - u.begin;
                    if (front) {
                        ++OverlapCensus::up_front;
                        OverlapCensus::up_front_bytes += u.end - u.begin;
                    }
                }
            }
        }
        for (const Use& u : uses) {
            if (u.handle != 0) {
                t_rec->census_touched.insert(u.handle);
            }
        }
    }
    u8 cls = static_cast<u8>(agent);
    if (cls == 0) {
        cls = t_rec->current_work == Work::Draw ? 1 : t_rec->current_work == Work::Dispatch ? 2 : (IsCopyKind(t_rec->current_work) || t_rec->current_work == Work::Clear || IsUploadKind(t_rec->current_work)) ? 4 : 7;
    }
    if (FootprintsOn()) [[unlikely]] { // C5a: the submission's footprint (the same declarations the barrier tracker trusts)
        NoteFootprint(uses, cls);
    }
    u8 src = 0;
    bool counted = false;
    bool only_cs_buffer_waw = cls == 2; // note 32 bound test: the only conflict is a dispatch writing a buffer earlier dispatches wrote
    for (const Use& u : uses) {
        if (u.handle == 0) {
            continue;
        }
        const u8 after_write = Touches(t_rec->written_since, u, cls);
        const u8 after_read = u.write ? Touches(t_rec->read_since, u, cls) : 0;
        src |= after_write | after_read;
        if ((after_write | after_read) != 0 &&
            (after_read != 0 || !u.write || after_write != 2 || u.end == ~0ull || u.handle == reinterpret_cast<u64>(gds_buffer.buffer))) {
            only_cs_buffer_waw = false;
        }
        if ((after_write | after_read) != 0 && !counted) {
            counted = true;
            const u32 how = after_write ? (u.write ? 1 : 0) : 2;
            const u32 what = u.handle == reinterpret_cast<u64>(gds_buffer.buffer) ? 0 : u.handle == reinterpret_cast<u64>(null_buffer.buffer) ? 1 : u.end == ~0ull && u.begin == 0 ? 3 : 2;
            c_hazard_cause[std::min<u32>(static_cast<u32>(t_rec->current_work), 5)][how][what].fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (BarrierByShaderOn() && cls == 2) [[unlikely]] {
        u32 how = 3;
        for (const Use& u : uses) {
            if (u.handle != 0 && how == 3) {
                const u8 w = Touches(t_rec->written_since, u, cls), r = u.write ? Touches(t_rec->read_since, u, cls) : 0;
                how = w ? (u.write ? 1 : 0) : r ? 2 : 3;
            }
        }
        std::scoped_lock lock{bbs_mutex};
        ShaderBarriers& s = bbs[hazard_tag];
        ++s.checked;
        if (src != 0) {
            ++s.barriers;
            if (how < 3) {
                ++s.how[how];
            }
        }
    }
    static const bool skip_cs_waw = [] { const char* e = std::getenv("TLG_VKB_TEST_SKIP_CS_WAW"); return e != nullptr && e[0] == '1'; }(); // note 32 bound test only
    if (src != 0 && (skip_cs_waw || Core::TestDelay::NoCsWaw()) && only_cs_buffer_waw) { // (K3b: also live through /test_delay?no_cs_waw=1)
        src = 0;
    }
    const bool quiet = cls == 2 && QuietChainOn() && IsQuietChain(hazard_tag);
    if (src != 0 && quiet && only_cs_buffer_waw && t_rec->quiet_chain) {
        // exact rule: only the earlier lantern dispatches' writes are outstanding; skip the wait when this one's records and slots (read from the engine's records
        // before it ran) miss all of theirs
        if (t_lantern == nullptr || !t_lantern->known) {
            c_quiet_unknown.fetch_add(1, std::memory_order_relaxed);
        } else if (!LanternDisjoint(*t_lantern)) {
            c_quiet_overlap.fetch_add(1, std::memory_order_relaxed);
        } else {
            src = 0;
            c_quiet_skipped.fetch_add(1, std::memory_order_relaxed);
        }
    }
    // exp-shadow-scene (TLG_NARROW_BARRIERS, /test_delay?narrow_barriers=1): what waits is one dispatch (its caller says so: Agent::Compute) and what it waits for were
    // dispatches: the barrier serves dispatches and copies only, and the draws are still owed theirs (Outstanding::Barrier). Why it pays: on RADV / GFX9 a barrier that
    // serves draws too writes back the colour and depth caches and waits for the graphics pipe to run empty (radv_dst_access_flush, radv_cs_emit_cache_flush)
    const bool narrow = src == 2 && agent == Agent::Compute && !t_rec->route && !FullBarriers() && Core::TestDelay::NarrowBarriers();
    const u8 serves = narrow ? 6 : EveryKind;
    if (src != 0 && quiet && !narrow) {
        src = 7; // the wait it keeps releases everything, so only lantern writes stay outstanding after it
    }
    // (narrow: the same for dispatches. What dispatches wrote is settled for this one; what a draw or a copy wrote never passes the lantern's check, which wants 2 alone)
    const bool released_all = src == 7 || narrow;
    if (src != 0) {
        LogHazard(uses);
        EndPassLocked(EndWhy::Barrier);
        if (FullBarriers()) {
            FullBarrierLocked(cmd);
        } else {
            // V4h: wait for the kinds of work that touched it; everything after sees their writes
            // note 70 bound test only (TLG_VKB_TEST_NARROW_DST=1): the barrier waits only in the stages of the command that conflicts, so later work of other kinds can
            // overlap; NOT correct as it stands (the release below assumes every later command saw the writes), never a default
            static const bool narrow_dst = [] { const char* e = std::getenv("TLG_VKB_TEST_NARROW_DST"); return e != nullptr && e[0] == '1'; }();
            const vk::PipelineStageFlags2 dst_stages = narrow ? StagesOf(serves)
                                                       : !narrow_dst ? vk::PipelineStageFlagBits2::eAllCommands
                                                       : cls == 2 ? vk::PipelineStageFlagBits2::eComputeShader | vk::PipelineStageFlagBits2::eDrawIndirect
                                                       : cls == 1 ? vk::PipelineStageFlagBits2::eAllGraphics
                                                                  : vk::PipelineStageFlagBits2::eAllCommands;
            const bool on_compute = t_rec->route; // C5b: graphics stages are not valid on the compute queue
            const vk::MemoryBarrier2 barrier{.srcStageMask = on_compute ? vk::PipelineStageFlagBits2::eAllCommands : StagesOf(src), .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
                                             .dstStageMask = on_compute ? vk::PipelineStageFlagBits2::eAllCommands : dst_stages,
                                             .dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite};
            cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &barrier});
            t_rec->written_since.Barrier(src, serves, EveryKind);
            t_rec->read_since.Barrier(src, serves, EveryKind);
        }
        if (narrow) {
            c_narrow_barriers.fetch_add(1, std::memory_order_relaxed);
        }
        c_barrier_src[src & 7].fetch_add(1, std::memory_order_relaxed);
        c_hazard_barriers.fetch_add(1, std::memory_order_relaxed);
    }
    if (Core::Vkb::CoordTrace::Armed()) [[unlikely]] { // (what was decided for the uses just traced: checked offline against every pair, testdata/tick/check_barriers.py)
        Core::Vkb::CoordTrace::Ev(Core::Vkb::CoordTrace::Checked, Core::Vkb::CoordTrace::Current(), u64{src} | u64{src != 0 ? serves : u8{0}} << 8 | u64{cls} << 16 | u64{quiet} << 24, uses.size(), hazard_tag);
    }
    t_rec->quiet_chain = quiet && (t_rec->quiet_chain || released_all) && t_lantern != nullptr && t_lantern->known;
    if (released_all) { // the full release: only this dispatch's writes are outstanding now
        t_rec->chain_records.clear();
        t_rec->chain_slots.clear();
    }
    if (t_rec->quiet_chain) {
        t_rec->chain_records.push_back({t_lantern->record_begin, t_lantern->record_end});
        t_rec->chain_slots.insert(t_rec->chain_slots.end(), t_lantern->slots.begin(), t_lantern->slots.begin() + t_lantern->slot_count);
    } else {
        t_rec->chain_records.clear();
        t_rec->chain_slots.clear();
    }
    for (const Use& u : uses) {
        if (u.handle != 0) {
            Note(u.write ? t_rec->written_since : t_rec->read_since, u, cls);
            if (u.write && (StageOn() || HoistOn())) {
                Note(t_rec->cmd_written, u, cls);
            }
        }
    }
    return src != 0;
}

void NotePassDraw(u32 flags, u64 ps_hash, u32 format, const vk::Viewport& viewport, const vk::Rect2D& scissor) {
    if (!t_rec->pass_open || t_rec->pass_stamps.empty() || t_rec->pass_stamps.back().end != ~0u) {
        return;
    }
    PassStamp& p = t_rec->pass_stamps.back();
    p.flags |= flags;
    if (p.ps == 0) {
        p.ps = ps_hash, p.format = format, p.viewport = viewport, p.scissor = scissor;
    }
}

bool UsePass(vk::CommandBuffer cmd, const Pass& pass, std::span<const Use> attachments) {
    NoteTouches(attachments);
    if (Core::Vkb::CoordTrace::Armed()) [[unlikely]] {
        for (const Use& u : attachments) {
            Core::Vkb::CoordTrace::Ev(Core::Vkb::CoordTrace::Use, Core::Vkb::CoordTrace::Current(), u.handle, u.begin | (u.write ? 1ull << 63 : 0ull) | (u.image ? 1ull << 62 : 0ull), u.end | (u.write ? 1ull << 63 : 0ull));
        }
    }
    if (FootprintsOn()) [[unlikely]] {
        NoteFootprint(attachments, Core::Vkb::Coord::AgentGraphics);
    }
    if (t_rec->pass_open && t_rec->open_pass == pass) {
        if (!t_rec->pass_stamps.empty() && t_rec->pass_stamps.back().end == ~0u) {
            ++t_rec->pass_stamps.back().draws;
        }
        return false;
    }
    EndPassLocked(!t_rec->pass_open ? EndWhy::Barrier : t_rec->open_pass.depth != pass.depth ? EndWhy::OtherDepth : t_rec->open_pass.extent != pass.extent || t_rec->open_pass.layers != pass.layers ? EndWhy::OtherSize : EndWhy::OtherColors);
    if (LegacyBarriers()) {
        if (!NoPassBarrier()) {
            FullBarrierLocked(cmd);
        }
    } else {
        (void)Hazard(cmd, attachments); // the pass's draws write its attachments: only an earlier read or write of them since the last barrier needs one
    }
    std::array<vk::RenderingAttachmentInfo, 8> colors{};
    for (u32 i = 0; i < pass.color_count; ++i) {
        colors[i] = {.imageView = pass.colors[i], .imageLayout = vk::ImageLayout::eGeneral, .loadOp = vk::AttachmentLoadOp::eLoad, .storeOp = vk::AttachmentStoreOp::eStore};
    }
    const vk::RenderingAttachmentInfo depth{.imageView = pass.depth, .imageLayout = vk::ImageLayout::eGeneral, .loadOp = vk::AttachmentLoadOp::eLoad,
                                            .storeOp = vk::AttachmentStoreOp::eStore};
    const vk::RenderingInfo info{.renderArea = {{0, 0}, pass.extent},
                                 .layerCount = std::max(pass.layers, 1u),
                                 .colorAttachmentCount = pass.color_count,
                                 .pColorAttachments = colors.data(),
                                 .pDepthAttachment = pass.depth ? &depth : nullptr,
                                 .pStencilAttachment = pass.depth && pass.depth_has_stencil ? &depth : nullptr};
    if (t_rec->stamping && !StampsLean() && t_rec->stamp_count + 8 < MaxStamps) {
        PassStamp ps;
        ps.begin = StampLocked(cmd);
        ps.width = pass.extent.width, ps.height = pass.extent.height, ps.draws = 1;
        ps.kind = pass.color_count == 0 ? 0 : pass.color_count >= 4 ? 2 : 1;
        ps.colors = pass.color_count;
        ps.target = attachments.empty() ? 0 : pass.depth ? attachments.back().handle : attachments.front().handle;
        if (ps.begin != ~0u) {
            if (const vk::QueryPool sp = stat_pools[t_rec->generation % StampPools]; sp && t_rec->stat_count < MaxPassStats) {
                ps.stat = t_rec->stat_count++;
                cmd.beginQuery(sp, ps.stat, {});
                t_rec->stat_open = true;
            }
            t_rec->pass_stamps.push_back(ps);
        }
    }
    cmd.beginRendering(info);
    // F2b: a pass that writes the AA's motion image (the G-buffer passes): the frame has motion even without a sky draw (Aa::MotionImageHandle)
    if (const u64 motion = Core::Vkb::Aa::MotionImageHandle(); motion != 0) {
        for (const Use& u : attachments) {
            if (u.handle == motion) {
                Core::Vkb::Aa::NoteMotionWritten();
                break;
            }
        }
    }
    t_rec->pass_open = true;
    t_rec->open_pass = pass;
    t_rec->pass_images.clear();
    t_rec->capture_pass = ~0u;
    if (frame_capture.load(std::memory_order_relaxed) || capture_jobs_left.load(std::memory_order_relaxed) != 0) { // note 91
        for (const Use& u : attachments) {
            t_rec->pass_images.push_back(vk::Image{reinterpret_cast<VkImage>(u.handle)});
        }
    }
    c_passes.fetch_add(1, std::memory_order_relaxed);
    return true;
}

namespace {
u64 SubmitLocked(bool partial);
u32 Recorders();
u64 CloseSubmission();
std::atomic<u64> c_splits{0};
/// V4g: TLG_VKB_SPLIT=N (0 off): the recording thread submits what it has recorded after N jobs, so the GPU starts on the frame while the game still makes it.
/// V4l: default 512 (was 128): about 5 submissions a frame instead of 16; each submission's staging costs GPU time of its own (note 26). 0 lost the device (note 25).
u32 SplitJobs() {
    static const u32 n = [] { const char* e = std::getenv("TLG_VKB_SPLIT"); return e != nullptr && e[0] != 0 ? static_cast<u32>(std::atoi(e)) : 512u; }();
    return RecorderOn() ? n : 0u;
}
} // namespace

namespace {
render::RecordAhead record_ahead; ///< (resolver) which held work is recorded ahead when not all of it is (TLG_RECORD_AHEAD)
render::ReleaseCuts release_cuts; ///< (resolver) where the released work of a graphics submit is cut early
std::atomic<u64> c_release_cuts{0};
std::vector<std::unique_ptr<Job>> TakeReleased(u32 queue);
void AddToSubmission(std::unique_ptr<Job> job);
void RunJob(Job& job, bool lock_held = false);
void TraceQueryUnit(u32 seq, const std::vector<std::unique_ptr<Job>>& released);
} // namespace

extern std::atomic<void (*)(u32)> g_before_enqueue; // R3b (defined at Enqueue)
thread_local u32 t_submit_source = 0; ///< D4-10 counts: who asked for the submit being closed (Submit's `source`)
namespace {
struct Snapshot;
void FillSnapshot(Snapshot* out);
bool LaneOpen(const std::vector<std::unique_ptr<Job>>& released, u8 queue);
void LaneClose();
u64 SubmitImpl(u32 queue, Snapshot* snap) {
    t_submit_source = queue == 0 ? 1u : (queue <= 64 ? 2u : 0u); // D4-10 counts: 1 graphics submit, 2 async compute submit, 0 other
    if (auto* hook = g_before_enqueue.load(std::memory_order_acquire)) {
        hook(~0u); // R3b: the open batch belongs to this submission
    }
    if (Recorders() > 1 && on_recorder && t_rec == &shared_rec) {
        Core::Vkb::CoordTrace::Ev(Core::Vkb::CoordTrace::GameSubmitReach, 0, queue);
        PrerecClose(c_prerec_cut_submit); // C3: a game submit ends the open segment (a release takes whole segments; nothing when none is open)
        PrerecFlush();
        std::vector<std::unique_ptr<Job>> released = TakeReleased(queue);
        if (const u32 trace_seq = Core::QueryTrace::CurrentSubmit(); trace_seq != 0) {
            TraceQueryUnit(trace_seq, released); // query round trip trace (TLG_QUERY_TRACE=1, off): this submission's content
        }
        if (queue == Core::Vkb::GraphicsQueue && !Core::Vkb::Coord::Graph::On()) {
            release_cuts.Released(Core::TestDelay::ReleaseCut(), SplitJobs()); // (the GPU may have nothing to do by now: a short submission first)
        }
        const bool lane = LaneMayTake(queue) && LaneOpen(released, static_cast<u8>(queue));
        for (std::unique_ptr<Job>& job : released) { // issue 74: the queue's held jobs, in stream order (their Prepare ran in stream order)
            AddToSubmission(std::move(job));
        }
        if (lane) {
            LaneClose();
        }
        release_cuts.Through();
        if (queue == Core::Vkb::GraphicsQueue) {
            record_ahead.Released();
        }
        if (snap != nullptr) {
            FillSnapshot(snap);
        }
        return CloseSubmission(); // R4a: on the resolver (the engine's submit job)
    }
    std::scoped_lock lock{mutex};
    for (std::unique_ptr<Job>& job : TakeReleased(queue)) { // issue 74: the single recorder / the direct path: recorded now, in stream order
        RunJob(*job, true);
    }
    if (snap != nullptr) {
        FillSnapshot(snap);
    }
    return SubmitLocked();
}
} // namespace

u64 Submit(u32 queue) {
    return SubmitImpl(queue, nullptr);
}

namespace {
// ---------------------------------------------------------------------------------------------------- COORD-1212 C3b: one submission owner (live
// /test_delay?batch_submit=1, TLG_COORD_BATCH_SUBMIT). A recording thread (worker, lane, runner) that finished a submission hands it here with its value instead of
// waiting in value order itself; this thread sends every consecutive ready value in one vkQueueSubmit2, each SubmitInfo2 with its own command buffers and its own
// timeline signal, so the queue sees the same submissions in the same order with the same values (waits, Drain, lifetimes unchanged). Direct submits (the stream's
// start, the switch off) keep their path and wake this thread when they move last_value.
struct SubmitItem {
    u64 value{};
    std::array<vk::CommandBuffer, 2> cmds{};
    u32 count{};
    u64 present_id{};
    bool last{true}; ///< C4: false: a part of the submission `value` (no timeline signal); the part with last carries the signal
    u32 chunk{};     ///< C4: the part's index within its value
    u64 batch{};     ///< C4: the pre-recorded segment it comes from (0: none)
    std::shared_ptr<Core::Vkb::Coord::Footprint> fp; ///< C5a: the whole submission's footprint (the last part; sealed), footprints on
    bool route{};    ///< C5b: recorded for the compute queue (a whole segment, never parts, never sent ahead)
    u8 game_queue{0xff}; ///< C5b: the game queue of a pre-recorded segment (collection pairs its results with the compute value)
    bool lane{};     ///< exp-shadow-scene: a submission of the query lane
    bool aside{};    ///< a submission of the game's async compute for its own queue
    std::shared_ptr<render::Touches> touches; ///< exp-shadow-scene: what it did to memory the lane uses (none: nobody knows)
    bool audit{};    ///< C6d: the submitter audits fp against the value's declaration after the queue submit (off the recording thread)
};
std::mutex submitter_mutex;
std::condition_variable submitter_cv;
/// (submitter_mutex) by value: its parts in order. C4: the owner sends the parts that are there and keeps the entry (its cursor: what is left in it is what has not
/// gone yet) until the last part, so a value's remainder never overtakes it and nothing already sent is sent again.
std::map<u64, std::deque<SubmitItem>> submitter_pending;
bool submitter_started = false;
std::atomic<u64> c_batch_calls{0}, c_batch_items{0}, c_batch_most{0}, c_batch_wait_us{0};
/// (owner) C4: the segments of submitted values, for their completion step
std::deque<std::pair<u64, u64>> submitted_batches;
u64 submitter_gen = 0; ///< (submitter_mutex) changes at every hand-over (C5a: the window is evaluated again only then)
std::unordered_set<u64> parts_sent;   ///< (submitter_mutex) C4: values a part of which went already (their footprint is not complete: never issued ahead)
std::unordered_set<u64> issued_ahead; ///< (submitter_mutex) C5a: values whose work went ahead; their pending entry is the signal only
std::unordered_set<u64> decided;      ///< (submitter_mutex) C5a: values a non-trivial decision was noted for
constexpr u64 SchedWindow = 16;
/// (owner, submitter_mutex held) COORD-1212-bazzite C5a: the units from `expect` (the first value that cannot go in order) over the next SchedWindow values:
/// a recorded, released unit whose every unsubmitted predecessor is proven independent (footprints from recording or from its producers) is proposed ahead.
/// sched=1 notes the proposal only; sched=2 sends its command buffers now without a signal (into `early`) and leaves its value's signal in order (the pending
/// entry becomes an empty submission that signals it), so every timeline value still means "all work up to it is done".
/// (submitter, `lock` held on entry and exit) C6d (D25): the window is read under the lock; the graph edges and the proposal are made without it (a step took
/// 30 us, and every hand-over waits for this mutex). What the window points at stays: only this thread removes pending items and forgets declarations, a map
/// keeps its nodes, and a unit is issued only when its value is complete (nothing more of it can arrive meanwhile).
void SchedStep(u64 expect, std::vector<SubmitItem>& early, std::unique_lock<std::mutex>& lock) {
    if (submitter_pending.empty() || submitter_pending.rbegin()->first <= expect) {
        return;
    }
    const u64 hi = std::min(submitter_pending.rbegin()->first, expect + SchedWindow - 1);
    std::vector<Core::Vkb::Coord::Unit> window;
    window.reserve(hi - expect + 1);
    for (u64 v = expect; v <= hi; ++v) {
        Core::Vkb::Coord::Unit u{.value = v};
        if (issued_ahead.contains(v)) {
            u.authorized = u.recorded = u.submitted = true;
        } else if (const auto it = submitter_pending.find(v); it != submitter_pending.end() && !it->second.empty() && it->second.back().last &&
                                                               !parts_sent.contains(v) && it->second.front().chunk == 0) {
            u.authorized = true;
            u.recorded = !it->second.back().route; // (handed over whole: released and recorded; C5b: a routed unit is never sent ahead)
            u.batch = it->second.back().batch;
            u.fp = it->second.back().fp.get();
        } else {
            u.fp = Core::Vkb::Coord::Declared(v); // (its producers' footprint, published at the release: authorized, still being recorded)
            u.authorized = u.fp != nullptr;
        }
        window.push_back(u);
    }
    lock.unlock();
    // C5e: the early frame graph's producer edges for the window (known before recording, across the window's start)
    std::vector<Core::Vkb::Coord::Edge> graph_edges;
    if (Core::Vkb::Coord::Graph::On()) {
        std::vector<u64> producers;
        for (const Core::Vkb::Coord::Unit& u : window) {
            producers.clear();
            if (!Core::Vkb::Coord::Graph::ProducerValues(u.value, producers)) {
                for (const Core::Vkb::Coord::Unit& before : window) { // (its edges are not made yet: after everything before it)
                    if (before.value < u.value) {
                        graph_edges.push_back({before.value, u.value});
                    }
                }
                continue;
            }
            for (const u64 p : producers) {
                if (p >= expect) {
                    graph_edges.push_back({p, u.value});
                }
            }
        }
    }
    const std::vector<Core::Vkb::Coord::Decision> ds = Core::Vkb::Coord::Propose(window, graph_edges);
    lock.lock();
    const bool issue_on = Core::Vkb::Coord::Sched() == 2;
    for (size_t i = 0; i < window.size(); ++i) {
        const Core::Vkb::Coord::Unit& u = window[i];
        const Core::Vkb::Coord::Decision& d = ds[i];
        if (u.submitted || d.verdict == Core::Vkb::Coord::Verdict::InOrder || d.verdict == Core::Vkb::Coord::Verdict::HeldNotReady) {
            continue;
        }
        const bool issue = issue_on && d.verdict == Core::Vkb::Coord::Verdict::Issue;
        if (decided.insert(u.value).second || issue) {
            Core::Vkb::Coord::NoteDecision(u, d, issue);
        }
        if (!issue) {
            continue;
        }
        std::deque<SubmitItem>& q = submitter_pending[u.value];
        SubmitItem signal_only{.value = u.value, .count = 0, .last = true, .batch = u.batch};
        u32 narrowable = 0;
        for (size_t k = 0; k < i; ++k) { // barrier generation: the predecessors that would need no barrier against it
            if (!window[k].submitted && window[k].fp != nullptr && u.fp != nullptr && !Core::Vkb::Coord::BarrierFor(*u.fp, *window[k].fp).needed) {
                ++narrowable;
            }
        }
        Core::Vkb::Coord::NoteNarrowable(narrowable);
        for (SubmitItem& item : q) {
            item.last = false; // (its work goes now; the value is signalled in order later)
            early.push_back(std::move(item));
        }
        q.clear();
        q.push_back(signal_only);
        issued_ahead.insert(u.value);
    }
}
void SubmitterPoke() {
    { std::scoped_lock lock{submitter_mutex}; }
    submitter_cv.notify_all();
}
// ---------------------------------------------------------------------------------------------------- COORD-1212-bazzite C5b: the compute route (owner side)
// A routed unit (a pre-recorded segment of a game compute queue, buffer and dispatch work only) keeps its graphics timeline value: the graphics submission of
// that value hands its resources to the compute family (when the queue is of another family) and signals it; the compute submission waits for that value (so
// everything before it in stream order, its producers included, is done), takes the resources, runs the work and signals the compute timeline. Later graphics
// work goes on beside it; the first graphics submission that may touch what it touches (or cannot be proven not to, or the game's next graphics submit) joins:
// it waits for the compute timeline and takes the resources back. Lifetimes stay on the graphics value: SafeCompleted holds every reader below a routed value
// until its compute work is done.
std::vector<vk::CommandBufferSubmitInfo> rq_cmd_infos;
render::SideLane lane_order; ///< (owner)
render::SideLane async_order; ///< (owner) the stream's units in front of a unit of the async queue
render::SideUnits async_units; ///< (owner) that queue's units
u64 async_next = 0, async_seen_upload = 0;
std::vector<vk::SemaphoreSubmitInfo> rq_waits, rq_signals;
std::vector<vk::SubmitInfo2> rq_submits;
u64 owner_compute_next = 0;                 ///< (owner) the last compute timeline value handed out
u64 owner_outstanding_cv = 0;               ///< (owner) the compute value of the newest routed unit not joined yet (0: none)
Core::Vkb::Coord::Footprint owner_outstanding; ///< (owner) what the routed units since the last join touch
Core::Vkb::Coord::Footprint owner_owned;       ///< (owner) ranges the compute family owns now (another family only)
vk::CommandPool owner_gfx_pool{}, owner_comp_pool{};
std::deque<std::pair<u64, vk::CommandBuffer>> owner_gfx_inflight, owner_comp_inflight;
/// The ranges to transfer for a footprint: per resource, read and write merged; images whole; retired handles dropped
std::vector<Core::Vkb::Coord::Range> OwnershipRanges(const Core::Vkb::Coord::Footprint& fp) {
    std::vector<Core::Vkb::Coord::Range> r;
    r.reserve(fp.ranges.size());
    for (Core::Vkb::Coord::Range x : fp.ranges) {
        if (x.handle == 0 || Core::Vkb::Coord::Generation(x.handle) != x.generation || (!x.image && instance->SharesBuffers())) {
            continue;
        }
        x.write = false;
        if (x.image) {
            x.begin = 0, x.end = ~0ull;
        }
        r.push_back(x);
    }
    std::sort(r.begin(), r.end(), [](const auto& a, const auto& b) { return std::tie(a.handle, a.generation, a.begin) < std::tie(b.handle, b.generation, b.begin); });
    size_t out = 0;
    for (size_t i = 0; i < r.size(); ++i) {
        if (out != 0 && r[out - 1].handle == r[i].handle && r[out - 1].generation == r[i].generation && r[i].begin <= r[out - 1].end) {
            r[out - 1].end = std::max(r[out - 1].end, r[i].end);
            continue;
        }
        r[out++] = r[i];
    }
    r.resize(out);
    return r;
}
bool Owned(const Core::Vkb::Coord::Range& x) {
    for (const auto& o : owner_owned.ranges) {
        if (o.handle == x.handle && o.generation == x.generation && o.begin <= x.begin && x.end <= o.end) {
            return true;
        }
    }
    return false;
}
/// A command buffer of `pool` with the release (on the source queue) or acquire (on the destination queue) half of the ownership transfers of `ranges`
vk::CommandBuffer OwnershipCmd(vk::CommandPool pool, std::span<const Core::Vkb::Coord::Range> ranges, u32 src_family, u32 dst_family, bool release) {
    const vk::Device device = instance->GetDevice();
    const vk::CommandBuffer cmd = device.allocateCommandBuffers({.commandPool = pool, .level = vk::CommandBufferLevel::ePrimary, .commandBufferCount = 1}).value[0];
    (void)cmd.begin(vk::CommandBufferBeginInfo{.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
    std::vector<vk::BufferMemoryBarrier2> buffers;
    std::vector<vk::ImageMemoryBarrier2> images;
    const auto src_stage = release ? vk::PipelineStageFlagBits2::eAllCommands : vk::PipelineStageFlagBits2::eNone;
    const auto src_access = release ? vk::AccessFlagBits2::eMemoryWrite : vk::AccessFlagBits2::eNone;
    const auto dst_stage = release ? vk::PipelineStageFlagBits2::eNone : vk::PipelineStageFlagBits2::eAllCommands;
    const auto dst_access = release ? vk::AccessFlagBits2::eNone : vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite;
    for (const auto& r : ranges) {
        if (r.image) {
            const auto layout = static_cast<vk::ImageLayout>(Core::Vkb::Coord::ImageLayout(r.handle)); // (C6 D10: the image's own layout, kept)
            u32 aspect = Core::Vkb::Coord::ImageAspect(r.handle);
            if (aspect == 0) {
                Core::Vkb::Coord::NoteRouteFallback(Core::Vkb::Coord::RouteFallback::UnknownAspect);
                aspect = static_cast<u32>(vk::ImageAspectFlagBits::eColor);
            }
            images.push_back({.srcStageMask = src_stage, .srcAccessMask = src_access, .dstStageMask = dst_stage, .dstAccessMask = dst_access,
                              .oldLayout = layout, .newLayout = layout, .srcQueueFamilyIndex = src_family,
                              .dstQueueFamilyIndex = dst_family, .image = vk::Image{reinterpret_cast<VkImage>(r.handle)},
                              .subresourceRange = {static_cast<vk::ImageAspectFlags>(aspect), 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS}});
        } else {
            buffers.push_back({.srcStageMask = src_stage, .srcAccessMask = src_access, .dstStageMask = dst_stage, .dstAccessMask = dst_access,
                               .srcQueueFamilyIndex = src_family, .dstQueueFamilyIndex = dst_family, .buffer = vk::Buffer{reinterpret_cast<VkBuffer>(r.handle)},
                               .offset = r.begin, .size = r.end == ~0ull ? VK_WHOLE_SIZE : r.end - r.begin});
        }
    }
    cmd.pipelineBarrier2({.bufferMemoryBarrierCount = static_cast<u32>(buffers.size()), .pBufferMemoryBarriers = buffers.data(),
                          .imageMemoryBarrierCount = static_cast<u32>(images.size()), .pImageMemoryBarriers = images.data()});
    (void)cmd.end();
    return cmd;
}
vk::CommandPool OwnerPool(bool compute) {
    vk::CommandPool& pool = compute ? owner_comp_pool : owner_gfx_pool;
    if (!pool) {
        pool = instance->GetDevice().createCommandPool({.flags = vk::CommandPoolCreateFlagBits::eResetCommandBuffer,
                                                        .queueFamilyIndex = compute ? route_family : instance->GetGraphicsQueueFamilyIndex()}).value;
    }
    return pool;
}
/// (owner) frees the transfer command buffers the GPU is done with; the route is idle once nothing is routed or owned
void RouteOwnerCollect() {
    if (!route_ready) {
        return;
    }
    const vk::Device device = instance->GetDevice();
    const u64 done = SafeCompleted(), cdone = ComputeDone();
    while (!owner_gfx_inflight.empty() && owner_gfx_inflight.front().first <= done) {
        device.freeCommandBuffers(owner_gfx_pool, owner_gfx_inflight.front().second);
        owner_gfx_inflight.pop_front();
    }
    while (!owner_comp_inflight.empty() && owner_comp_inflight.front().first <= cdone) {
        device.freeCommandBuffers(owner_comp_pool, owner_comp_inflight.front().second);
        owner_comp_inflight.pop_front();
    }
    if (owner_outstanding_cv == 0 && !lane_order.Out()) { // (the async queue has a list of its own: async_pending)
        route_join_request.store(false, std::memory_order_relaxed);
        std::scoped_lock lock{route_mutex};
        if (routed_pending.empty()) {
            route_active.store(false, std::memory_order_release);
        }
    }
}
/// (owner) a graphics submission must join the compute queue first
bool NeedsJoin(const SubmitItem& item) {
    if (route_join_request.load(std::memory_order_acquire) || route_failed.load(std::memory_order_relaxed) || Core::Vkb::Coord::RouteStrict()) {
        return true; // (the game's graphics submit: everything joins once a frame; failure: join what is there)
    }
    if (!item.fp || !item.fp->Known() || !owner_outstanding.Known()) {
        return true; // (a part, or a footprint that cannot vouch for itself: an ordering boundary)
    }
    if (!route_same_family && Core::Vkb::Coord::AnyOverlap(*item.fp, owner_owned)) {
        return true; // (any access to a resource the compute family owns needs it back)
    }
    return Core::Vkb::Coord::DependsOn(*item.fp, owner_outstanding) != Core::Vkb::Coord::Dep::None;
}
/// (owner) the join before graphics submission `value`: the compute value it waits for; `acquire` (another family) takes the owned resources back first
u64 RouteJoin(u64 value, vk::CommandBuffer& acquire) {
    const bool forced = route_join_request.exchange(false, std::memory_order_acq_rel);
    u64 cv = owner_outstanding_cv;
    u32 transfers = 0;
    if (!route_same_family && !owner_owned.ranges.empty()) {
        const std::vector<Core::Vkb::Coord::Range> ranges = OwnershipRanges(owner_owned);
        if (!ranges.empty()) {
            const u32 gfx = instance->GetGraphicsQueueFamilyIndex();
            const vk::CommandBuffer release = OwnershipCmd(OwnerPool(true), ranges, route_family, gfx, true);
            cv = ++owner_compute_next;
            rq_cmd_infos.push_back(vk::CommandBufferSubmitInfo{.commandBuffer = release});
            rq_signals.push_back({.semaphore = compute_timeline, .value = cv, .stageMask = vk::PipelineStageFlagBits2::eAllCommands});
            rq_submits.push_back({.commandBufferInfoCount = 1, .pCommandBufferInfos = &rq_cmd_infos.back(), .signalSemaphoreInfoCount = 1,
                                 .pSignalSemaphoreInfos = &rq_signals.back()});
            owner_comp_inflight.emplace_back(cv, release);
            acquire = OwnershipCmd(OwnerPool(false), ranges, route_family, gfx, false);
            owner_gfx_inflight.emplace_back(value, acquire);
            transfers = static_cast<u32>(ranges.size());
        }
    }
    owner_owned.Clear();
    owner_outstanding.Clear();
    owner_outstanding_cv = 0;
    Core::Vkb::Coord::NoteJoin(value, cv, forced, transfers);
    return cv;
}
/// (owner) a routed unit: its value's graphics submission (the release half of the transfers, the signal) and its compute submission
void RouteUnit(const SubmitItem& item, std::vector<vk::CommandBufferSubmitInfo>& cmd_infos, std::vector<vk::SemaphoreSubmitInfo>& signals,
               std::vector<vk::SubmitInfo2>& submits) {
    const u64 cv = ++owner_compute_next;
    if (Core::QueryTrace::On()) Core::QueryTrace::NoteRoute(item.value, cv);
    std::vector<Core::Vkb::Coord::Range> transfer;
    if (!route_same_family && item.fp) {
        for (const auto& r : OwnershipRanges(*item.fp)) {
            if (!Owned(r)) {
                transfer.push_back(r);
            }
        }
    }
    const u32 gfx = instance->GetGraphicsQueueFamilyIndex();
    vk::CommandBuffer release{}, acquire{};
    if (!transfer.empty()) {
        release = OwnershipCmd(OwnerPool(false), transfer, gfx, route_family, true);
        acquire = OwnershipCmd(OwnerPool(true), transfer, gfx, route_family, false);
        owner_gfx_inflight.emplace_back(item.value, release);
        owner_comp_inflight.emplace_back(cv, acquire);
    }
    // graphics: hand over, signal the value (its lifetimes are held by SafeCompleted until the compute value below is done)
    const u32 first = static_cast<u32>(cmd_infos.size());
    if (release) {
        cmd_infos.push_back(vk::CommandBufferSubmitInfo{.commandBuffer = release});
    }
    signals.push_back({.semaphore = timeline, .value = item.value, .stageMask = vk::PipelineStageFlagBits2::eAllCommands});
    submits.push_back({.commandBufferInfoCount = release ? 1u : 0u, .pCommandBufferInfos = release ? &cmd_infos[first] : nullptr, .signalSemaphoreInfoCount = 1,
                       .pSignalSemaphoreInfos = &signals.back()});
    // compute: after its value (everything before it in stream order), take over, run, signal the compute timeline
    rq_waits.push_back({.semaphore = timeline, .value = item.value, .stageMask = vk::PipelineStageFlagBits2::eAllCommands});
    const u32 cfirst = static_cast<u32>(rq_cmd_infos.size());
    if (acquire) {
        rq_cmd_infos.push_back(vk::CommandBufferSubmitInfo{.commandBuffer = acquire});
    }
    for (u32 i = 0; i < item.count; ++i) {
        rq_cmd_infos.push_back(vk::CommandBufferSubmitInfo{.commandBuffer = item.cmds[i]});
    }
    rq_signals.push_back({.semaphore = compute_timeline, .value = cv, .stageMask = vk::PipelineStageFlagBits2::eAllCommands});
    rq_submits.push_back({.waitSemaphoreInfoCount = 1, .pWaitSemaphoreInfos = &rq_waits.back(),
                         .commandBufferInfoCount = static_cast<u32>(rq_cmd_infos.size()) - cfirst, .pCommandBufferInfos = &rq_cmd_infos[cfirst],
                         .signalSemaphoreInfoCount = 1, .pSignalSemaphoreInfos = &rq_signals.back()});
    {
        std::scoped_lock lock{route_mutex};
        routed_pending.emplace_back(item.value, cv);
    }
    route_active.store(true, std::memory_order_release);
    for (const auto& r : transfer) {
        owner_owned.ranges.push_back(r);
    }
    owner_owned.Seal();
    if (item.fp) {
        owner_outstanding.Merge(*item.fp);
    } else {
        owner_outstanding.unknown |= Core::Vkb::Coord::UnknownUndeclared;
    }
    owner_outstanding.Seal();
    owner_outstanding_cv = cv;
    Core::Vkb::Coord::NoteRouted(item.value, cv, static_cast<u32>(transfer.size()));
    Core::Vkb::Coord::NoteCollection(item.game_queue, item.value, cv);
}
struct LaneClash { u64 unit{}, waits_for{}, done{}; render::Clash at{}; };
std::mutex lane_clash_mutex;
std::array<LaneClash, 32> lane_clashes{}; ///< (report) the last ones
std::array<u64, 6> lane_clash_kinds{};
u64 lane_clash_n = 0, lane_clash_ahead = 0, lane_clash_passed = 0; ///< unfinished units up to the one it waits for, and those after it that it passes
u64 lane_seen_upload = 0;    ///< (owner) the upload batch the lane waited for last
/// (owner) a submission of the query lane: an empty one of its value on the graphics queue, and its work on the compute queue, behind the newest submission it depends on
void LaneUnit(const SubmitItem& item, std::vector<vk::SemaphoreSubmitInfo>& signals, std::vector<vk::SubmitInfo2>& submits) {
    const u64 done = instance->GetDevice().getSemaphoreCounterValue(timeline).value;
    const render::SideLane::Wait wait = lane_order.Before(*item.touches, item.value, done);
    if (wait.why == render::SideLane::Why::Conflict) {
        const LaneClash clash{item.value, wait.unit, done, lane_order.At(wait.unit, *item.touches)};
        std::scoped_lock lock{lane_clash_mutex};
        lane_clashes[lane_clash_n++ % lane_clashes.size()] = clash;
        ++lane_clash_kinds[static_cast<size_t>(clash.at.kind)];
        lane_clash_ahead += wait.unit - done, lane_clash_passed += item.value - 1 - wait.unit;
    }
    const u64 cv = ++owner_compute_next;
    signals.push_back({.semaphore = timeline, .value = item.value, .stageMask = vk::PipelineStageFlagBits2::eAllCommands});
    submits.push_back({.signalSemaphoreInfoCount = 1, .pSignalSemaphoreInfos = &signals.back()});
    const u32 first_wait = static_cast<u32>(rq_waits.size()), first = static_cast<u32>(rq_cmd_infos.size());
    if (wait.unit != 0) {
        rq_waits.push_back({.semaphore = timeline, .value = wait.unit, .stageMask = vk::PipelineStageFlagBits2::eAllCommands});
    }
    if (async_started) { // (the async compute it depends on is on yet another queue)
        if (const u64 ticket = async_units.Newest(item.touches.get(), AsyncDone()); ticket != 0) {
            rq_waits.push_back({.semaphore = async_timeline, .value = ticket, .stageMask = vk::PipelineStageFlagBits2::eAllCommands});
        }
    }
    vk::Semaphore uploads{};
    if (const u64 batch = Core::Vkb::Upload::LastBufferBatch(uploads); batch != lane_seen_upload) { // (the upload batches have a timeline of their own)
        lane_seen_upload = batch;
        rq_waits.push_back({.semaphore = uploads, .value = batch, .stageMask = vk::PipelineStageFlagBits2::eAllCommands});
        c_lane_behind_upload.fetch_add(1, std::memory_order_relaxed);
    }
    for (u32 i = 0; i < item.count; ++i) {
        rq_cmd_infos.push_back(vk::CommandBufferSubmitInfo{.commandBuffer = item.cmds[i]});
    }
    rq_signals.push_back({.semaphore = compute_timeline, .value = cv, .stageMask = vk::PipelineStageFlagBits2::eAllCommands});
    const u32 waits = static_cast<u32>(rq_waits.size()) - first_wait;
    if (CoordTrace::Armed()) [[unlikely]] {
        CoordTrace::Ev(CoordTrace::SideUnit, 0, item.value, cv, 0);
        for (u32 i = first_wait; i < rq_waits.size(); ++i) {
            if (rq_waits[i].semaphore != uploads) CoordTrace::Ev(CoordTrace::SideWait, 0, item.value, rq_waits[i].value, rq_waits[i].semaphore == timeline ? 2 : 1);
        }
    }
    rq_submits.push_back({.waitSemaphoreInfoCount = waits, .pWaitSemaphoreInfos = waits != 0 ? &rq_waits[first_wait] : nullptr,
                         .commandBufferInfoCount = static_cast<u32>(rq_cmd_infos.size()) - first, .pCommandBufferInfos = &rq_cmd_infos[first],
                         .signalSemaphoreInfoCount = 1, .pSignalSemaphoreInfos = &rq_signals.back()});
    {
        std::scoped_lock lock{route_mutex};
        routed_pending.emplace_back(item.value, cv);
    }
    route_active.store(true, std::memory_order_release);
    lane_order.Sent(item.value, cv, *item.touches);
    if (async_started) async_order.Frame(item.value, {});
    c_lane_waits[static_cast<size_t>(wait.why)].fetch_add(1, std::memory_order_relaxed);
}
/// (owner) a submission of the game's async compute: an empty one of its value in the stream, and its work on its own queue. False: its queue refused it (then it goes on the graphics
/// queue: the command buffers are of the other family, so its work is lost, said once). `flush` hands the graphics queue what was gathered so far
template <class Flush>
void AsyncUnit(const SubmitItem& item, std::vector<vk::SemaphoreSubmitInfo>& signals, std::vector<vk::SubmitInfo2>& submits, u64& gathered_from, Flush&& flush) {
    std::shared_ptr<const render::Touches> touches = item.touches;
    if (!touches) {
        static const auto nobody = [] { auto t = std::make_shared<render::Touches>(); t->open = t->unknown = true; return std::shared_ptr<const render::Touches>{t}; }();
        touches = nobody;
        c_async_unknown.fetch_add(1, std::memory_order_relaxed);
    }
    const u64 done = instance->GetDevice().getSemaphoreCounterValue(timeline).value;
    const render::SideLane::Wait wait = async_order.Before(*touches, item.value, done);
    (wait.unit > done ? c_async_waits : c_async_free).fetch_add(1, std::memory_order_relaxed);
    if (wait.unit >= gathered_from && gathered_from != 0) { // (nobody waits for what is not on its queue yet: the driver would hand everything over from a thread of its own)
        flush();
        gathered_from = 0;
    }
    std::array<vk::SemaphoreSubmitInfo, 3> waits{};
    u32 n = 0;
    if (wait.unit != 0) {
        waits[n++] = vk::SemaphoreSubmitInfo{.semaphore = timeline, .value = wait.unit, .stageMask = vk::PipelineStageFlagBits2::eAllCommands};
    }
    if (const u64 ticket = lane_order.Newest(*touches, ComputeDone()); ticket != 0) { // (the physics question's units that touch the same)
        waits[n++] = vk::SemaphoreSubmitInfo{.semaphore = compute_timeline, .value = ticket, .stageMask = vk::PipelineStageFlagBits2::eAllCommands};
    }
    vk::Semaphore uploads{};
    if (const u64 up = Core::Vkb::Upload::LastBufferBatch(uploads); up != async_seen_upload) {
        async_seen_upload = up;
        waits[n++] = vk::SemaphoreSubmitInfo{.semaphore = uploads, .value = up, .stageMask = vk::PipelineStageFlagBits2::eAllCommands};
    }
    const u64 ticket = ++async_next;
    if (CoordTrace::Armed()) [[unlikely]] { // (testdata/frame-loop/check_queues.py holds every pair of uses against these)
        CoordTrace::Ev(CoordTrace::SideUnit, 0, item.value, ticket, 1);
        for (u32 i = 0; i < n; ++i) {
            if (waits[i].semaphore != uploads) CoordTrace::Ev(CoordTrace::SideWait, 0, item.value, waits[i].value, waits[i].semaphore == timeline ? 2 : 0);
        }
    }
    {
        std::scoped_lock lock{route_mutex};
        async_pending.emplace_back(item.value, ticket);
        async_out.fetch_add(1, std::memory_order_acq_rel); // (before the stream's value can be seen done)
    }
    std::array<vk::CommandBufferSubmitInfo, 2> cmds{};
    for (u32 i = 0; i < item.count; ++i) cmds[i] = vk::CommandBufferSubmitInfo{.commandBuffer = item.cmds[i]};
    const vk::SemaphoreSubmitInfo signal{.semaphore = async_timeline, .value = ticket, .stageMask = vk::PipelineStageFlagBits2::eAllCommands};
    const vk::SubmitInfo2 submit{.waitSemaphoreInfoCount = n, .pWaitSemaphoreInfos = waits.data(), .commandBufferInfoCount = item.count, .pCommandBufferInfos = cmds.data(),
                                 .signalSemaphoreInfoCount = 1, .pSignalSemaphoreInfos = &signal};
    if (const vk::Result result = instance->GetAsyncLaneQueue().submit2(submit); result != vk::Result::eSuccess) {
        LOG_ERROR(Render_Vulkan, "vkb: the async compute queue refused a submission: {}; it stays closed from here on", vk::to_string(result));
        route_failed.store(true);
        lane_gate.Fault();
        if (result != vk::Result::eErrorDeviceLost) (void)instance->GetDevice().signalSemaphore({.semaphore = async_timeline, .value = ticket});
    }
    async_units.Sent(ticket, std::move(touches));
    async_order.Frame(item.value, {}), lane_order.Frame(item.value, {}); // (its number in the stream is an empty submission)
    signals.push_back({.semaphore = timeline, .value = item.value, .stageMask = vk::PipelineStageFlagBits2::eAllCommands});
    submits.push_back({.signalSemaphoreInfoCount = 1, .pSignalSemaphoreInfos = &signals.back()});
    c_async_units.fetch_add(1, std::memory_order_relaxed);
}
/// (owner, its work is on the queue) who waits for the submission knows now what to wait for
void LaneSent(u64 value) {
    u64 ticket = 0;
    {
        std::scoped_lock lock{route_mutex};
        for (const auto& [v, cv] : routed_pending) {
            ticket = v == value ? cv : ticket;
        }
        if (ticket == 0) {
            ticket = std::max<u64>(owner_compute_next, 1); // (done already, and taken off the list by a reader)
        }
        if (const auto it = std::ranges::find_if(lane_values, [&](const auto& v) { return v.first == value; }); it != lane_values.end()) {
            it->second = ticket;
        }
    }
    lane_last_ticket.store(ticket, std::memory_order_release);
    lane_sent.notify_all();
    lane_unsent.fetch_sub(1, std::memory_order_acq_rel); // (route_active is set)
}
u64 owner_graph_retire_ns = 0;

void SubmitterThread() {
    Common::SetCurrentThreadName("vkb:Submit");
    std::vector<SubmitItem> run;
    std::vector<vk::CommandBufferSubmitInfo> cmd_infos;
    std::vector<vk::SemaphoreSubmitInfo> signals;
    std::vector<VkLatencySubmissionPresentIdNV> latencies;
    std::vector<vk::SubmitInfo2> submits;
    std::vector<vk::SemaphoreSubmitInfo> waits;
    u64 sched_gen = 0;
    u64 forget_below = 0; ///< C6d: declarations below it go once the run's audits are done
    for (;;) {
        run.clear();
        {
            std::unique_lock lock{submitter_mutex};
            const u64 w0 = RecNs();
            const auto ready = [] {
                if (submitter_pending.empty()) {
                    return false;
                }
                const auto& first = *submitter_pending.begin();
                return first.first == last_value.load(std::memory_order_acquire) + 1 && !first.second.empty();
            };
            submitter_cv.wait_for(lock, std::chrono::milliseconds(2), ready);
            if (!submitted_batches.empty()) { // C4: the completion step of what the GPU has finished
                const u64 done = instance->GetDevice().getSemaphoreCounterValue(timeline).value;
                while (!submitted_batches.empty() && submitted_batches.front().first <= done) {
                    Core::Vkb::Coord::NoteBatchStep(submitted_batches.front().second, Core::Vkb::Coord::Step::Completed);
                    submitted_batches.pop_front();
                }
            }
            const bool in_order = ready();
            if (!in_order && (Core::Vkb::Coord::Sched() == 0 || submitter_gen == sched_gen)) {
                continue; // (C5a: with the scheduler on, a new hand-over is looked at even when the next value is not ready)
            }
            if (in_order) {
                c_batch_wait_us.fetch_add((RecNs() - w0) / 1000, std::memory_order_relaxed);
            }
            // the longest ready prefix in value order: whole values, then the parts there are of the first value not complete yet (its remainder stays pending)
            u64 expect = last_value.load(std::memory_order_acquire) + 1;
            for (auto it = submitter_pending.begin(); it != submitter_pending.end() && it->first == expect;) {
                bool complete = false;
                while (!it->second.empty() && !complete) {
                    complete = it->second.front().last;
                    run.push_back(it->second.front());
                    it->second.pop_front();
                }
                if (!complete) {
                    parts_sent.insert(expect);
                    break;
                }
                parts_sent.erase(expect);
                issued_ahead.erase(expect);
                decided.erase(expect);
                it = submitter_pending.erase(it);
                ++expect;
            }
            if (Core::Vkb::Coord::Sched() != 0 && submitter_gen != sched_gen) { // C5a: what cannot go in order: may a later unit go ahead?
                sched_gen = submitter_gen;
                const u64 s0 = RecNs();
                SchedStep(expect, run, lock);
                c_sched_step_ns.fetch_add(RecNs() - s0, std::memory_order_relaxed), c_sched_step_n.fetch_add(1, std::memory_order_relaxed);
                forget_below = expect; // (C6d: after this run's audits)
            }
        }
        if (run.empty()) {
            continue;
        }
        cmd_infos.clear(), signals.clear(), latencies.clear(), submits.clear();
        waits.clear(), rq_cmd_infos.clear(), rq_waits.clear(), rq_signals.clear(), rq_submits.clear();
        // (the infos are pointed into: reserve for the worst case so nothing moves)
        cmd_infos.reserve(run.size() * 4 + 4), signals.reserve(run.size() + 2), latencies.reserve(run.size() + 2), submits.reserve(run.size() * 2 + 2);
        waits.reserve(run.size() * 2 + 2), rq_cmd_infos.reserve(run.size() * 4 + 4), rq_waits.reserve(run.size() * 3 + 2), rq_signals.reserve(run.size() * 2 + 2),
            rq_submits.reserve(run.size() * 2 + 2);
        RouteOwnerCollect();
        u64 signaled = 0;
        const u64 lane_done = lane_order.Out() ? ComputeDone() : 0;
        const u64 aside_done = async_started ? AsyncDone() : 0;
        size_t sent = 0;       // submissions of this run the graphics queue has already
        u64 gathered_from = 0; // the first value of the picture among those it has not (0: none)
        const auto flush = [&] {
            if (sent == submits.size()) return;
            std::scoped_lock queue_lock{VkbVulkan::Scheduler::submit_mutex};
            if (const vk::Result result = instance->GetGraphicsQueue().submit2(vk::ArrayProxy<const vk::SubmitInfo2>{static_cast<u32>(submits.size() - sent), submits.data() + sent}); result != vk::Result::eSuccess) {
                LOG_ERROR(Render_Vulkan, "vkb: frame stream submit (batched, {} submissions) failed: {}", submits.size() - sent, vk::to_string(result));
            }
            sent = submits.size();
        };
        const auto send_compute = [&] {
            if (const vk::Result result = instance->GetCoordComputeQueue().submit2(rq_submits); result != vk::Result::eSuccess) {
                LOG_ERROR(Render_Vulkan, "COORD-1212-bazzite: compute queue submit ({} submissions) failed: {}; the compute route is off from here on", rq_submits.size(),
                          vk::to_string(result));
                route_failed.store(true);
                lane_gate.Fault();
                Core::Vkb::Coord::NoteRouteFallback(Core::Vkb::Coord::RouteFallback::Failed);
                // C6 (D11): graphics may already wait for these compute values: unless the device is gone, let the compute queue drain and signal its timeline
                // from the host up to the last value handed out, so no graphics wait and no recycler (SafeCompleted) waits forever. The failed units' work is lost
                // (logged above); the route stays off.
                if (result != vk::Result::eErrorDeviceLost) {
                    (void)instance->GetCoordComputeQueue().waitIdle();
                    const vk::Device device = instance->GetDevice();
                    if (device.getSemaphoreCounterValue(compute_timeline).value < owner_compute_next) {
                        (void)device.signalSemaphore({.semaphore = compute_timeline, .value = owner_compute_next});
                    }
                }
            }
        };
        for (const SubmitItem& item : run) {
            if (item.aside) {
                if (!rq_submits.empty()) { // (the question's units in front of it: on their queue before somebody waits for them)
                    flush();
                    gathered_from = 0;
                    std::scoped_lock queue_lock{VkbVulkan::Scheduler::submit_mutex};
                    send_compute();
                    rq_submits.clear();
                }
                AsyncUnit(item, signals, submits, gathered_from, flush);
                signaled = item.value;
                continue;
            }
            if (gathered_from == 0 && !item.lane) gathered_from = item.value;
            if (item.lane && item.touches) {
                LaneUnit(item, signals, submits);
                signaled = item.value;
                continue;
            }
            if (item.route) [[unlikely]] { // C5b: a routed unit: its value's graphics submission hands its resources over; its work runs on the compute queue
                RouteUnit(item, cmd_infos, signals, submits);
                if (item.last) {
                    signaled = item.value;
                }
                continue;
            }
            vk::CommandBuffer acquire{};
            u64 join_cv = 0;
            if (owner_outstanding_cv != 0 && NeedsJoin(item)) { // C5b: it may touch what the compute queue does: wait for it (and take the resources back)
                join_cv = RouteJoin(item.value, acquire);
            }
            if (lane_order.Out()) {
                if (const u64 ticket = lane_order.Join(item.last ? item.touches.get() : nullptr, lane_done); ticket != 0) {
                    join_cv = std::max(join_cv, ticket);
                    (ticket <= lane_done ? c_lane_joins_free : c_lane_joins).fetch_add(1, std::memory_order_relaxed);
                }
            }
            u64 aside_ticket = 0;
            if (async_started) {
                bool real = false;
                aside_ticket = async_units.Join(item.last ? item.touches.get() : nullptr, aside_done, real);
                if (aside_ticket != 0 && real) c_async_joins.fetch_add(1, std::memory_order_relaxed);
                if (item.last && item.touches) async_order.Frame(item.value, *item.touches);
            }
            if (item.last && item.touches) {
                lane_order.Frame(item.value, *item.touches);
            }
            const u32 first = static_cast<u32>(cmd_infos.size());
            if (acquire) {
                cmd_infos.push_back(vk::CommandBufferSubmitInfo{.commandBuffer = acquire});
            }
            for (u32 i = 0; i < item.count; ++i) {
                vk::CommandBufferSubmitInfo info{};
                info.commandBuffer = item.cmds[i];
                cmd_infos.push_back(info);
            }
            const u32 count = static_cast<u32>(cmd_infos.size()) - first;
            const bool signal = item.last; // C4: a part before the last signals nothing (its value is not done until all of it is)
            if (signal) {
                signals.push_back({.semaphore = timeline, .value = item.value, .stageMask = vk::PipelineStageFlagBits2::eAllCommands});
                signaled = item.value;
            }
            const size_t first_wait = waits.size();
            if (CoordTrace::Armed()) [[unlikely]] {
                if (join_cv != 0) CoordTrace::Ev(CoordTrace::SideWait, 0, item.value, join_cv, 0);
                if (aside_ticket != 0) CoordTrace::Ev(CoordTrace::SideWait, 0, item.value, aside_ticket, 1);
            }
            if (join_cv != 0) {
                waits.push_back({.semaphore = compute_timeline, .value = join_cv, .stageMask = vk::PipelineStageFlagBits2::eAllCommands});
            }
            if (aside_ticket != 0) {
                waits.push_back({.semaphore = async_timeline, .value = aside_ticket, .stageMask = vk::PipelineStageFlagBits2::eAllCommands});
            }
            latencies.push_back({.sType = VK_STRUCTURE_TYPE_LATENCY_SUBMISSION_PRESENT_ID_NV, .pNext = nullptr, .presentID = item.present_id});
            submits.push_back({.pNext = signal && item.present_id != 0 ? &latencies.back() : nullptr, .waitSemaphoreInfoCount = static_cast<u32>(waits.size() - first_wait),
                               .pWaitSemaphoreInfos = waits.size() != first_wait ? &waits[first_wait] : nullptr, .commandBufferInfoCount = count,
                               .pCommandBufferInfos = count != 0 ? &cmd_infos[first] : nullptr, .signalSemaphoreInfoCount = signal ? 1u : 0u,
                               .pSignalSemaphoreInfos = signal ? &signals.back() : nullptr});
        }
        {
            // the physics question in front of the picture's submissions when it waits for none of them: the game waits for its answer, and handing a frame's work over takes the driver 0.1 to 0.3 ms
            const bool lane_first = Core::TestDelay::LaneFirst() && !rq_submits.empty() && std::ranges::none_of(rq_waits, [&](const vk::SemaphoreSubmitInfo& w) { return w.semaphore == timeline && w.value >= run.front().value; });
            if (lane_first) {
                std::scoped_lock queue_lock{VkbVulkan::Scheduler::submit_mutex};
                send_compute();
                c_lane_first.fetch_add(1, std::memory_order_relaxed);
            }
            std::scoped_lock queue_lock{VkbVulkan::Scheduler::submit_mutex};
            for (const SubmitItem& item : run) {
                if (item.last) {
                    Core::Flight::Add(Core::Flight::Kind::QueueSubmit, 0, item.value, 0);
                }
            }
            if (const vk::Result result = sent == submits.size() ? vk::Result::eSuccess : instance->GetGraphicsQueue().submit2(vk::ArrayProxy<const vk::SubmitInfo2>{static_cast<u32>(submits.size() - sent), submits.data() + sent}); result != vk::Result::eSuccess) {
                LOG_ERROR(Render_Vulkan, "vkb: frame stream submit (batched, {} submissions) failed: {}", run.size(), vk::to_string(result));
            }
            // C5b: the compute queue's work after the graphics submissions it waits for (each routed unit waits for its own value; joins release resources back)
            if (!lane_first && !rq_submits.empty()) {
                send_compute();
            }
        }
        for (const SubmitItem& item : run) {
            if (item.chunk != 0 || !item.last) {
                Core::Vkb::CoordTrace::Ev(Core::Vkb::CoordTrace::Chunk, 0, item.value, item.chunk, item.last ? 1 : 0);
                if (item.last) {
                    Core::Vkb::Coord::NoteChunk(item.value, item.chunk, 0, true); // (the parts before it are counted where they are cut)
                }
            }
            if (!item.last) {
                continue;
            }
            TraceSubmitted(item.value);
            if (Head::Timing()) Head::Mark(item.value, [now=SteadyNs()](auto& p){ p.sent=now; });
            Core::Vkb::CoordTrace::Ev(Core::Vkb::CoordTrace::QueueSubmit, 0, item.value);
            if (item.lane) {
                LaneSent(item.value);
            }
            if (item.batch != 0) {
                Core::Vkb::Coord::NoteBatchStep(item.batch, Core::Vkb::Coord::Step::Submitted);
                submitted_batches.emplace_back(item.value, item.batch);
            }
        }
        for (const SubmitItem& item : run) { // C6d: the declaration audits, after the work is on the queue
            if (item.audit && item.fp) {
                const u64 a0 = RecNs();
                Core::Vkb::Coord::AuditDeclared(item.value, *item.fp);
                Core::Vkb::Coord::NoteAudit(RecNs() - a0);
            }
        }
        if (forget_below != 0) {
            Core::Vkb::Coord::ForgetDeclared(forget_below);
            forget_below = 0;
        }
        c_batch_calls.fetch_add(1, std::memory_order_relaxed);
        c_batch_items.fetch_add(run.size(), std::memory_order_relaxed);
        if (run.size() > c_batch_most.load(std::memory_order_relaxed)) {
            c_batch_most.store(run.size(), std::memory_order_relaxed);
        }
        c_submits.fetch_add(run.size(), std::memory_order_relaxed);
        if (signaled != 0) {
            PublishThrough(signaled);
            Core::Vkb::Coord::Graph::NoteSubmittedUpTo(signaled); // C5e: execution readiness of what depends on them
        }
        if (const u64 now = RecNs(); now - owner_graph_retire_ns > 2'000'000) { // C5d: frame data of completed work goes (every 2 ms at most)
            owner_graph_retire_ns = now;
            Core::Vkb::Coord::Graph::Retire(SafeCompleted());
        }
    }
}
void SubmitterHand(const SubmitItem& item) {
    std::scoped_lock lock{submitter_mutex};
    if (!submitter_started) {
        submitter_started = true;
        std::thread{SubmitterThread}.detach();
    }
    submitter_pending[item.value].push_back(item);
    ++submitter_gen;
    submitter_cv.notify_all();
}

u64 SubmitLocked(bool partial) {
    t_rec->jobs_in_cmd = 0;
    if (instance == nullptr) {
        return 0;
    }
    Collect();
    const bool worker = t_rec->value != 0; // R4a: a recording thread's submission (its value handed out when the resolver closed it)
    if (!worker && (!t_rec->current || !t_rec->current_has_work)) {
        c_empty_submits.fetch_add(1, std::memory_order_relaxed);
        return next_value.load(std::memory_order_relaxed);
    }
    const u64 value = worker ? t_rec->value : next_value.load(std::memory_order_relaxed) + 1;
    ConvertPins(t_rec->ring_pins, value); // C6a (D24): its ring data is free once this value is done
    if (!partial && Core::Vkb::Coord::LateWrite::On()) [[unlikely]] { // C6a: the in-place bytes this unit reads, hashed as it goes to the queue
        namespace LW = Core::Vkb::Coord::LateWrite;
        LW::AtSubmit(value, t_rec->fp, static_cast<u8>((t_rec->ticket != 0 ? LW::Held : LW::Stream) | (t_rec->route ? LW::Routed : 0) | (t_on_pool ? LW::Graph : 0)));
    }
    if (t_rec->current) {
        EndPassLocked(EndWhy::Submit);
        if (t_rec->query_open) {
            t_rec->current.endQuery(occlusion_pool, t_rec->query_open_index); // the engine submitted inside the query: it counts what this command buffer drew
            {
                std::scoped_lock blocks_lock{blocks_mutex};
                query_slots[t_rec->query_open_index].pending = true;
                query_slots[t_rec->query_open_index].value = value;
            }
            t_rec->query_open = false;
            c_q_cut_by_submit.fetch_add(1, std::memory_order_relaxed);
            // open item D4-10: the engine's query interval goes on past this submit; our Vulkan query counts only what this command buffer drew
            Core::RareEvents::OpenItem("D4-10", fmt::format("an explicit submit inside an occlusion query (block {:#x}): the query ended at the submit",
                                                            t_rec->query_open_address));
        }
        if (t_rec->stamping && !t_rec->segments.empty()) {
            (void)StampLocked(t_rec->current); // closes the last segment
        }
        (void)t_rec->current.end();
    }
    if (t_rec->stage_cmd) {
        if (t_rec->stage_stamp_open != ~0u) {
            t_rec->stage_cmd.writeTimestamp2(vk::PipelineStageFlagBits2::eAllCommands, stage_stamp_pool, t_rec->stage_stamp_open + 1);
        }
        (void)t_rec->stage_cmd.end();
    }
    // C3b: the submission owner sends it (in value order, batched). C4/C5: any coordination path needs it; a part (partial) always goes through it.
    const bool batched = worker && (Core::TestDelay::BatchSubmit() || Core::Vkb::Coord::NeedsOwner() || partial || t_rec->route ||
                                    LaneOn() || lane_unsent.load(std::memory_order_acquire) != 0 || // (the lane may be switched off between a unit of it and this one)
                                    t_rec->aside || async_used.load(std::memory_order_acquire) || // (from the first unit of that queue on: its order is the owner's)
                                    route_active.load(std::memory_order_acquire)); // (C5b: joins are the owner's)
    if (!batched && route_active.load(std::memory_order_acquire)) [[unlikely]] {
        Core::Vkb::Coord::NoteRouteFallback(Core::Vkb::Coord::RouteFallback::DirectPathActive); // a direct submit while compute work is not joined (counted)
    }
    if (worker && !batched) {
        // R4a: the submissions go to the queue in value order (each one's first barrier covers the ones before it)
        for (u64 last = last_value.load(std::memory_order_acquire); last + 1 != value; last = last_value.load(std::memory_order_acquire)) {
            last_value.wait(last, std::memory_order_acquire);
        }
    } else if (!worker) {
        next_value.store(value, std::memory_order_relaxed);
    }
    std::array<vk::CommandBufferSubmitInfo, 2> cmd_infos{};
    u32 cmd_count = 0;
    if (t_rec->stage_cmd) {
        if (t_rec->stage_stamp_open != ~0u) {
            std::scoped_lock stage_lock{stage_mutex};
            stage_stamped.push_back({value, t_rec->stage_stamp_open});
        }
        t_rec->stage_stamp_open = ~0u;
#if defined(__clang__)
        cmd_infos[cmd_count++] = {.commandBuffer = t_rec->stage_cmd};
#else // GCC: {..} also matches operator=(VkCommandBufferSubmitInfo const&) and is ambiguous
        cmd_infos[cmd_count++] = vk::CommandBufferSubmitInfo{.commandBuffer = t_rec->stage_cmd};
#endif
        t_rec->in_flight.emplace_back(value, t_rec->stage_cmd);
        t_rec->stage_map.clear(); // a copy serves its submission only: the CPU may add to a bound range before a later draw of the same frame
        t_rec->stage_regions.clear();
        t_rec->stage_cmd = vk::CommandBuffer{};
    }
    if (t_rec->current) {
#if defined(__clang__)
        cmd_infos[cmd_count++] = {.commandBuffer = t_rec->current};
#else // GCC: {..} also matches operator=(VkCommandBufferSubmitInfo const&) and is ambiguous
        cmd_infos[cmd_count++] = vk::CommandBufferSubmitInfo{.commandBuffer = t_rec->current};
#endif
    }
    const vk::SemaphoreSubmitInfo signal{.semaphore = timeline, .value = value, .stageMask = vk::PipelineStageFlagBits2::eAllCommands};
    // F2b G4b: the work goes with the Reflex id of the frame the render thread is on (none unless Reflex runs)
    const VkLatencySubmissionPresentIdNV latency{.sType = VK_STRUCTURE_TYPE_LATENCY_SUBMISSION_PRESENT_ID_NV, .pNext = nullptr, .presentID = VkbVulkan::Reflex::SubmitId()};
    if (batched) [[unlikely]] {
        SubmitItem item{.value = value, .count = cmd_count, .present_id = latency.presentID, .last = !partial, .chunk = t_rec->chunk_index,
                        .batch = t_rec->ticket != 0 ? t_rec->ticket - TicketBase : 0};
        t_rec->chunk_index = partial ? t_rec->chunk_index + 1 : 0;
        // C5b: only command buffers of the compute family's pool go to the compute queue; a routed recording made in a graphics pool (it is valid there: its
        // barriers are all-commands, it has no stamps) goes on the graphics queue, counted
        item.route = t_rec->route && (route_same_family || t_rec->pool_compute);
        if (t_rec->route && !item.route) [[unlikely]] {
            Core::Vkb::Coord::NoteRouteFallback(Core::Vkb::Coord::RouteFallback::Failed);
        }
        item.game_queue = t_rec->game_queue;
        if (lane_started && !partial) {
            item.lane = t_rec->lane, item.aside = t_rec->aside;
            if (t_rec->lane_image) { // (not seen so far: no query pass uses one)
                c_lane_images.fetch_add(1, std::memory_order_relaxed);
            } else if (t_rec->touches.open || cmd_count == 0) {
                t_rec->touches.Seal();
                item.touches = std::make_shared<render::Touches>(std::move(t_rec->touches));
            }
            t_rec->touches = {}, t_rec->lane_image = false;
        }
        if (!partial && FootprintsOn()) {
            const u64 t0 = RecNs();
            item.fp = std::make_shared<Core::Vkb::Coord::Footprint>(std::move(t_rec->fp));
            item.fp->Seal();
            Core::Vkb::Coord::NoteFootprintSeen(*item.fp);
            // C6 (D5): what was recorded against what was declared. C6d: the submitter does it after the queue submit (it took 18 us a value on this thread,
            // on the recording's critical path); the declaration is kept until then
            item.audit = Core::Vkb::Coord::DeclareOn() && Core::Vkb::Coord::AuditWanted(value);
            Core::Vkb::Coord::NoteFootprintSubmit(RecNs() - t0, 0);
        }
        if (!partial) {
            t_rec->fp.Clear();
        }
        for (u32 i = 0; i < cmd_count; ++i) {
            item.cmds[i] = cmd_infos[i].commandBuffer;
        }
        if (t_rec->current) {
            t_rec->in_flight.emplace_back(value, t_rec->current, std::exchange(t_rec->keep, {})); // (freed once the value is done: not before the owner submitted it)
        }
        {
            std::scoped_lock ring_lock{ring_mutex};
            frame_ring_bytes = 0;
        }
        if (t_rec->stamping) {
            const u32 pool = static_cast<u32>(t_rec->generation % StampPools);
            std::scoped_lock stamp_lock{stamp_mutex};
            if (t_rec->stamp_count != 0) {
                stamped.push_back({value, t_rec->generation, pool, t_rec->stamp_count, std::move(t_rec->segments), std::move(t_rec->pass_stamps), t_rec->lean, std::move(t_rec->draw_stamps), t_rec->cost_level, std::move(t_rec->costs)});
            } else {
                pool_busy[pool] = false;
            }
            t_rec->segments.clear();
            t_rec->pass_stamps.clear();
            t_rec->draw_stamps.clear();
            t_rec->last_stamp = ~0u;
        }
        t_rec->stamping = false;
        t_rec->current = vk::CommandBuffer{};
        t_rec->current_has_work = false;
        SubmitterHand(item);
        return value;
    }
    const vk::SubmitInfo2 submit{.pNext = latency.presentID != 0 ? &latency : nullptr, .commandBufferInfoCount = cmd_count, .pCommandBufferInfos = cmd_infos.data(),
                                 .signalSemaphoreInfoCount = 1, .pSignalSemaphoreInfos = &signal};
    {
        std::scoped_lock queue_lock{VkbVulkan::Scheduler::submit_mutex};
        Core::Flight::Add(Core::Flight::Kind::QueueSubmit, 0, value, 0); // flight recorder: the frame stream's submission (timeline value)
        if (const vk::Result result = instance->GetGraphicsQueue().submit2(submit); result != vk::Result::eSuccess) {
            LOG_ERROR(Render_Vulkan, "vkb: frame stream submit failed: {}", vk::to_string(result));
        }
    }
    TraceSubmitted(value);
    if (Head::Timing()) Head::Mark(value, [now=SteadyNs()](auto& p){ p.sent=now; });
    Core::Vkb::CoordTrace::Ev(Core::Vkb::CoordTrace::QueueSubmit, 0, value);
    if (t_rec->current) {
        t_rec->in_flight.emplace_back(value, t_rec->current, std::exchange(t_rec->keep, {}));
    }
    {
        std::scoped_lock ring_lock{ring_mutex};
        frame_ring_bytes = 0;
    }
    if (t_rec->stamping) {
        const u32 pool = static_cast<u32>(t_rec->generation % StampPools);
        std::scoped_lock stamp_lock{stamp_mutex};
        if (t_rec->stamp_count != 0) {
            stamped.push_back({value, t_rec->generation, pool, t_rec->stamp_count, std::move(t_rec->segments), std::move(t_rec->pass_stamps), t_rec->lean, std::move(t_rec->draw_stamps), t_rec->cost_level, std::move(t_rec->costs)}); // its pool is freed once read
        } else {
            pool_busy[pool] = false;
        }
        t_rec->segments.clear();
        t_rec->pass_stamps.clear();
        t_rec->draw_stamps.clear();
        t_rec->last_stamp = ~0u;
    }
    t_rec->stamping = false;
    t_rec->current = vk::CommandBuffer{};
    t_rec->current_has_work = false;
    t_rec->fp.Clear();
    t_rec->touches = {};
    PublishThrough(value);
    if (submitter_started) {
        SubmitterPoke(); // C3b: the owner may wait for this value
    }
    c_submits.fetch_add(1, std::memory_order_relaxed);
    return value;
}
} // namespace

u64 LastValue() {
    return std::max(last_value.load(std::memory_order_relaxed), t_through);
}
u64 RecordingValue() {
    return RecValue();
}
namespace {
extern std::atomic<u64> c_prerec_fix_us, c_prerec_fix_regions, c_prerec_collect_us;
nlohmann::json LaneBacklog();
nlohmann::json UnifiedReport();
nlohmann::json PrerecordReport(const Core::DebugServer::Params&) {
    return {{"on", PrerecordOn()},
            {"jobs_recorded_ahead", c_prerec_jobs.load()},
            {"jobs_held_the_old_way", c_prerec_old_way.load()},
            {"old_way_because", {{"query_job", c_prerec_old_by[0].load()}, {"inside_open_query", c_prerec_old_by[1].load()}, {"no_prerecord", c_prerec_old_by[2].load()},
                                 {"unlocked_placeholder_token", c_prerec_old_by[3].load()}, {"debugger", c_prerec_old_by[4].load()}, {"other", c_prerec_old_by[5].load()}}},
            {"segments", c_prerec_segments.load()},
            {"segments_released", c_prerec_released.load()},
            {"cuts", {{"queue_change", c_prerec_cut_queue.load()}, {"mark", c_prerec_cut_mark.load()}, {"game_submit", c_prerec_cut_submit.load()},
                      {"old_way_job", c_prerec_cut_old.load()}, {"cap", c_prerec_cut_cap.load()}}},
            {"lane_record_ms", c_prerec_rec_us.load() / 1000.0},
            {"lane_submit_ms_incl_value_order_wait", c_prerec_submit_wait_us.load() / 1000.0},
            {"ticket_uses", c_prerec_ticket_uses.load()},
            {"value_reads_unhandled_must_be_0", c_prerec_value_unhandled.load()},
            {"staging_given_up_in_lanes", c_prerec_stage_skipped.load()},
            {"releases_inside_an_open_query", c_prerec_open_query_at_release.load()},
            {"lane_segments_waiting", LaneBacklog()},
            {"unified_workers", UnifiedReport()},
            {"submit_parts", {{"stage_fix_ms", c_prerec_fix_us.load() / 1000.0}, {"stage_regions_scanned", c_prerec_fix_regions.load()}, {"collect_ms", c_prerec_collect_us.load() / 1000.0},
                              {"stage_own_overlap", c_stage_own_overlap.load()}, {"stage_in_flight_now", [] {
                                  std::scoped_lock lock{stage_mutex};
                                  return stage_in_flight.size();
                              }()}}},
            {"c3b", {{"batch_submit", Core::TestDelay::BatchSubmit()}, {"no_signal_cut", Core::TestDelay::NoSignalCut()}, {"fur_early", Core::TestDelay::FurEarly()},
                     {"batched_calls", c_batch_calls.load()}, {"batched_submissions", c_batch_items.load()}, {"most_in_one_call", c_batch_most.load()},
                     {"owner_wait_ms", c_batch_wait_us.load() / 1000.0}}}};
}
} // namespace
bool PrerecordOn() {
    static const bool registered = [] {
        Core::DebugServer::Register("/prerecord", "COORD-1212 C3 (TLG_COORD_PRERECORD=1, live /test_delay?prerecord=): held work recorded ahead: jobs, segments, cuts, lane times, checks",
                                    PrerecordReport);
        return true;
    }();
    (void)registered;
    return Core::TestDelay::Prerecord();
}
u64 RecordingValueOrTicket() {
    t_ticket_ok = true;
    const u64 v = RecValue();
    t_ticket_ok = false;
    return v;
}
u64 ResolveValue(u64 value) {
    return ResolveTicket(value);
}
void KeepForCommand(std::shared_ptr<const void> owner) {
    if (owner) t_rec->keep.push_back(std::move(owner));
}
void WhenValue(std::function<void(u64)> then) {
    if (t_rec->value == 0 && t_rec->ticket != 0) {
        t_rec->at_value.push_back(std::move(then));
    } else {
        then(RecValue());
    }
}
thread_local u8 t_slack_next = 0;
void SlackNext(u8 slack) {
    t_slack_next = slack;
}
void NoPrerecordNext(bool reads_value) {
    t_no_prerecord_next = true, t_order_only_next = !reads_value;
}

u64 PictureDoneValue() {
    return instance != nullptr ? instance->GetDevice().getSemaphoreCounterValue(timeline).value : 0;
}
u64 CompletedValue() {
    return instance != nullptr ? SafeCompleted() : 0;
}

void PendTransition(vk::Image image, vk::ImageLayout old_layout, vk::ImageAspectFlags aspect) {
    Core::Vkb::Coord::NoteImage(reinterpret_cast<u64>(static_cast<VkImage>(image)), static_cast<u32>(aspect)); // C5a/C5b: aspect for ownership transfers (always: rare)
    Core::Vkb::Coord::NoteImageLayout(reinterpret_cast<u64>(static_cast<VkImage>(image)), static_cast<u32>(vk::ImageLayout::eGeneral)); // C6 D10: to GENERAL
    pending_transitions.push_back({image, old_layout, aspect});
}

bool RecorderOn() {
    static const bool on = [] {
        const char* e = std::getenv("TLG_VKB_RECORDER");
        const char* o = std::getenv("TLG_VKB_OVERLAP");
        return (e == nullptr || e[0] != '0') && (o == nullptr || o[0] != '0');
    }();
    return on;
}

bool OnRecorder() {
    return on_recorder || !RecorderOn();
}

namespace {
/// issue 111 (CopyInStream): lock held (the recording's), outside a pass, with the stream's hazard barriers as any copy job
void RecordCopiesLocked(vk::CommandBuffer cmd, std::span<const Job::Copy> copies) {
    EndPassLocked(EndWhy::Job + static_cast<u32>(Work::Upload));
    MarkWork(cmd, Work::Upload);
    t_rec->current_has_work = true;
    for (const Job::Copy& c : copies) {
        if (c.source) {
            (void)Hazard(cmd, {BufferUse(c.source, c.source_offset, c.bytes, false), BufferUse(c.destination, 0, c.bytes, true)});
            cmd.copyBuffer(c.source, c.destination, vk::BufferCopy{c.source_offset, 0, c.bytes});
        } else {
            (void)Hazard(cmd, {BufferUse(c.destination, 0, c.bytes, true)});
            cmd.fillBuffer(c.destination, 0, VK_WHOLE_SIZE, 0);
        }
        c_copies_first.fetch_add(1, std::memory_order_relaxed);
        c_copies_first_mb.fetch_add(c.bytes, std::memory_order_relaxed);
    }
}
} // namespace

void CopyInStream(vk::Buffer source, u64 source_offset, vk::Buffer destination, u64 bytes) {
    const Job::Copy c{source, source_offset, destination, bytes};
    if (t_preparing != nullptr) {
        t_preparing->copies_first.push_back(c);
        return;
    }
    if (on_recorder && RecorderOn() && t_in_locked_run && t_rec != nullptr && t_rec->current) {
        const Work was = t_rec->current_work; // a job's Run (the single recorder): its lock is held, its command buffer begun; its own kind is back after
        RecordCopiesLocked(t_rec->current, std::span<const Job::Copy>{&c, 1});
        MarkWork(t_rec->current, was);
        c_copies_first_in_run.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    c_copies_first_own_job.fetch_add(1, std::memory_order_relaxed); // (not from a job's Prepare or Run: a job of its own, behind what is queued)
    Defer(Work::Upload, [c](vk::CommandBuffer cmd) { RecordCopiesLocked(cmd, std::span<const Job::Copy>{&c, 1}); });
}

namespace {
std::atomic<u64> c_held_at_split{0};
size_t HeldCount();
void RunJobBody(Job& job, bool lock_held);
void RunJob(Job& job, bool lock_held) {
    const Core::C8::Reads::JobScope reads{job.c8_guard, Core::C8::Reads::Role::JobRun}; // r3g5 H1 (no-op for an untagged job)
    struct InRun { // C6a (D24): what the ring hands out now is the recording's; the job's own ring data goes with it
        explicit InRun(Job& j) {
            ++t_in_run;
            MergePins(t_rec->ring_pins, j.ring_pins);
        }
        ~InRun() {
            --t_in_run;
        }
    } in_run{job};
    if (Core::Vkb::CoordTrace::Armed() && job.coord_id != 0) [[unlikely]] { // COORD-1212 trace: its recording, and the ranges it declares meanwhile
        Core::Vkb::CoordTrace::SetCurrent(job.coord_id);
        Core::Vkb::CoordTrace::Ev(Core::Vkb::CoordTrace::RecBegin, job.coord_id, t_rec->value);
        RunJobBody(job, lock_held);
        Core::Vkb::CoordTrace::Ev(Core::Vkb::CoordTrace::RecEnd, job.coord_id);
        Core::Vkb::CoordTrace::SetCurrent(0);
        return;
    }
    if (Core::G0Census::On()) [[unlikely]] { // G0 census: recording time by the job's pass class
        const u8 cls = job.g0_class;
        const auto t0 = std::chrono::steady_clock::now();
        RunJobBody(job, lock_held);
        Core::G0Census::NoteRecord(cls, static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count()));
        return;
    }
    RunJobBody(job, lock_held);
}
void RunJobBody(Job& job, bool lock_held) {
    t_job_census_tag = job.census_tag, t_job_census_program = job.census_program;
    if (job.locked || !job.transitions.empty()) {
        const bool shared = t_rec == &shared_rec; // R4a: a recording thread's state is its own (no lock; its submission is cut by the resolver)
        std::unique_lock lock{mutex, std::defer_lock};
        if (shared && !lock_held) {
            lock.lock();
        }
        const vk::CommandBuffer cmd = Begin();
        if (!job.transitions.empty()) {
            EndPassLocked(EndWhy::Transition); // a barrier: outside a render pass
            std::vector<vk::ImageMemoryBarrier2> barriers;
            barriers.reserve(job.transitions.size());
            for (const Transition& t : job.transitions) {
                barriers.push_back({.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                                    .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
                                    .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                                    .dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
                                    .oldLayout = t.old_layout,
                                    .newLayout = vk::ImageLayout::eGeneral,
                                    .image = t.image,
                                    .subresourceRange = {t.aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS}});
            }
            cmd.pipelineBarrier2({.imageMemoryBarrierCount = static_cast<u32>(barriers.size()), .pImageMemoryBarriers = barriers.data()});
            t_rec->current_has_work = true;
            if (FootprintsOn()) [[unlikely]] { // C5a: a layout change writes the whole image
                for (const Transition& t : job.transitions) {
                    t_rec->fp.Add(reinterpret_cast<u64>(static_cast<VkImage>(t.image)), 0, ~0ull, true, 7, true);
                }
            }
        }
        if (job.locked) {
            if (!job.copies_first.empty()) {
                RecordCopiesLocked(cmd, job.copies_first); // issue 111: in front of the job that asked for them
            }
            if (job.work != Work::Draw) {
                EndPassLocked(EndWhy::Job + static_cast<u32>(job.work));
            }
            MarkWork(cmd, job.work);
            t_rec->current_has_work = true;
            t_in_locked_run = true;
            const u32 uses_before = t_rec->fp.uses, touches_before = t_rec->touch_calls;
            t_recorded_nothing = false;
            job.Run(cmd);
            t_in_locked_run = false;
            if (t_rec->cost_level != 0 && t_rec->current) [[unlikely]] {
                const auto* wrapped = dynamic_cast<const FnJob<std::function<void(vk::CommandBuffer)>>*>(&job); // (what is in the wrapper names the function that made it)
                CostStamp(t_rec->current, Core::Vkb::GpuCosts::Job, Core::Vkb::GpuCosts::JobName(wrapped != nullptr ? wrapped->f.target_type().name() : typeid(job).name()));
            }
            if (lane_started && t_rec->touch_calls == touches_before && job.query == 0 && !t_recorded_nothing) { // (GPU work that declared nothing: it may touch anything)
                t_rec->touches.unknown = true;
                c_lane_undeclared[static_cast<size_t>(job.work) % c_lane_undeclared.size()].fetch_add(1, std::memory_order_relaxed);
                std::scoped_lock names{undeclared_names_mutex};
                ++undeclared_names[typeid(job).name()];
            }
            if (FootprintsOn()) [[unlikely]] { // C5a: what the footprint cannot vouch for
                if (job.query != 0) {
                    t_rec->fp.unknown |= Core::Vkb::Coord::UnknownQuery;
                }
                if (job.no_prerecord && Core::Vkb::Coord::CpuConsumerBoundary()) {
                    t_rec->fp.unknown |= Core::Vkb::Coord::UnknownCpuConsumer;
                }
                if (t_rec->fp.uses == uses_before && job.query == 0) {
                    t_rec->fp.unknown |= Core::Vkb::Coord::UnknownUndeclared; // GPU work that declared nothing
                }
            }
            if (const u32 split = SplitJobs(); shared && split != 0 && (t_rec->jobs_in_cmd += job.weight) >= split && !t_rec->query_open) {
                (void)SubmitLocked(); // its records (none: the engine's fences go with the engine's submits) need nothing
                c_splits.fetch_add(1, std::memory_order_relaxed);
                c_held_at_split.fetch_add(HeldCount(), std::memory_order_relaxed); // issue 74: held work stays out of a split (the mutex is held)
            }
            return;
        }
    }
    job.Run(vk::CommandBuffer{});
}

/// R4a (note 65): TLG_VKB_RECORDERS=N (default 2; N=1: the single recorder). The recorder thread becomes the resolver: it runs the
/// unlocked jobs (submits, deletions, the objects tick) and each job's Prepare (a draw's late buffers) in order, and cuts the stream into submissions (at the engine's
/// submits and every TLG_VKB_SPLIT jobs, never inside an occlusion query). Each submission is recorded whole by one of N recording threads, in turn, into its own
/// command buffer (each begins with a full barrier and ends its pass, as every submission did) and goes to the queue in value order.
u32 Recorders() {
    static const u32 n = [] {
        const char* e = std::getenv("TLG_VKB_RECORDERS");
        return e != nullptr && e[0] != 0 ? std::clamp(static_cast<u32>(std::atoi(e)), 1u, 4u) : 2u;
    }();
    return RecorderOn() ? n : 1u;
}
/// A submission is opened on a recording thread at its first job (its timeline value handed out then) and streamed to it in batches while the resolver
/// works on, so the recording runs beside the engine as it did on the single recorder; the close only marks its end.
struct Item {
    Job* job; ///< null: the end of the submission `value`
    u64 value;
};
struct Worker {
    std::mutex m;
    std::condition_variable cv;
    std::vector<Item> items;
    bool waiting = false;
    Rec rec;
};
constexpr u32 MaxWorkers = 4;
std::array<Worker, MaxWorkers> workers;
void WorkerThread(u32 index);
std::atomic<u64> closed_value{0}; ///< the last submission the resolver closed (Drain waits until it is on the queue)
// run-ahead placeholders (2026-12-02, TLG_VKB_SPLICE_AHEAD): runners that prepare and record a worker pass's submission while the resolver goes on
std::atomic<u32> g_ahead_open{0};   ///< runners still preparing (the resolver's in-order jobs wait until 0)
std::atomic<u64> g_ahead_seq{0};    ///< the newest runner's number
thread_local u64 t_ahead_seq = 0;   ///< a runner: its number
std::atomic<u64> c_ahead_splices{0}, c_ahead_no_runner{0}, c_ahead_query_open{0}, c_ahead_held_jobs{0}, c_ahead_held_us{0}, c_ahead_runner_wait_us{0},
    c_ahead_jobs{0}, c_ahead_unlocked{0}, c_ahead_held_work{0};
Worker* open_worker = nullptr;    ///< the resolver's open submission (none: null)
Worker lane_worker;               ///< exp-shadow-scene: records the query lane's submissions (its command pool is of the compute family)
bool open_lane = false;           ///< (resolver) what is added now belongs to one
Worker async_worker;              ///< records the game's async compute for its own queue
bool open_aside = false;          ///< (resolver) the open submission is one of those
u64 open_value = 0;
u32 open_jobs = 0;
bool open_query = false;
u64 open_query_address = 0; ///< D4-10: the block of the open query
bool resume_query = false;  ///< D4-10: a submission closed inside a query: the next one begins with its continuation
/// (resolver) may this released job go to the async queue
bool GoesAside(const Job& job) {
    // beside the picture the work takes about 2.6 times as long, and one queue's wait for the other costs 0.1 to 0.2 ms: what is read soon stays in line (level 1: only the
    // particles aside, 2: wetness too, 3: all of it; testdata/frame-loop/async_overlap.py)
    if (job.queue < 3 || job.queue > 5 || open_lane || !AsyncOn() || (Core::TestDelay::AsyncLane() < 3 && (job.slack == 0 || job.slack > Core::TestDelay::AsyncLane()))) {
        return false;
    }
    const auto no = [](u32 why) {
        c_async_refused[why].fetch_add(1, std::memory_order_relaxed);
        return false;
    };
    if (job.token || job.splice || job.mark != 0 || !job.locked) return no(0);
    if (open_query || resume_query || job.query != 0) return no(1);
    if (job.no_prerecord && !job.order_only) return no(2); // (somebody may wait for the submission by its number alone)
    if (!job.transitions.empty()) return no(3);
    if (job.work != Work::Dispatch && job.work != Work::CopyBuffer && job.work != Work::Fill && job.work != Work::CopyGds) return no(4);
    if (Core::Vkb::Coord::Graph::On() || Recorders() < 2) return no(5);
    return true;
}
std::vector<Item> batch; ///< items for open_worker not handed over yet
// ---------------------------------------------------------------------------------------------------- COORD-1212-bazzite C5f / C5g: graph-driven, pass-aware recording
// With graph mode (/coord?graph=1, taken at a submission boundary) a stream submission is a task of the frame graph. The graph dispatches it into the ready
// queue of its pass kind as soon as it is recordable (it has its value; nothing it records is made by another recording); the shared pool's threads take
// tasks: each prefers one pass kind (index % 4 when the pool has four or more threads) and takes another kind's oldest task when that one is older than its
// own by more than the pool's size (work stealing; nothing is tied to a thread). Items stream to the task while the resolver goes on, as they did to a worker.
// The task's submission goes to the owner (it orders by value), so recording order is free.
struct Lane;
struct PoolTask {
    u64 value{};
    u64 gid{};
    u8 kind{3};
    bool dispatched{}; ///< (resolver) in a ready queue (once its pass kind is known: PassCut jobs of one kind, or its close)
    std::mutex m;
    std::condition_variable cv;
    std::vector<Item> items;
    std::atomic<bool> has_items{false}; ///< D23: items wait (set with them under m; read by its worker while it sleeps on its lane)
    Lane* lane{};                        ///< (m) D23: the lane of the worker recording it, which sleeps on the lane's condition while the task waits on its producer
};
std::mutex pool_m;
std::condition_variable pool_cv;
std::array<std::deque<PoolTask*>, 4> pool_ready; ///< (pool_m) per pass kind, in value order
std::atomic<u32> pool_ready_n{0};                ///< (written under pool_m) tasks in the ready queues (D23: a sleeping worker's wake condition)
std::atomic<u32> pool_recording{0};
bool pool_started = false;
std::array<Rec, 8> pool_recs;
PoolTask* open_task = nullptr;    ///< (resolver) graph mode: the open stream task
u32 open_task_kind_jobs = 0;      ///< (resolver) jobs of the open task's dominant kind
std::array<u32, 4> open_task_kinds{}; ///< (resolver) the open task's jobs by pass kind (weight)
Worker graph_sentinel;            ///< open_worker while a graph task is open (only its non-null-ness is used)
void PoolDispatch(PoolTask* t);
std::atomic<u64> c_r4a_submissions{0}, c_r4a_jobs{0}, c_r4a_transition_jobs{0}, c_r4a_worker_waits{0}, c_r4a_batches{0};
struct TransitionJob final : Job {
    void Run(vk::CommandBuffer) override {}
};

/// Issue 74 (TLG_VKB_RELEASE_AT_SUBMIT, default on; =0: every cut sends all work made so far, as before). The stream is one list of jobs in call order, cut into GPU
/// submissions at the game's submits of its queues and every TLG_VKB_SPLIT jobs. Before, every cut sent all of it: an async compute submit (or a split) also sent
/// device context work the game had not submitted yet, and the GPU read data the game still writes between its call and its graphics submit (the still walls' light
/// list, issue 74). Now a job of a game queue (Job::queue) is held until the game's submit of that queue, then goes in stream order; work of no queue goes at the
/// next cut. The game's GPU waits between its queues are kept: a queue's held work behind a wait for a label (NoteWait) whose signal (NoteSignal, earlier in the
/// stream) is still held stays held until that signal has gone, as the console's queue stops at the wait. A split cuts only released work. Each held job's Prepare
/// (its late buffer lookups) still runs in stream order, where it is made: our tables follow the engine's deletions in that order (R2a). Its layout changes go into
/// the stream at once (images keep one layout: later work of another queue may use the image). Nothing of ours waits on held work: a held job has no timeline value
/// until it is in a submission. The R4a path: the resolver's (no lock). The single recorder and the direct path: under `mutex`.
bool ReleaseAtSubmitOn() {
    return Core::TestDelay::ReleaseHold(); // (TLG_VKB_RELEASE_AT_SUBMIT is its default; /test_delay?release_hold= changes it live, COORD-1212 C2 bound)
}
constexpr u8 MarkSignal = 1, MarkWait = 2;
/// query round trip trace (TLG_QUERY_TRACE=1, off): the query unit's submission content (resolver thread)
void TraceQueryUnit(u32 seq, const std::vector<std::unique_ptr<Job>>& released) {
    const u32 foreign = open_worker != nullptr ? open_jobs : 0u;
    std::array<u32, static_cast<size_t>(Work::Count)> by_kind{};
    u32 waits = 0, signals = 0;
    for (const std::unique_ptr<Job>& job : released) {
        if (job->mark == MarkWait) {
            ++waits;
        } else if (job->mark == MarkSignal) {
            ++signals;
        } else if (static_cast<size_t>(job->work) < by_kind.size()) {
            ++by_kind[static_cast<size_t>(job->work)];
        }
    }
    Core::QueryTrace::NoteUnitContent(seq, foreign, by_kind.data(), static_cast<u32>(by_kind.size()), waits, signals);
}
struct MarkJob final : Job {
    void Run(vk::CommandBuffer) override {}
    u64 label{};
};
u64 LabelOf(const Job& job) {
    return static_cast<const MarkJob&>(job).label;
}
struct Held {
    std::unique_ptr<Job> job;
    u64 graphics_cut; ///< the graphics submits that released before it was held
    u64 seq;          ///< external publication only (also covers its callback)
    bool consumer{};  ///< admitted by the port behind an unpublished same-queue producer
    bool Ready() const { return consumer || seq!=0; }
};
std::deque<Held> held;
std::array<u32, 65> held_count{};          ///< held entries per queue
std::unordered_map<u64, u32> held_signals; ///< held signal marks per label
std::array<u64, 65> submit_seq{};          ///< the game's submits per queue
/// After a cut: per queue, the oldest submit whose work is still held (behind a wait; ~0: none), and the number of the submit just made
struct Snapshot {
    std::array<u64, 65> oldest_waiting;
    u64 seq;
};
Snapshot snapshot{};
u64 graphics_cuts = 0;
/// A compute queue's job still held at the second graphics submit after it was held goes then (our objects are destroyed three graphics submits after their delete);
/// more than MaxHeld held jobs: all go at once. Both are counted (released_early) and should never happen.
constexpr size_t MaxHeld = 1u << 17;
render::Tally c_held{0};
std::atomic<u64> c_held_most{0}, c_released{0}, c_held_at_compute_cut{0}, c_held_at_graphics_cut{0}, c_released_early{0}, c_submit_no_queue{0};
std::atomic<u64> c_signals_held{0}, c_waits_held{0}, c_wait_blocks{0}, c_done_later{0}, c_done_later_most_jobs{0}, c_wait_before_signal{0}, c_flip_graphics_waiting{0};
std::atomic<bool> graphics_waiting{false}; ///< after the last cut: submitted device context work is still held behind a wait
std::array<std::atomic<u64>, 65> c_held_by_queue{};
size_t HeldCount() {
    return held.size();
}
// ---------------------------------------------------------------------------------------------------- COORD-1212 C3: held work recorded ahead
// (TLG_COORD_PRERECORD=1, off; documents/native plan/render-coordination-plan.md). Issue 74 holds a game queue's work until the game's submit of that queue: the GPU
// must not run it earlier (the game still writes its data between the call and the submit). Before C3 the work was also *recorded* only after that submit, so ~880
// jobs a frame (heaviest) were recorded between the game's submit and vkQueueSubmit (C0: 2.7-3.2 ms). Now a held job that may be is handed to a pre-recording thread
// (a lane) at once and recorded into a segment: one command buffer of one game queue, in stream order. A token takes its place among the held work, so holding,
// releasing, marks and waits work as before. At the release the resolver closes its open submission and gives the segment the next timeline value: the lane submits
// it in value order (SubmitLocked), with the stream's leading full barrier, so every barrier holds in GPU execution order, whatever order the CPU recorded in; inside
// a segment, recording order is execution order. A segment ends at a queue change, a mark (signal / wait), the game's submit, a job that stays held the old way and
// SegmentCap jobs, so a release always takes whole segments. Recorded ahead only: locked work without a query, outside an open query of its queue, not marked
// no_prerecord (its recording reads the exact timeline value: readbacks, AA, dumps), not in debugger mode. The staging ring and descriptor recycling take a ticket
// for the segment's value; a pre-recording thread never blocks on the ring (it reads in place instead).
void RaiseClosed(u64 value);
struct PrerecSegment {
    u64 id{};
    u8 queue{};
    u32 lane{};
    u32 jobs{};
    u32 weight{}; ///< draws in it (a batch counts its draws), for the cap
    bool closed{}; ///< (lane) no more jobs
    std::atomic<u64> value{0}; ///< set at the release
    Rec rec;
    Core::Vkb::Coord::Footprint decl; ///< C5a (resolver): the uses its jobs' producers published
    bool all_declared = true;         ///< C5a (resolver): every job of it published its uses
    bool declare_pending = false;     ///< C6d (D25): released with a declaration the lane seals and publishes (set before the value; the lane's from then on)
    u64 gid = 0;                      ///< C5h: its task in the frame graph (0: graph mode was off when it opened)
};
struct PrerecItem {
    PrerecSegment* seg{};
    std::unique_ptr<Job> job; ///< null: the segment is closed
};
struct Lane {
    std::mutex m;
    std::condition_variable cv;
    std::deque<PrerecItem> items;
    std::deque<PrerecSegment*> order; ///< (m) its segments not submitted yet, in the order they were opened
    Rec home;                         ///< the command pool, and the submitted command buffers until done
    std::atomic<bool> released{false};
    bool waiting{};                   ///< (m) the lane's thread sleeps on cv (any posting wakes it)
    bool idle{};                      ///< (m) D23: ... and has no work at all (a dispatched stream task may wake it)
    std::atomic<bool> has_items{false}; ///< (set under m) items were posted (D23: read without m between a stream task's jobs)
    std::atomic<bool> in_task{false};   ///< D23: its thread records a stream task (counted in its load)
    std::vector<PrerecItem> local;    ///< (resolver) items not handed over yet (handed in batches: one wake-up per batch, not per job)
    bool started{};
    Rec compute_home;                 ///< C5b: the compute family's pool and its submitted command buffers (a queue of another family only)
    Rec task_rec;                     ///< D23: the stream tasks its thread records (its own command pool)
};
constexpr u32 PrerecLanes = 3, MaxLanes = 8, SegmentCap = 256, LaneBatch = 32;
u32 next_lane = 0; ///< (resolver) segments go round-robin over the lanes (any queue): the submission order is by value, not by lane
std::array<Lane, MaxLanes> lanes;
/// D23: the lanes in use: with unified workers and the graph, one per worker (Graph::PoolSize); otherwise the three held lanes
u32 ActiveLanes() {
    return Core::Vkb::Coord::UnifiedWorkers() && Core::Vkb::Coord::Graph::On() ? std::min(Core::Vkb::Coord::Graph::PoolSize(), MaxLanes) : PrerecLanes;
}
PrerecSegment* open_seg = nullptr;           ///< (resolver)
u64 last_released_id = ~0ull; ///< (resolver) the id of the segment released last (ids are never reused; segment ids start at 0)
u64 last_released_value = 0;                 ///< (resolver) its value
std::array<bool, 65> held_query_open{};      ///< (resolver) a query began in the queue's held work and has not ended
u64 next_segment = 0;

void PrerecLaneThread(u32 index);
void PrerecFlushLane(Lane& l) {
    if (l.local.empty()) {
        return;
    }
    bool wake = false;
    {
        std::scoped_lock lock{l.m};
        for (PrerecItem& item : l.local) {
            l.items.push_back(std::move(item));
        }
        l.has_items.store(true, std::memory_order_release);
        wake = l.waiting;
    }
    l.local.clear();
    if (wake) {
        l.cv.notify_one();
    }
}
/// (resolver) everything posted goes to its lane now (before the resolver sleeps, at a release, at a game submit)
void PrerecFlush() {
    for (Lane& l : lanes) {
        PrerecFlushLane(l);
    }
}
void PrerecPost(PrerecSegment* seg, std::unique_ptr<Job> job) {
    Lane& l = lanes[seg->lane];
    const bool close = !job;
    l.local.push_back({seg, std::move(job)});
    if (close || l.local.size() >= LaneBatch) {
        PrerecFlushLane(l);
    }
}
/// (resolver) the open segment ends here
void PrerecClose(std::atomic<u64>& why) {
    if (open_seg == nullptr) {
        return;
    }
    why.fetch_add(1, std::memory_order_relaxed);
    if (open_seg->gid != 0) { // C5h: the segment's task closes with what its jobs published
        if (Core::Vkb::Coord::Footprint* fp = Core::Vkb::Coord::Graph::TaskFootprint(open_seg->gid); fp != nullptr) {
            *fp = open_seg->decl;
        }
        (void)Core::Vkb::Coord::Graph::Close(open_seg->gid);
    }
    PrerecPost(open_seg, nullptr);
    open_seg = nullptr;
}
/// COORD-1212-bazzite C5b (resolver): a held job of a game compute queue that may run on our compute queue: buffer and dispatch work only (no pass, no image
/// copy or clear: those need the graphics queue for some formats), no layout change, not read back. Its segment holds only such jobs.
bool Routable(const Job& job) {
    if (dedicated_lane || !Core::Vkb::Coord::ComputeRoute()) {
        return false;
    }
    using F = Core::Vkb::Coord::RouteFallback;
    const auto no = [](F why) {
        Core::Vkb::Coord::NoteRouteFallback(why);
        return false;
    };
    if (!route_ready) {
        return no(F::NoQueue);
    }
    if (route_failed.load(std::memory_order_relaxed)) {
        return no(F::Failed);
    }
    if (Recorders() <= 1) {
        return no(F::SingleRecorder);
    }
    if (job.queue == 0 || job.queue > 64) {
        return no(F::NotComputeQueue);
    }
    const u32 kind = job.work == Work::Dispatch ? 1u : job.work == Work::CopyBuffer ? 2u : job.work == Work::Fill ? 4u : job.work == Work::CopyGds ? 8u : 0u;
    if ((kind & Core::Vkb::Coord::RouteKinds()) == 0) {
        return no(F::WorkKind);
    }
    if (const u32 only = Core::Vkb::Coord::RouteQueue(); only != 0 && job.queue != only) {
        return no(F::NotComputeQueue);
    }
    if (!job.transitions.empty()) {
        return no(F::Transitions);
    }
    if (job.no_prerecord) {
        return no(F::NoPrerecord);
    }
    return true;
}
/// (resolver, in Hold after the job's layout changes went out) true: `job` is now a token, its real job went to a lane
std::atomic<u64> c_published_jobs{0};
std::array<std::atomic<u64>, static_cast<size_t>(Work::Count)> c_unpublished_jobs{}; ///< C5c: per work kind, jobs that could not publish their uses
/// C5c: a job's published uses into a segment's declared footprint, with the buffer copies its Prepare put in front of it
bool PublishJob(const Job& job, Core::Vkb::Coord::Footprint& decl) {
    struct Sink final : UseSink {
        Core::Vkb::Coord::Footprint& fp;
        explicit Sink(Core::Vkb::Coord::Footprint& f) : fp(f) {}
        void Add(const Use& u) override {
            fp.Add(u.handle, u.begin, u.end, u.write, 7, u.image);
        }
    } sink{decl};
    if (!job.Publish(sink)) {
        return false;
    }
    for (const Job::Copy& c : job.copies_first) {
        if (c.source) {
            sink.Add(BufferUse(c.source, c.source_offset, c.bytes, false));
        }
        sink.Add(BufferUse(c.destination, 0, VK_WHOLE_SIZE, true)); // (the destination offset is not kept: the whole buffer, conservatively)
    }
    return true;
}
std::atomic<u64> c_ahead_units{0}, c_ahead_later{0};
/// `level` != 0: only where record_ahead lets a command buffer begin, on as many lanes
bool PrerecTake(std::unique_ptr<Job>& job, u32 level = 0, bool alone = false) {
    const u8 q = job->queue;
    if (job->mark != 0) {
        // a wait stops its queue's release there (Pump): a segment must end at it. A signal does not stop it (C3b no_signal_cut: the segment goes on; the signal
        // stays a held item in its place, so it goes in stream order and the waits behind it are met as before)
        if (job->mark == MarkWait || !Core::TestDelay::NoSignalCut()) {
            PrerecClose(c_prerec_cut_mark);
        }
        return false;
    }
    if (job->query != 0) {
        held_query_open[q] = job->query > 0;
    }
    const bool ahead = job->locked && job->query == 0 && !held_query_open[q] && !job->no_prerecord && !job->splice && !job->token && q <= 64 &&
                       !Core::FrameWalk::DebuggerMode();
    if (!ahead) {
        const u32 why = job->query != 0 ? 0u : held_query_open[q] ? 1u : job->no_prerecord ? 2u : (!job->locked || job->splice || job->token) ? 3u : Core::FrameWalk::DebuggerMode() ? 4u : 5u;
        c_prerec_old_by[why].fetch_add(1, std::memory_order_relaxed);
        PrerecClose(c_prerec_cut_old);
        c_prerec_old_way.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    const bool route = Routable(*job);
    if (open_seg != nullptr && open_seg->rec.route != route) {
        PrerecClose(c_prerec_cut_route);
    }
    if (open_seg != nullptr && open_seg->queue != q) {
        PrerecClose(c_prerec_cut_queue);
    } else if (open_seg != nullptr && (open_seg->jobs >= SegmentCap || open_seg->weight >= (Core::TestDelay::SegCap() != 0 ? Core::TestDelay::SegCap() : std::max(SplitJobs(), 1u)))) {
        PrerecClose(c_prerec_cut_cap);
    }
    if (open_seg == nullptr && level != 0) {
        if (!alone && !record_ahead.MayOpen()) {
            return false;
        }
        c_ahead_units.fetch_add(1, std::memory_order_relaxed);
    }
    if (open_seg == nullptr) {
        open_seg = new PrerecSegment;
        open_seg->id = ++next_segment;
        open_seg->queue = q;
        open_seg->rec.route = route; // C5b: recorded for the compute queue
        open_seg->rec.game_queue = q;
        const u32 active = level != 0 ? std::min(level, 2u) : ActiveLanes();
        open_seg->lane = next_lane++ % active;
        if (Core::Vkb::Coord::Graph::On()) { // C5h: a task of the frame graph; the graph sends it to the least loaded lane
            open_seg->gid = Core::Vkb::Coord::Graph::Open(0, q, true);
            size_t best = ~size_t{0};
            for (u32 i = 0; i < active; ++i) {
                std::scoped_lock lane_lock{lanes[i].m};
                const size_t load = lanes[i].order.size() + lanes[i].items.size() + (lanes[i].in_task.load(std::memory_order_relaxed) ? 1 : 0); // (D23)
                if (load < best) {
                    best = load, open_seg->lane = i;
                }
            }
        }
        Core::Vkb::Coord::NoteBatchStep(open_seg->id, Core::Vkb::Coord::Step::Published);
        ticket_values[open_seg->id & 8191].store(0, std::memory_order_release);
        c_prerec_segments.fetch_add(1, std::memory_order_relaxed);
        Lane& l = lanes[open_seg->lane];
        {
            std::scoped_lock lock{l.m}; // (known to its lane from the start: it submits its segments in value order, see PrerecLaneThread)
            l.order.push_back(open_seg);
        }
        if (!l.started) {
            l.started = true;
            std::thread{PrerecLaneThread, open_seg->lane}.detach();
        }
    }
    auto token = std::make_unique<TransitionJob>();
    token->token = true;
    token->queue = q;
    token->work = job->work;
    token->coord_id = job->coord_id;
    job->coord_index = open_seg->jobs; // C4: its place in its batch
    const u64 pj0 = RecNs();
    const bool published = (FootprintsOn() || open_seg->gid != 0) && PublishJob(*job, open_seg->decl);
    c_publish_ns.fetch_add(RecNs() - pj0, std::memory_order_relaxed), c_publish_n.fetch_add(1, std::memory_order_relaxed);
    if (published) { // C5a / C5c: publication (before recording, separate from the release)
        c_published_jobs.fetch_add(1, std::memory_order_relaxed);
        if (open_seg->gid != 0) {
            Core::Vkb::Coord::Graph::AddJob(open_seg->gid, static_cast<Core::Vkb::Coord::Graph::Pass>(job->PassKind()), job->weight, true, 0, job->PassShape());
        }
    } else {
        if (open_seg->gid != 0) {
            Core::Vkb::Coord::Graph::AddJob(open_seg->gid, static_cast<Core::Vkb::Coord::Graph::Pass>(job->PassKind()), job->weight, false, 0, job->PassShape());
        }
        open_seg->all_declared = false;
        c_unpublished_jobs[static_cast<size_t>(job->work) % c_unpublished_jobs.size()].fetch_add(1, std::memory_order_relaxed);
    }
    token_segment.emplace(token.get(), TokenSeg{open_seg, open_seg->id});
    ++seg_tokens[open_seg->id].left;
    ++open_seg->jobs;
    open_seg->weight += job->weight;
    c_prerec_jobs.fetch_add(1, std::memory_order_relaxed);
    PrerecPost(open_seg, std::move(job));
    job = std::move(token);
    return true;
}
/// (resolver) a released token: its segment gets the next value (once), after what the resolver put in the stream so far
void PrerecRelease(Job* token) {
    const auto it = token_segment.find(token);
    if (it == token_segment.end()) {
        return;
    }
    const TokenSeg ts = it->second;
    token_segment.erase(it);
    SegTokens& st = seg_tokens[ts.id];
    if (st.released) { // (its segment may be deleted already: never touch ts.seg here; by id, never by address, 2026-12-12)
        Core::Vkb::CoordTrace::Ev(Core::Vkb::CoordTrace::Add, token->coord_id, st.value);
        if (--st.left == 0) {
            seg_tokens.erase(ts.id);
        }
        return;
    }
    // The first release of this segment: it is alive (its lane deletes it only after the value below is set).
    PrerecSegment* seg = ts.seg;
    last_released_id = seg->id;
    if (seg == open_seg) {
        PrerecClose(c_prerec_cut_submit); // (a release takes whole segments: the open one ends here)
    }
    if (open_query) {
        c_prerec_open_query_at_release.fetch_add(1, std::memory_order_relaxed); // (D4-10: the engine's query runs on past this release; its draws here are not in it)
    }
    (void)CloseSubmission();
    const u64 value = next_value.fetch_add(1, std::memory_order_relaxed) + 1;
    RaiseClosed(value); // (Drain waits until it is on the queue)
    if (st.query_seq) {
        Core::QueryTrace::NoteSegment(st.query_seq, value);
    }
    ticket_values[seg->id & 8191].store(value, std::memory_order_release);
    if (seg->gid != 0) {
        Core::Vkb::Coord::Graph::SetValue(seg->gid, value); // C5h
    }
    Core::Vkb::Coord::NoteBatchStep(seg->id, Core::Vkb::Coord::Step::Authorized);
    last_released_value = value;
    st.released = true;
    st.value = value;
    if (seg->all_declared && seg->jobs != 0 && Core::Vkb::Coord::Sched() != 0) { // C5a: its producers' footprint, known before its recording ends
        // C6d (D25): sealing and publishing it took 15 us a segment here (the release is on the serial path); the lane does it when it sees the release, before
        // the value can be submitted. Until then the scheduler sees the value as not authorized (it is held, as without a declaration).
        seg->declare_pending = true;
    }
    if (--st.left == 0) {
        seg_tokens.erase(ts.id); // (st is not used after this)
    }
    Lane& l = lanes[seg->lane];
    PrerecFlushLane(l); // (its items are all there before it can be submitted)
    seg->value.store(value, std::memory_order_release); // (from here on the lane may submit and delete it: seg is not touched after the notify below)
    Core::Vkb::CoordTrace::Ev(Core::Vkb::CoordTrace::Add, token->coord_id, value);
    c_prerec_released.fetch_add(1, std::memory_order_relaxed);
    bool wake = false;
    {
        std::scoped_lock lock{l.m};
        l.released.store(true, std::memory_order_release);
        wake = l.waiting;
    }
    if (wake) {
        l.cv.notify_one();
    }
}
std::atomic<u64> c_prerec_fix_us{0}, c_prerec_fix_regions{0}, c_prerec_collect_us{0};
/// (lane) what its jobs left to do with its value (WhenValue)
void PrerecSayValue(PrerecSegment* seg, u64 value) {
    for (const auto& then : std::exchange(seg->rec.at_value, {})) {
        then(value);
    }
}
/// (lane) the segment's staging regions registered so far carry its value now (found by their seq: the list is in seq order)
void PrerecFixTickets(PrerecSegment* seg, u64 value) {
    const u64 f0 = RecNs();
    {
        std::scoped_lock stage_lock{stage_mutex};
        c_prerec_fix_regions.fetch_add(seg->rec.ticket_regions.size(), std::memory_order_relaxed);
        const u64 ticket = TicketBase + seg->id;
        for (const u64 seq : seg->rec.ticket_regions) {
            const auto it = std::lower_bound(stage_in_flight.begin(), stage_in_flight.end(), seq, [](const StageRegion& r, u64 q) { return r.seq < q; });
            if (it != stage_in_flight.end() && it->seq == seq && it->value == ticket) {
                it->value = value;
            }
        }
        seg->rec.ticket_regions.clear();
    }
    c_prerec_fix_us.fetch_add((RecNs() - f0) / 1000, std::memory_order_relaxed);
}
/// C6d (D25, lane): a released segment's declaration, sealed and published by its lane (once; before any of it is submitted)
void PrerecDeclare(PrerecSegment* seg, u64 value) {
    if (!seg->declare_pending) {
        return;
    }
    seg->declare_pending = false;
    const u64 d0 = RecNs();
    seg->decl.Seal();
    Core::Vkb::Coord::Declare(value, std::move(seg->decl));
    c_declare_ns.fetch_add(RecNs() - d0, std::memory_order_relaxed), c_declare_n.fetch_add(1, std::memory_order_relaxed);
}
void PrerecSubmit(Lane& l, PrerecSegment* seg, u64 value) {
    PrerecDeclare(seg, value);
    PrerecFixTickets(seg, value);
    PrerecSayValue(seg, value);
    t_rec = &seg->rec;
    t_rec->value = value;
    const u64 w0 = RecNs();
    (void)SubmitLocked(); // in value order (its first barrier covers everything before it on the queue)
    c_prerec_submit_wait_us.fetch_add((RecNs() - w0) / 1000, std::memory_order_relaxed);
    Rec& home = seg->rec.pool_compute ? l.compute_home : l.home; // (C5b: a command buffer goes back to the pool it came from)
    for (auto& f : seg->rec.in_flight) {
        home.in_flight.push_back(std::move(f));
    }
    seg->rec.in_flight.clear();
    if (l.compute_home.pool && !l.compute_home.in_flight.empty()) {
        t_rec = &l.compute_home;
        Collect();
    }
    t_rec = &l.home;
    const u64 k0 = RecNs();
    Collect();
    c_prerec_collect_us.fetch_add((RecNs() - k0) / 1000, std::memory_order_relaxed);
}
/// COORD-1212-bazzite C4 (lane): a released segment still being recorded: what it has recorded so far goes to the owner as a part of its value now (no signal);
/// the lane records on into a new command buffer (it begins with the stream's full barrier, so the part's writes are seen by the rest). The owner sends the
/// parts in order and the value's signal only with the last one. Nothing of a part is recorded or sent twice: the part's command buffer is closed here.
void PrerecSubmitPart(Lane& l, PrerecSegment* seg, u64 value) {
    PrerecDeclare(seg, value);
    PrerecFixTickets(seg, value);
    PrerecSayValue(seg, value);
    t_rec = &seg->rec;
    t_rec->value = value; // (what it records from here on reads the real value)
    const u32 weight = t_rec->chunk_weight;
    (void)SubmitLocked(true);
    Core::Vkb::Coord::NoteChunk(value, t_rec->chunk_index, weight, false);
    t_rec->chunk_weight = 0;
    t_rec->chunk_held_noted = false;
    for (auto& f : seg->rec.in_flight) {
        l.home.in_flight.push_back(std::move(f));
    }
    seg->rec.in_flight.clear();
    t_rec = &l.home;
}
std::atomic<u64> c_lane_tasks{0}, c_lane_task_serves{0}, c_lane_task_serve_us{0}, c_lane_wakes_by_dispatch{0};
nlohmann::json UnifiedReport() { // D23
    return {{"on", Core::Vkb::Coord::UnifiedWorkers()}, {"active_lanes", ActiveLanes()}, {"stream_tasks_on_lanes", c_lane_tasks.load()},
            {"lane_served_inside_a_task", c_lane_task_serves.load()}, {"lane_served_inside_a_task_ms", c_lane_task_serve_us.load() / 1000.0},
            {"idle_workers_woken_by_dispatch", c_lane_wakes_by_dispatch.load()}};
}
nlohmann::json LaneBacklog() {
    nlohmann::json a = nlohmann::json::array();
    for (Lane& l : lanes) {
        std::scoped_lock lock{l.m};
        u64 unreleased = 0;
        for (PrerecSegment* sg : l.order) {
            unreleased += sg->value.load(std::memory_order_relaxed) == 0;
        }
        a.push_back({{"order", l.order.size()}, {"unreleased", unreleased}, {"items", l.items.size()}});
    }
    return a;
}
/// C5b (lane): the pool routed segments record from: the lane's own when the compute queue is of the graphics family, else one of the compute family
vk::CommandPool LaneComputePool(Lane& l) {
    if (route_same_family) {
        return l.home.pool;
    }
    if (!l.compute_home.pool) {
        l.compute_home.pool = instance->GetDevice().createCommandPool({.flags = vk::CommandPoolCreateFlagBits::eResetCommandBuffer, .queueFamilyIndex = route_family}).value;
    }
    return l.compute_home.pool;
}
/// (lane thread) its lane's state
struct LaneState {
    PrerecSegment* recording = nullptr;
    std::deque<PrerecItem> mine;
    bool scan = false;
    std::vector<PrerecSegment*> declare; ///< C6d (D25): released segments whose declarations this round publishes
};
/// (lane thread) nothing of its lane to do now
bool LaneQuiet(Lane& l, const LaneState& w) {
    return w.mine.empty() && !w.scan && !l.released.load(std::memory_order_acquire) && !l.has_items.load(std::memory_order_acquire);
}
/// (lane thread) one round of its lane's work, without waiting: released (and recorded) segments submitted, lowest value first; the posted items taken and
/// recorded until a release comes (submitting comes before recording ahead: the frame waits on the former)
void LaneServe(Lane& l, LaneState& w) {
    // The next segment to submit: the released one with the lowest value, once it is recorded. Segments of different game queues are released out of the order they
    // were opened in (a compute queue's work may wait for the graphics submit while another queue's goes at its own), and the submissions go to the queue in value
    // order: submitting a higher value first would wait for a lower one this lane has not recorded yet (the deadlock of 2026-12-12).
    const auto next_to_submit = [&]() -> PrerecSegment* {
        PrerecSegment* best = nullptr;
        u64 best_value = ~0ull;
        for (PrerecSegment* s : l.order) {
            const u64 v = s->value.load(std::memory_order_acquire);
            if (v != 0 && v < best_value) {
                best_value = v, best = s;
            }
        }
        return best != nullptr && best->closed ? best : nullptr;
    };
    {
        std::unique_lock lock{l.m};
        w.scan |= l.released.exchange(false, std::memory_order_acq_rel);
        while (w.scan) { // released (and recorded) segments go first, lowest value first
            PrerecSegment* seg = next_to_submit();
            if (seg == nullptr) {
                break;
            }
            std::erase(l.order, seg);
            lock.unlock();
            PrerecSubmit(l, seg, seg->value.load(std::memory_order_acquire));
            if (w.recording == seg) {
                w.recording = nullptr; // (a new segment can be allocated at this address: it must get its own pool, C5b: of its own family)
            }
            delete seg;
            lock.lock();
        }
        w.scan = false;
        for (PrerecSegment* s : l.order) { // C6d (D25): released segments still being recorded: their declarations, below (outside the lock)
            if (s->value.load(std::memory_order_acquire) != 0 && s->declare_pending) { // (the flag is read only after the release's value)
                w.declare.push_back(s);
            }
        }
        while (!l.items.empty()) {
            w.mine.push_back(std::move(l.items.front()));
            l.items.pop_front();
        }
        l.has_items.store(false, std::memory_order_release);
    }
    for (PrerecSegment* s : w.declare) { // (this thread deletes segments, so these are alive)
        PrerecDeclare(s, s->value.load(std::memory_order_acquire));
    }
    w.declare.clear();
    while (!w.mine.empty()) {
        if (l.released.load(std::memory_order_acquire)) [[unlikely]] {
            break; // a release: its segment may be ready to submit; submitting comes before recording ahead (the frame waits on the former)
        }
        PrerecItem item = std::move(w.mine.front());
        w.mine.pop_front();
        PrerecSegment* seg = item.seg;
        if (seg != w.recording || !seg->rec.pool) {
            if (seg->gid != 0 && seg->rec.ticket == 0) {
                Core::Vkb::Coord::Graph::NoteState(seg->gid, Core::Vkb::Coord::Graph::State::Recording); // C6b: its recording starts
            }
            w.recording = seg;
            seg->rec.pool = seg->rec.route ? LaneComputePool(l) : l.home.pool; // (this thread's pool; C5b: of the compute queue's family)
            seg->rec.pool_compute = seg->rec.route && !route_same_family;
            seg->rec.ticket = TicketBase + seg->id;
        }
        if (!item.job) {
            Core::Vkb::Coord::NoteBatchStep(seg->id, Core::Vkb::Coord::Step::Recorded);
            if (seg->gid != 0) {
                Core::Vkb::Coord::Graph::NoteState(seg->gid, Core::Vkb::Coord::Graph::State::Recorded); // C5h
            }
            std::scoped_lock lock{l.m};
            seg->closed = true;
            w.scan = true; // (a released segment may be complete now)
            break;         // (submit it before recording on)
        }
        t_rec = &seg->rec;
        const u64 r0 = RecNs();
        t_preparing = nullptr;
        const u32 weight = item.job->weight;
        RunJob(*item.job);
        const u64 rec_us = (RecNs() - r0) / 1000;
        c_prerec_rec_us.fetch_add(rec_us, std::memory_order_relaxed);
        if (Core::Vkb::Coord::UnifiedWorkers()) {
            Core::Vkb::Coord::Graph::NoteHeldRecord(rec_us);
        }
        item.job.reset();
        if (Core::Vkb::Coord::SplitSubmit() && !seg->rec.route) { // C4: a released segment the lane is still recording sends what it has (at least SplitMin draws) now
            Rec& r = seg->rec;
            r.chunk_weight += weight;
            const bool closing_next = !w.mine.empty() && w.mine.front().seg == seg && !w.mine.front().job; // (its end is next: it goes whole at once anyway)
            if (r.chunk_weight >= Core::Vkb::Coord::SplitMin() && !closing_next) {
                const u64 v = seg->value.load(std::memory_order_acquire);
                if (v == 0) {
                    if (!r.chunk_held_noted) {
                        r.chunk_held_noted = true;
                        Core::Vkb::Coord::NoteSplitHeld(Core::Vkb::Coord::HoldWhy::NotReleased);
                    }
                } else if (r.query_open) {
                    Core::Vkb::Coord::NoteSplitHeld(Core::Vkb::Coord::HoldWhy::QueryOpen);
                } else if (r.current_has_work) {
                    Core::Vkb::Coord::NoteSplitProposed();
                    PrerecSubmitPart(l, seg, v);
                }
            }
        }
        t_rec = &l.home;
    }
    t_rec = &l.home;
}
PoolTask* PoolTryTake(u32 index, bool& stole, u8& preferred);
void RunPoolTask(PoolTask* t, u32 index, bool stole, u8 preferred, Lane* l, LaneState* w);
void PrerecLaneThread(u32 index) {
    Common::SetCurrentThreadName(fmt::format("vkb:Lane{}", index + 1).c_str());
    on_recorder = true;
    Lane& l = lanes[index];
    t_rec = &l.home;
    MakePool();
    LaneState w;
    for (;;) {
        {
            std::unique_lock lock{l.m};
            const auto any = [&] {
                return !l.items.empty() || l.released.load(std::memory_order_acquire) ||
                       (Core::Vkb::Coord::UnifiedWorkers() && pool_ready_n.load(std::memory_order_acquire) != 0); // D23: a stream task to record
            };
            if (w.mine.empty() && !w.scan && !any()) {
                const u64 i0 = RecNs();
                while (!any()) {
                    l.waiting = l.idle = true;
                    l.cv.wait(lock);
                    l.waiting = l.idle = false;
                }
                if (Core::Vkb::Coord::UnifiedWorkers()) {
                    Core::Vkb::Coord::Graph::NotePoolWait((RecNs() - i0) / 1000); // D23: the worker had nothing (pool idle)
                }
            }
        }
        LaneServe(l, w);
        if (Core::Vkb::Coord::UnifiedWorkers() && LaneQuiet(l, w)) { // D23: its lane has nothing: a stream task of the graph
            bool stole = false;
            u8 preferred = 0xff;
            if (PoolTask* t = PoolTryTake(index, stole, preferred); t != nullptr) {
                RunPoolTask(t, index, stole, preferred, &l, &w);
                t_rec = &l.home;
            }
        }
    }
}

bool Holds(const Job& job) {
    if (job.producer_authorized && job.mark == 0 && Core::Vkb::Coord::ProducerAuthorizationOn()) [[unlikely]] {
        Core::Vkb::Coord::NoteProducerAuthorized(); // C5a: its producer authorized it before the game's submit: it goes at the next cut
        return false;
    }
    return ReleaseAtSubmitOn() && (job.locked || job.mark != 0) && job.queue <= 64;
}
void WarnEarly(const char* why) {
    static std::atomic<bool> warned{false};
    if (!warned.exchange(true)) {
        LOG_WARNING(Render_Vulkan, "vkb: held work of a game queue went to the GPU before that queue's submit ({}; counted: stream.release_at_submit.released_early)", why);
    }
}
void Forget(const Job& job) {
    --held_count[job.queue];
    if (job.mark == MarkSignal) {
        if (const auto it = held_signals.find(LabelOf(job)); it != held_signals.end() && --it->second == 0) {
            held_signals.erase(it);
        }
    }
}
/// The jobs to send now, in stream order: every submitted job whose queue is not stopped at a wait for a label with a held signal before it
std::vector<std::unique_ptr<Job>> Pump() {
    std::vector<std::unique_ptr<Job>> out;
    for (;;) {
        std::array<bool, 65> stopped{};
        std::unordered_map<u64, u32> signals_before; ///< held signals passed so far in this walk
        bool signal_went = false, wait_stopped = false;
        std::deque<Held> keep;
        for (Held& h : held) {
            const Job& j = *h.job;
            const u8 q = j.queue;
            if (!stopped[q] && h.Ready()) {
                if (j.mark == MarkWait) {
                    if (!signals_before.contains(LabelOf(j))) {
                        if (held_signals.contains(LabelOf(j))) {
                            c_wait_before_signal.fetch_add(1, std::memory_order_relaxed); // the label's held signal was made after the wait (not modelled: counted)
                        }
                        Forget(j); // its signal has gone: the wait is met
                        continue;
                    }
                    stopped[q] = true;
                    wait_stopped = true;
                    c_wait_blocks.fetch_add(1, std::memory_order_relaxed);
                } else {
                    Forget(j);
                    if (j.mark == MarkSignal) {
                        signal_went = true;
                    } else {
                        Core::Vkb::CoordTrace::Ev(Core::Vkb::CoordTrace::Release, h.job->coord_id);
                        out.push_back(std::move(h.job));
                        c_released.fetch_add(1, std::memory_order_relaxed);
                    }
                    continue;
                }
            }
            stopped[q] = true; // the queue's later work keeps its place behind this
            if (h.job->mark == MarkSignal) {
                ++signals_before[LabelOf(*h.job)];
            }
            keep.push_back(std::move(h));
        }
        held.swap(keep);
        if (!signal_went || !wait_stopped) {
            return out;
        }
    }
}
/// At the game's submit of `queue`: its held work (and a compute queue's work held over a graphics submit, at the next one) is submitted; what can go, in order
// TLG_M5_SCHEDULE=check compares against Pump without changing a release.
// =1 chooses the ready set and owns physical packet boundaries. Imported
// mutable inputs still require publication at their existing queue submit.
enum class Scheduling : u8 { Legacy, Check, Native };
Scheduling ScheduleMode() {
    static const auto mode=[] {
        const auto* v=std::getenv("TLG_M5_SCHEDULE");
        if (v && std::string_view(v)=="check") return Scheduling::Check;
        if (v && std::string_view(v)=="1") return Scheduling::Native;
        return Scheduling::Legacy;
    }();
    return mode;
}
std::atomic<u64> plans{}, selected{}, compared{}, differences{}, fallback{}, fallback_cuts{}, packets{};
// Only the resolver writes this state. Physical timeline values strictly
// increase, including after an empty cut or a fallback to the normal path.
render::publication::UploadPacket upload_packet;
std::atomic<u64> upload_seen{},upload_ready{},upload_sent{},upload_bytes{},upload_refused{};
std::vector<std::unique_ptr<Job>> Scheduled(bool emergency) {
    using Plan=render::SubmissionPlan;
    using R=Plan::Result;
    const auto mode=ScheduleMode();
    if (mode==Scheduling::Legacy || held.empty()) return Pump();
    // A native scheduler failure latches the ordinary pump for this process.
    // Count entry separately from the number of cuts served in fallback.
    const auto legacy_cut=[] {
        fallback.store(1);
        ++fallback_cuts;
        return Pump();
    };
    if (emergency || c_released_early.load() || differences.load() || fallback.load())
        return legacy_cut();
    Plan plan;
    std::vector<R> actions;
    actions.reserve(held.size());
    for (const Held& h : held) {
        const Job& j=*h.job;
        const auto r=plan.Add(j.queue,Plan::Kind(j.mark),j.mark ? LabelOf(j) : 0,h.Ready());
        if (r==R::Invalid) return legacy_cut();
        actions.push_back(r);
    }
    ++plans;
    if (mode==Scheduling::Check) {
        std::vector<Job*> send, keep;
        for (size_t i=0;i<actions.size();++i) {
            if (actions[i]==R::Send) send.push_back(held[i].job.get());
            else if (actions[i]!=R::Consume) keep.push_back(held[i].job.get());
        }
        auto legacy=Pump();
        ++compared;
        if (!std::equal(send.begin(),send.end(),legacy.begin(),legacy.end(),
                       [](Job* a,const auto& b){return a==b.get();}) ||
            !std::equal(keep.begin(),keep.end(),held.begin(),held.end(),
                       [](Job* a,const Held& b){return a==b.job.get();})) ++differences;
        return legacy;
    }
    std::deque<Held> keep;
    std::vector<std::unique_ptr<Job>> out;
    for (size_t i=0;i<actions.size();++i) {
        auto& h=held[i];
        auto& j=*h.job;
        const auto r=actions[i];
        if (r==R::Blocked) ++c_wait_blocks;
        if (r==R::Blocked || r==R::Defer) {
            keep.push_back(std::move(h));
            continue;
        }
        Forget(j);
        if (r==R::Send) {
            CoordTrace::Ev(CoordTrace::Release,j.coord_id);
            out.push_back(std::move(h.job));
        } else if (j.mark==MarkWait && held_signals.contains(LabelOf(j))) {
            ++c_wait_before_signal;
        }
    }
    selected.fetch_add(out.size(),std::memory_order_relaxed);
    c_released.fetch_add(out.size(),std::memory_order_relaxed);
    held.swap(keep);
    return out;
}
// One registry transaction for this graphics publication. Carry the
// resulting ticket through every command that uses any matching object.
// Only the resolver inspects the held list, before release. Prerecorded
// tokens are ineligible. A miss does not relax the normal release rules.
void RetainProducerGroup(u64 seq) {
    std::vector<CoordTrace::Producer*> jobs;
    std::vector<CutRead> batch;
    for (auto& h:held) {
        auto& j=*h.job;
        if (h.Ready() || j.queue!=GraphicsQueue || !j.coord_id || j.token ||
            j.work!=Work::Dispatch || !j.copies_first.empty()) continue;
        if (auto* p=dynamic_cast<CoordTrace::Producer*>(&j)) {
            jobs.push_back(p);
            for (const auto& r:p->reads) batch.push_back({r.binding});
        }
    }
    const auto label=ContentLabel();
    const auto ticket=TryPinCut(batch);
    size_t i=0;
    for (auto* p:jobs) {
        p->cut=seq;
        if (p->snapshots) p->snapshots->Compare(p->coord_id,
            ScheduleMode()==Scheduling::Native && !fallback.load() && !differences.load() &&
            !c_released_early.load() && !open_query && !resume_query && !open_lane);
        for (const auto& r:p->reads) {
            const auto& b=batch[i++];
            const auto& a=b.binding.ask;
            CoordTrace::Ev(CoordTrace::ProducerRead,p->coord_id,r.index,
                           a.view ? a.view : a.address,b.binding.expected.id);
            CoordTrace::Ev(CoordTrace::ProducerVersion,p->coord_id,r.index|(u64{b.flags}<<32),
                           b.binding.expected.stamp,b.at_cut);
            if (b.flags & CutRead::Matched) ++p->kept;
        }
        if (p->kept) p->ticket=ticket;
        CoordTrace::Ev(CoordTrace::ProducerCut,p->coord_id,seq,p->label,label);
    }
}
std::vector<std::unique_ptr<Job>> TakeReleased(u32 queue) {
    if (queue > 64) {
        c_submit_no_queue.fetch_add(1, std::memory_order_relaxed); // a cut that is no game submit releases nothing
        return {};
    }
    const bool graphics = queue == Core::Vkb::GraphicsQueue;
    if (graphics) {
        ++graphics_cuts;
    }
    snapshot.seq = ++submit_seq[queue];
    CoordTrace::Ev(CoordTrace::Decision,0,queue,snapshot.seq,static_cast<u8>(ScheduleMode()));
    snapshot.oldest_waiting.fill(~0ull);
    if (held.empty()) {
        graphics_waiting.store(false, std::memory_order_release);
        return {};
    }
    if (graphics && CoordTrace::WatchProducers() && Recorders()>1 && on_recorder && t_rec==&shared_rec)
        RetainProducerGroup(snapshot.seq);
    bool emergency=false;
    u64 left = 0;
    for (Held& h : held) {
        // An admitted consumer never takes a grant, even if a different
        // queue pumps the stream first. Any unresolved wait ahead of it
        // retains the publication sequence that protects the callback.
        if (h.Ready()) {
            continue;
        }
        if (h.job->queue == queue) {
            h.seq = snapshot.seq;
            CoordTrace::Ev(CoordTrace::Grant,h.job->coord_id,queue,h.seq);
            // Pump may also release older jobs from other queues. Carry the
            // authorizing unit on the token, independent of the eventual pump.
            if (h.job->token && Core::QueryTrace::CurrentSubmit()) {
                const auto token = token_segment.find(h.job.get());
                if (token != token_segment.end()) {
                    if (const auto st = seg_tokens.find(token->second.id); st != seg_tokens.end()) { // (trace only: never throw on a missing token)
                        st->second.query_seq = Core::QueryTrace::CurrentSubmit();
                    }
                }
            }
        } else if (graphics && graphics_cuts - h.graphics_cut >= 2) {
            h.seq = ++submit_seq[h.job->queue]; // as if its queue had submitted
            c_released_early.fetch_add(1, std::memory_order_relaxed);
            emergency=true;
            CoordTrace::Ev(CoordTrace::Grant,h.job->coord_id,h.job->queue,h.seq,1);
            WarnEarly("a compute queue's work held over a graphics submit");
        } else {
            ++left;
        }
    }
    (graphics ? c_held_at_graphics_cut : c_held_at_compute_cut).fetch_add(left, std::memory_order_relaxed);
    std::vector<std::unique_ptr<Job>> out = Scheduled(emergency);
    for (const Held& h : held) {
        if (h.seq != 0) {
            snapshot.oldest_waiting[h.job->queue] = std::min(snapshot.oldest_waiting[h.job->queue], h.seq);
        }
    }
    graphics_waiting.store(snapshot.oldest_waiting[Core::Vkb::GraphicsQueue] != ~0ull, std::memory_order_release);
    return out;
}
using SealStop=render::FrameSeal::Stop;
std::array<std::atomic<u64>,static_cast<size_t>(SealStop::Count)> seal_stops{};
std::atomic<u64> seal_offers{},seal_released{},seal_matched{},seal_after{},seal_failed{};
u64 seal_frame{},seal_value{},seal_seq{}; // shared recorder only
// TLG_M5_RECORD_AHEAD=1 (off): the seal accepts graphics work that TLG_RECORD_AHEAD
// recorded while it was held. Only the recording moved: the permission, the place
// in the list and the timeline order stay those of the ordinary grant.
bool SealAhead() {
    static const bool on=[] { const char* e=std::getenv("TLG_M5_RECORD_AHEAD"); return e && e[0]=='1'; }();
    return on;
}
std::atomic<u64> seal_ahead_jobs{},seal_ahead_frames{};
struct SealSample {
    u64 address;
    std::vector<unsigned char> bytes;
};
std::vector<SealSample> seal_samples;
std::atomic<u64> sample_same{},sample_changed{};
std::atomic<u64> draw_admitted{}, draw_external{};
// Only look at earlier unresolved jobs on this ordered queue. This is
// a witness for an obligatory edge, not a replacement for other edges.
// The entire prefix (including unknown writers and signal waits) stays
// ordered. Thus a draw cannot escape before the external data handoff,
// even when a different queue wakes the resolver or Pump takes over.
bool AdmitDraw(const Job& job) {
    if (!job.native || !CoordTrace::DrawGraph() || ScheduleMode()!=Scheduling::Native) return false;
    const auto* draw=dynamic_cast<const CoordTrace::DrawConsumer*>(&job);
    if (draw && draw->resolved && job.queue==GraphicsQueue && job.work==Work::Draw &&
        !job.mark && !job.token && !job.query && !job.splice && job.copies_first.empty() &&
        !open_query && !resume_query && !open_lane && !route_active.load() && !route_ready &&
        !c_released_early.load() && !differences.load() && !fallback.load()) {
        struct Buffers final : UseSink {
            std::unordered_map<u64,std::vector<std::pair<u64,u64>>> reads;
            u64 match{};
            void Add(const Use& u) override {
                if (u.image || !u.handle || u.begin>=u.end) return;
                if (!u.write) { reads[u.handle].emplace_back(u.begin,u.end); return; }
                if (const auto it=reads.find(u.handle); it!=reads.end())
                    for (auto [lo,hi]:it->second)
                        if (lo<u.end && u.begin<hi) { match=u.handle; return; }
            }
        } sink;
        draw->ReadBuffers(sink);
        struct Writer final : UseSink {
            Buffers& into;
            explicit Writer(Buffers& b):into(b) {}
            void Add(const Use& u) override { if (u.write) into.Add(u); }
        } writer{sink};
        for (auto it=held.rbegin();it!=held.rend();++it) {
            const Job& j=*it->job;
            if (j.queue!=GraphicsQueue) continue;
            if (it->graphics_cut!=graphics_cuts || it->seq) break;
            if (j.mark || j.token || j.work!=Work::Dispatch || !j.copies_first.empty()) continue;
            sink.match=0;
            if (j.Publish(writer) && sink.match) {
                CoordTrace::Ev(CoordTrace::DrawAdmitted,job.coord_id,j.coord_id,job.native,sink.match);
                ++draw_admitted;
                return true;
            }
        }
    }
    ++draw_external;
    return false;
}
/// Holds `job` (work or a mark); true: taken. `emit` sends a job now (the layout changes of a held job, and everything when too much is held).
template <class Emit>
bool Hold(std::unique_ptr<Job>& job, Emit&& emit) {
    if (!Holds(*job)) {
        return false;
    }
    if (job->work == Work::Dispatch && CoordTrace::Inputs::Watching(job->coord_id)) {
        CoordTrace::Inputs inputs{job->coord_id};
        const bool known = job->Publish(inputs);
        inputs.Finish(0, known && job->copies_first.empty());
    }
    if (!job->transitions.empty()) {
        auto t = std::make_unique<TransitionJob>();
        t->locked = false;
        t->transitions.swap(job->transitions);
        emit(std::move(t));
    }
    if (Recorders() > 1 && t_rec == &shared_rec) {
        if (PrerecordOn()) { // COORD-1212 C3: recorded ahead by a lane, a token held in its place
            (void)PrerecTake(job);
        } else if (const u32 level = Core::TestDelay::RecordAhead(); level != 0) {
            using Place = render::RecordAhead::Place;
            const auto native_tag = job->native;
            const bool native = native_tag != 0;
            if (job->mark != 0) { // (no work. A signal says that the work in front of it is done: later is right too. A wait of the graphics queue may stop its release there)
                if (job->mark == MarkWait && job->queue == Core::Vkb::GraphicsQueue) {
                    PrerecClose(c_prerec_cut_mark);
                }
            } else {
                const Place place = job->queue == Core::Vkb::GraphicsQueue ? record_ahead.Of(level, native) : Place::Later;
                if (place != Place::Head) {
                    PrerecClose(c_prerec_cut_old); // (a command buffer holds neighbours only: what it holds goes to the GPU at one place of the stream)
                }
                if (place == Place::Later || !PrerecTake(job, level, native)) {
                    c_ahead_later.fetch_add(1, std::memory_order_relaxed);
                } else if (native) {
                    if (SealAhead()) job->native=native_tag; // the token stands for that pass (its segment holds nothing else)
                    PrerecClose(c_prerec_cut_old);
                }
            }
        } else if (CoordTrace::CameraRecord() && ScheduleMode()==Scheduling::Native) {
            // Isolate only the prepared camera command buffer. The encoder
            // binds the resolved windows but never reads their GPU contents.
            // No implicit copies or callbacks move with it. Leave all queue
            // markers in place. The normal grant supplies the timeline value.
            if (open_seg) PrerecClose(c_prerec_cut_old);
            if (job->query) held_query_open[job->queue]=job->query>0;
            if (job->native==2 && job->work==Work::Draw && job->queue==GraphicsQueue &&
                !job->mark && !job->query && !job->no_prerecord && !job->splice && !job->token &&
                !held_query_open[job->queue] && !open_query && !resume_query && !open_lane &&
                job->copies_first.empty() && !route_active.load() && !route_ready &&
                !c_released_early.load() && !differences.load() && !fallback.load() &&
                PrerecTake(job,1,true)) {
                job->native=2; // only this single-job token, never a shared segment
                CoordTrace::Ev(CoordTrace::CameraLane,job->coord_id);
                PrerecClose(c_prerec_cut_old);
            }
        } else if (open_seg != nullptr) {
            PrerecClose(c_prerec_cut_old); // (switched off live: the open segment ends before this job)
        }
    }
    const u8 q = job->queue;
    if (job->mark == MarkSignal) {
        if (held_count[q] == 0) {
            job.reset(); // the queue's work before it has gone: the signal has too
            return true;
        }
        ++held_signals[LabelOf(*job)];
        c_signals_held.fetch_add(1, std::memory_order_relaxed);
    } else if (job->mark == MarkWait) {
        if (!held_signals.contains(LabelOf(*job))) {
            job.reset(); // no signal of the label is held: met at once
            return true;
        }
        if (CoordTrace::Armed()) {
            for (const auto& earlier : held) {
                if (earlier.job->mark==MarkSignal && LabelOf(*earlier.job)==LabelOf(*job))
                    CoordTrace::Ev(CoordTrace::Needs,job->coord_id,earlier.job->coord_id);
            }
        }
        c_waits_held.fetch_add(1, std::memory_order_relaxed);
    } else {
        c_held_by_queue[q].fetch_add(1, std::memory_order_relaxed);
        c_held.fetch_add(1, std::memory_order_relaxed);
    }
    ++held_count[q];
    Core::Vkb::CoordTrace::Ev(Core::Vkb::CoordTrace::Hold, job->coord_id);
    const bool consumer=Seal::Setting()==Seal::Mode::Off && AdmitDraw(*job);
    held.push_back({std::move(job), graphics_cuts, 0, consumer});
    if (held.size() > c_held_most.load(std::memory_order_relaxed)) {
        c_held_most.store(held.size(), std::memory_order_relaxed);
    }
    if (held.size() >= MaxHeld) {
        PrerecClose(c_prerec_cut_submit); // (C3: everything goes now: the open segment ends)
        WarnEarly("too much held work");
        std::deque<Held> all;
        all.swap(held);
        held_count.fill(0);
        held_signals.clear();
        for (Held& h : all) {
            c_released_early.fetch_add(1, std::memory_order_relaxed); // a job sent, or a signal / wait mark given up
            if (h.job->mark == 0) {
                emit(std::move(h.job));
            }
        }
    }
    return true;
}
void FillSnapshot(Snapshot* out) {
    *out = snapshot;
}
/// The single recorder and the direct path
bool HoldDirect(std::unique_ptr<Job>& job) {
    if (!Holds(*job)) {
        if (job->mark != 0) {
            job.reset(); // a mark with the switch off: nothing (its layout changes: none, marks are made outside the engine's calls that set them)
            return true;
        }
        return false;
    }
    std::scoped_lock lock{mutex};
    return Hold(job, [](std::unique_ptr<Job> j) { RunJob(*j, true); });
}
void FlushBatch() {
    if (batch.empty() || open_worker == nullptr) {
        return;
    }
    if (open_task != nullptr) { // C5f: to the graph task (its recording thread may already be on it)
        Lane* lane = nullptr;
        {
            std::scoped_lock lock{open_task->m};
            open_task->items.insert(open_task->items.end(), batch.begin(), batch.end());
            open_task->has_items.store(true, std::memory_order_release);
            lane = open_task->lane;
        }
        open_task->cv.notify_one();
        if (lane != nullptr) { // D23: its worker sleeps on its lane
            bool wake = false;
            {
                std::scoped_lock lock{lane->m};
                wake = lane->waiting;
            }
            if (wake) {
                lane->cv.notify_one();
            }
        }
        batch.clear();
        c_r4a_batches.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    Worker& w = *open_worker;
    bool wake = false;
    {
        std::scoped_lock lock{w.m};
        w.items.insert(w.items.end(), batch.begin(), batch.end());
        wake = w.waiting;
    }
    batch.clear();
    if (wake) {
        w.cv.notify_one();
    }
    c_r4a_batches.fetch_add(1, std::memory_order_relaxed);
}
void RaiseClosed(u64 value) {
    for (u64 c = closed_value.load(std::memory_order_acquire); c < value && !closed_value.compare_exchange_weak(c, value, std::memory_order_acq_rel);) {
    }
}
/// The resolver, before a job that must stay in stream order with every Prepare (unlocked jobs: deletes, the objects tick, the engine's submits; layout changes):
/// what runners still prepare goes first
void HoldForRunners() {
    if (g_ahead_open.load(std::memory_order_acquire) == 0) {
        return;
    }
    FlushBatch();
    const u64 t0 = RecNs();
    for (u32 n = g_ahead_open.load(std::memory_order_acquire); n != 0; n = g_ahead_open.load(std::memory_order_acquire)) {
        g_ahead_open.wait(n, std::memory_order_acquire);
    }
    c_ahead_held_jobs.fetch_add(1, std::memory_order_relaxed);
    c_ahead_held_us.fetch_add((RecNs() - t0) / 1000, std::memory_order_relaxed);
}
u64 CloseSubmission() {
    if (open_worker == nullptr) {
        c_empty_submits.fetch_add(1, std::memory_order_relaxed);
        return std::max(closed_value.load(std::memory_order_relaxed), last_value.load(std::memory_order_relaxed));
    }
    const u64 value = open_value;
    if (open_query && QueryCarryOn()) {
        // D4-10: the engine submits inside an occlusion query: this submission's part of it ends here, the next submission carries it on
        struct CutQuery {
            void operator()(vk::CommandBuffer cmd) const {
                QueryCut(cmd);
            }
        };
        auto cut = std::make_unique<FnJob<CutQuery>>(CutQuery{});
        cut->work = Work::Other;
        batch.push_back({cut.release(), value});
        resume_query = true;
        const u32 source = std::min<u32>(t_submit_source, 2);
        if (c_q_carried_by[source].fetch_add(1, std::memory_order_relaxed) < 5) {
            static constexpr const char* names[] = {"other", "the engine's graphics submit", "the engine's async compute submit"};
            LOG_WARNING(Render_Vulkan, "D4-10: {} closed a submission inside the occlusion query of block {:#x}; the next submission carries it on", names[source],
                    open_query_address);
        }
    }
    PoolTask* closing = open_task;
    if (open_task != nullptr) { // C5e: the task's edges; its declared footprint for the submission scheduler (before its end goes out: declared before audited)
        const u64 gid = open_task->gid;
        // (the builder thread seals it and declares it for the submission scheduler: off the resolver; a later declaration only means fewer chances
        // to issue ahead, never a wrong one)
        (void)Core::Vkb::Coord::Graph::Close(gid, Core::Vkb::Coord::Sched() != 0 ? value : 0);
    }
    const bool undispatched = closing != nullptr && !closing->dispatched; // (read before its end goes out: a dispatched task may be finished and deleted after)
    batch.push_back({nullptr, value});
    FlushBatch();
    if (closing != nullptr) {
        if (undispatched) {
            closing->dispatched = true;
            PoolDispatch(closing); // (from here on the pool may finish and delete it)
        }
        open_task = nullptr;
        open_task_kind_jobs = 0;
    }
    closed_value.store(value, std::memory_order_release);
    open_worker = nullptr;
    open_jobs = 0;
    c_r4a_submissions.fetch_add(1, std::memory_order_relaxed);
    return value;
}
std::atomic<u64> c_graph_pass_cuts{0};
void PoolThread(u32 index);
/// C5f: the graph hands a recordable task to the pool (the ready queue of its pass kind). D23 (unified workers): the lanes' threads take it; an idle one is
/// woken, its preferred kind's first.
void PoolDispatch(PoolTask* t) {
    const bool unified = Core::Vkb::Coord::UnifiedWorkers();
    const u32 n = std::min(Core::Vkb::Coord::Graph::PoolSize(), MaxLanes);
    if (unified) {
        for (u32 i = 0; i < n; ++i) { // (resolver: lane threads start on the resolver)
            if (!lanes[i].started) {
                lanes[i].started = true;
                std::thread{PrerecLaneThread, i}.detach();
            }
        }
    }
    {
        std::scoped_lock lock{pool_m};
        // (separate pool threads take tasks only while unified is off; lanes' threads only while it is on: a live switch moves the work, never both)
        if (!pool_started && !unified) {
            pool_started = true;
            for (u32 i = 0; i < Core::Vkb::Coord::Graph::PoolSize(); ++i) {
                std::thread{PoolThread, i}.detach();
            }
        }
        Core::Vkb::Coord::Graph::NoteDispatched(t->gid); // C6b (before a pool thread can take it)
        pool_ready[t->kind % 4].push_back(t);
        pool_ready_n.fetch_add(1, std::memory_order_release);
    }
    pool_cv.notify_all();
    if (unified) {
        const u32 kind = t->kind % 4;
        for (u32 pass = 0; pass < 2; ++pass) { // its kind's workers first (with four or more), then any
            for (u32 i = 0; i < n; ++i) {
                if (pass == 0 && (n < 4 || i % 4 != kind)) {
                    continue;
                }
                Lane& l = lanes[i];
                bool wake = false;
                {
                    std::scoped_lock lock{l.m};
                    if (l.idle) {
                        l.idle = false; // (claimed: the next task wakes another)
                        wake = true;
                    }
                }
                if (wake) {
                    c_lane_wakes_by_dispatch.fetch_add(1, std::memory_order_relaxed);
                    l.cv.notify_one();
                    return;
                }
            }
        }
    }
}
/// C5g: the next task for worker `index` (null: none): its preferred kind's oldest, unless another kind's oldest is older by more than the pool's size (stolen)
PoolTask* PoolTryTakeLocked(u32 index, bool& stole, u8& preferred) {
    const u32 n = Core::Vkb::Coord::Graph::PoolSize();
    preferred = n >= 4 ? static_cast<u8>(index % 4) : 0xff;
    size_t oldest = pool_ready.size();
    u64 oldest_value = ~0ull;
    for (size_t k = 0; k < pool_ready.size(); ++k) {
        if (!pool_ready[k].empty() && pool_ready[k].front()->value < oldest_value) {
            oldest = k, oldest_value = pool_ready[k].front()->value;
        }
    }
    if (oldest == pool_ready.size()) {
        return nullptr;
    }
    size_t pick = oldest;
    if (preferred != 0xff && !pool_ready[preferred].empty() && pool_ready[preferred].front()->value <= oldest_value + n) {
        pick = preferred;
    }
    stole = preferred != 0xff && pick != preferred;
    u32 depth = 0;
    for (const auto& q : pool_ready) {
        depth += static_cast<u32>(q.size());
    }
    Core::Vkb::Coord::Graph::NoteReadyDepth(depth); // C6b
    PoolTask* t = pool_ready[pick].front();
    pool_ready[pick].pop_front();
    pool_ready_n.fetch_sub(1, std::memory_order_release);
    return t;
}
PoolTask* PoolTryTake(u32 index, bool& stole, u8& preferred) {
    if (pool_ready_n.load(std::memory_order_acquire) == 0) {
        return nullptr;
    }
    std::scoped_lock lock{pool_m};
    return PoolTryTakeLocked(index, stole, preferred);
}
PoolTask* PoolTake(u32 index, bool& stole, u8& preferred) {
    std::unique_lock lock{pool_m};
    // (D23: under unified workers the lanes' threads take the tasks: a separate pool thread started earlier waits; every dispatch wakes it to look again)
    const auto any = [] { return pool_ready_n.load(std::memory_order_relaxed) != 0 && !Core::Vkb::Coord::UnifiedWorkers(); };
    if (!any()) {
        const u64 t0 = RecNs();
        pool_cv.wait(lock, any);
        Core::Vkb::Coord::Graph::NotePoolWait((RecNs() - t0) / 1000);
    }
    return PoolTryTakeLocked(index, stole, preferred);
}
/// (a pool thread, or D23 a lane's thread with its lane `l`) records the stream task and hands it to the owner. A lane's work comes first: between the task's
/// jobs and while the task waits on its producer, the lane is served (its submissions go through the owner, which never waits for value order: the task's
/// own value cannot block them).
void RunPoolTask(PoolTask* t, u32 index, bool stole, u8 preferred, Lane* l, LaneState* w) {
    Rec* own = l != nullptr ? &l->task_rec : &pool_recs[index % pool_recs.size()];
    t_rec = own;
    t_on_pool = true;
    if (l != nullptr) {
        l->in_task.store(true, std::memory_order_relaxed);
        c_lane_tasks.fetch_add(1, std::memory_order_relaxed);
    }
    const u32 now = pool_recording.fetch_add(1, std::memory_order_relaxed) + 1;
    Core::Vkb::Coord::Graph::NotePoolTake(static_cast<Core::Vkb::Coord::Graph::Pass>(preferred == 0xff ? 3 : preferred),
                                          static_cast<Core::Vkb::Coord::Graph::Pass>(t->kind % 4), stole, now);
    Core::Vkb::Coord::Graph::NoteState(t->gid, Core::Vkb::Coord::Graph::State::Recording);
    u64 stall_ns = 0, lane_ns = 0;
    const u64 task_t0 = RecNs();
    // (the lane is served only while submissions go through the owner: a direct submission waits for value order, and this task's value comes first)
    const auto serve = [&] {
        if (l == nullptr || !Core::Vkb::Coord::NeedsOwner() || LaneQuiet(*l, *w)) {
            return;
        }
        const u64 s0 = RecNs();
        t_on_pool = false;
        while (!LaneQuiet(*l, *w)) {
            LaneServe(*l, *w);
        }
        t_on_pool = true;
        t_rec = own;
        lane_ns += RecNs() - s0;
        c_lane_task_serves.fetch_add(1, std::memory_order_relaxed);
    };
    std::vector<Item> mine;
    for (bool done = false; !done;) {
        {
            std::unique_lock lock{t->m};
            if (t->items.empty()) { // C6b (D20): stalled on the producer (the task is open, its next items not made yet)
                const u64 w0 = RecNs();
                if (l == nullptr || !Core::Vkb::Coord::NeedsOwner()) {
                    t->cv.wait(lock, [&] { return !t->items.empty(); });
                    stall_ns += RecNs() - w0;
                } else { // D23: asleep on its lane, woken by the task's items or the lane's
                    t->lane = l;
                    lock.unlock();
                    {
                        std::unique_lock lane_lock{l->m};
                        while (!t->has_items.load(std::memory_order_acquire) && l->items.empty() && !l->released.load(std::memory_order_acquire)) {
                            l->waiting = true;
                            l->cv.wait(lane_lock);
                            l->waiting = false;
                        }
                    }
                    stall_ns += RecNs() - w0;
                    serve();
                    continue;
                }
            }
            mine.swap(t->items);
            t->has_items.store(false, std::memory_order_relaxed);
        }
        for (const Item& item : mine) {
            if (l != nullptr && (l->released.load(std::memory_order_relaxed) || l->has_items.load(std::memory_order_relaxed))) [[unlikely]] {
                serve();
            }
            t_rec->value = item.value;
            if (item.job != nullptr) {
                RunJob(*item.job);
                delete item.job;
            } else {
                (void)SubmitLocked(); // (to the owner: in value order whatever the recording order)
                done = true;
            }
        }
        mine.clear();
    }
    Core::Vkb::Coord::Graph::NoteState(t->gid, Core::Vkb::Coord::Graph::State::Recorded);
    Core::Vkb::Coord::Graph::NotePoolRecord((RecNs() - task_t0 - stall_ns - lane_ns) / 1000, stall_ns / 1000);
    if (lane_ns != 0) {
        c_lane_task_serve_us.fetch_add(lane_ns / 1000, std::memory_order_relaxed);
    }
    pool_recording.fetch_sub(1, std::memory_order_relaxed);
    t_on_pool = false;
    if (l != nullptr) {
        l->in_task.store(false, std::memory_order_relaxed);
    }
    delete t;
}
void PoolThread(u32 index) {
    Common::SetCurrentThreadName(fmt::format("vkb:Pool{}", index + 1).c_str());
    on_recorder = true;
    for (;;) {
        bool stole = false;
        u8 preferred = 0xff;
        PoolTask* t = PoolTake(index, stole, preferred);
        RunPoolTask(t, index, stole, preferred, nullptr, nullptr);
    }
}
/// exp-shadow-scene (resolver): a submit of the game goes to the query lane: all of it, and only it. False: it cannot
bool LaneOpen(const std::vector<std::unique_ptr<Job>>& released, u8 queue) {
    const auto no = [](u32 why) {
        c_lane_refused[why].fetch_add(1, std::memory_order_relaxed);
        return false;
    };
    if (route_failed.load(std::memory_order_relaxed) || Core::Vkb::Coord::ComputeRoute()) {
        return no(0);
    }
    if (released.empty()) {
        return no(1);
    }
    if (open_query || resume_query) {
        return no(2); // (an occlusion query of the frame is open across this submit)
    }
    if (snapshot.oldest_waiting[queue] != ~0ull) {
        return no(3); // (part of it waits for a label of another queue)
    }
    for (const std::unique_ptr<Job>& job : released) {
        const bool kind = job->work == Work::Dispatch || job->work == Work::CopyBuffer || job->work == Work::Fill || job->work == Work::CopyGds;
        if (job->queue != queue) {
            return no(4);
        }
        if (job->token || job->splice) {
            return no(6);
        }
        if (job->no_prerecord && !job->order_only) {
            return no(7); // (somebody may wait for the submission by its number alone)
        }
        if (job->query != 0) {
            return no(8);
        }
        if (!job->transitions.empty()) {
            return no(9);
        }
        if (!kind) {
            return no(5);
        }
    }
    static std::once_flag started;
    std::call_once(started, [] {
        lane_worker.rec.lane = lane_worker.rec.route = true;
        lane_worker.rec.game_queue = LaneQueue;
        lane_worker.rec.pool_compute = !route_same_family;
        lane_worker.rec.pool = instance->GetDevice().createCommandPool({.flags = vk::CommandPoolCreateFlagBits::eResetCommandBuffer, .queueFamilyIndex = route_family}).value;
        std::thread{WorkerThread, MaxWorkers}.detach();
    });
    (void)CloseSubmission(); // (what is in front of it ends here)
    lane_unsent.fetch_add(1, std::memory_order_acq_rel); // (before anything behind it can be recorded)
    open_lane = true;
    return true;
}
void LaneClose() {
    open_lane = false;
    std::scoped_lock lock{route_mutex}; // (before its end goes out: the owner looks for it)
    lane_values[lane_values_next++ % lane_values.size()] = {open_value, 0};
    c_lane_units.fetch_add(1, std::memory_order_relaxed);
    c_lane_game_units.fetch_add(!lane_gate.Takes(true, false), std::memory_order_relaxed);
}
void AddToSubmission(std::unique_ptr<Job> job) {
    if (job->token) [[unlikely]] { // COORD-1212 C3: a released token: its segment (recorded ahead) gets its place and value here
        PrerecRelease(job.get());
        if (job->native==2) {
            CoordTrace::Ev(CoordTrace::Packet,job->coord_id,last_released_value,2);
            ++packets;
        }
        return;
    }
    const bool aside = async_started && GoesAside(*job);
    if (open_worker != nullptr && aside != open_aside) {
        (void)CloseSubmission(); // (a submission is for one queue)
    }
    if (open_task != nullptr && job->locked && !open_query && Core::Vkb::Coord::Graph::PassCut() != 0 && open_task_kind_jobs >= Core::Vkb::Coord::Graph::PassCut() &&
        job->PassKind() != open_task->kind) {
        (void)CloseSubmission(); // C5g: a stream task ends where the pass kind changes (a new task for the new kind)
        c_graph_pass_cuts.fetch_add(1, std::memory_order_relaxed);
    }
    if (open_worker == nullptr) {
        open_value = next_value.fetch_add(1, std::memory_order_relaxed) + 1;
        open_aside = aside;
        if (aside) {
            static std::once_flag started;
            std::call_once(started, [] {
                async_worker.rec.aside = async_worker.rec.route = true;
                async_worker.rec.pool_compute = true;
                async_worker.rec.pool = instance->GetDevice().createCommandPool({.flags = vk::CommandPoolCreateFlagBits::eResetCommandBuffer, .queueFamilyIndex = route_family}).value;
                async_used.store(true, std::memory_order_release);
                std::thread{WorkerThread, MaxWorkers + 1}.detach();
            });
        }
        c_async_jobs.fetch_add(aside, std::memory_order_relaxed);
        open_worker = aside ? &async_worker : open_lane ? &lane_worker : &workers[open_value % Recorders()];
        if (!open_lane && Core::Vkb::Coord::Graph::On() && Recorders() > 1) { // C5f: a task of the frame graph, recorded by the pool
            open_worker = &graph_sentinel;
            open_task = new PoolTask;
            open_task->value = open_value;
            open_task->kind = job->PassKind();
            open_task->gid = Core::Vkb::Coord::Graph::Open(open_value, job->queue, false);
            open_task_kind_jobs = 0;
            open_task_kinds = {};
        }
        if (resume_query) { // D4-10: the query cut at the last submission goes on first thing in this one
            resume_query = false;
            if (open_query) {
                struct ResumeQuery {
                    u64 address;
                    void operator()(vk::CommandBuffer cmd) const {
                        QueryBegin(cmd, address, true);
                    }
                };
                auto resume = std::make_unique<FnJob<ResumeQuery>>(ResumeQuery{open_query_address});
                resume->work = Work::Other;
                batch.push_back({resume.release(), open_value});
            }
        }
    }
    if (job->query != 0) {
        open_query = job->query > 0;
        if (open_query) {
            open_query_address = job->query_address;
        }
    }
    const bool counts = job->locked;
    const u32 weight = job->weight;
    if (open_task != nullptr) { // C5d: the job joins the task's frame data; its published uses its footprint
        // what a footprint cannot vouch for is a boundary (as for a held segment): a game label, a run-ahead splice (a whole worker pass), a token, a query or
        // a draw inside one, a CPU consumer, the debugger
        bool published = job->mark == 0 && !job->splice && !job->token && job->query == 0 && !open_query &&
                         !(job->no_prerecord && Core::Vkb::Coord::CpuConsumerBoundary()) && !Core::FrameWalk::DebuggerMode();
        if (Core::Vkb::Coord::Footprint* fp = Core::Vkb::Coord::Graph::TaskFootprint(open_task->gid); published && fp != nullptr) {
            for (const Transition& tr : job->transitions) { // (a layout change writes the whole image; an unlocked job records only these)
                fp->Add(reinterpret_cast<u64>(static_cast<VkImage>(tr.image)), 0, ~0ull, true, 7, true);
            }
            published = !job->locked || PublishJob(*job, *fp);
        }
        namespace G = Core::Vkb::Coord::Graph;
        const u8 why = static_cast<u8>((job->mark != 0 ? G::Label : 0) | (job->splice ? G::Splice : 0) | (job->token ? G::Token : 0) |
                                       (job->query != 0 ? G::Query : 0) | (open_query && job->query == 0 ? G::InsideQuery : 0) |
                                       (job->no_prerecord && Core::Vkb::Coord::CpuConsumerBoundary() ? G::CpuConsumer : 0) |
                                       (Core::FrameWalk::DebuggerMode() ? G::Debugger : 0));
        G::AddJob(open_task->gid, static_cast<G::Pass>(job->PassKind()), weight, published, why, job->PassShape());
        if (job->locked) {
            const u8 k = job->PassKind() % 4;
            open_task_kinds[k] += weight;
            if (open_task_kinds[k] > open_task_kinds[open_task->kind]) {
                open_task->kind = k; // (its dominant kind so far)
            }
            open_task_kind_jobs = open_task_kinds[open_task->kind];
        }
        // C5g: dispatched once its kind is known (PassCut jobs of one kind; or at its close): recording starts while the resolver adds the rest
        if (!open_task->dispatched && (Core::Vkb::Coord::Graph::PassCut() == 0 || open_task_kind_jobs >= Core::Vkb::Coord::Graph::PassCut())) {
            open_task->dispatched = true;
            PoolDispatch(open_task);
        }
    }
    Core::Vkb::CoordTrace::Ev(Core::Vkb::CoordTrace::Add, job->coord_id, open_value);
    const auto tag=job->native;
    const auto id=job->coord_id;
    const bool packet=tag && ScheduleMode()==Scheduling::Native && !fallback.load() && !c_released_early.load() &&
        !differences.load() && ReleaseAtSubmitOn() && render::SubmissionPlan::EndPacket(
            tag,counts && job->queue==GraphicsQueue && !job->query && !job->no_prerecord,
            open_query || resume_query,open_lane,open_task!=nullptr);
    bool send_upload=false;
    const auto upload_mode=CoordTrace::UploadMode();
    if (upload_mode!=CoordTrace::PacketMode::Off && ScheduleMode()==Scheduling::Native) {
        const auto* frozen=job->work==Work::UploadCpuWritten ?
            dynamic_cast<const CoordTrace::FrozenTransfer*>(job.get()) : nullptr;
        const u64 bytes=frozen ? frozen->PayloadBytes() : 0;
        if (frozen) ++upload_seen;
        const bool safe=frozen && job->queue==Core::Vkb::NoQueue && counts &&
            !job->mark && !job->query && !job->splice && !job->no_prerecord &&
            job->copies_first.empty() && job->transitions.empty() &&
            !open_query && !resume_query && !open_lane && !open_task &&
            !route_active.load() && !route_ready && !c_released_early.load() &&
            !differences.load() && !fallback.load() && ReleaseAtSubmitOn();
        if (upload_packet.Add(open_value,bytes,safe)) {
            ++upload_ready;
            send_upload=upload_mode==CoordTrace::PacketMode::Send;
            if (upload_mode==CoordTrace::PacketMode::Reject) ++upload_refused;
        }
    }
    batch.push_back({job.release(), open_value});
    c_r4a_jobs.fetch_add(1, std::memory_order_relaxed);
    if (send_upload) {
        // Only closes existing in-order work. Never touches held jobs,
        // grants, completion callbacks, or a game submission sequence.
        const u64 stamp=CloseSubmission();
        CoordTrace::Ev(CoordTrace::UploadPacket,id,stamp,upload_packet.Count(),upload_packet.Bytes());
        ++upload_sent;
        upload_bytes.fetch_add(upload_packet.Bytes(),std::memory_order_relaxed);
    } else if (packet) {
        const u64 stamp=CloseSubmission();
        CoordTrace::Ev(CoordTrace::Packet,id,stamp,tag);
        ++packets;
    } else if (const u32 split = SplitJobs(); counts && split != 0 && (open_jobs += weight) >= split && !open_query && !open_lane) {
        (void)CloseSubmission();
        c_splits.fetch_add(1, std::memory_order_relaxed);
        c_held_at_split.fetch_add(held.size(), std::memory_order_relaxed); // issue 74: held work stays out of a split
    } else if (counts && !open_query && !open_lane && release_cuts.Cut(open_jobs)) {
        (void)CloseSubmission();
        c_release_cuts.fetch_add(1, std::memory_order_relaxed);
    } else if (batch.size() >= 32) {
        FlushBatch();
    }
}
void ResolveBody(std::unique_ptr<Job> job);
void Resolve(std::unique_ptr<Job> job) {
    if (Core::G0Census::On()) [[unlikely]] { // G0 census: resolver time by the job's pass class
        const u8 cls = job->g0_class;
        const auto t0 = std::chrono::steady_clock::now();
        ResolveBody(std::move(job));
        Core::G0Census::NoteResolve(cls, static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count()));
        return;
    }
    ResolveBody(std::move(job));
}
void ResolveBody(std::unique_ptr<Job> job) {
    Core::Vkb::CoordTrace::Ev(Core::Vkb::CoordTrace::Resolve, job->coord_id);
    if (job->mark != 0) { // issue 74: a signal or wait of a game queue (no GPU work)
        (void)Hold(job, [](std::unique_ptr<Job> j) {
            if (j->locked || !j->transitions.empty()) {
                AddToSubmission(std::move(j));
            }
        });
        return;
    }
    if (!job->locked || !job->transitions.empty()) {
        HoldForRunners();
    }
    if (!job->locked && job->transitions.empty()) {
        FlushBatch(); // (an unlocked job may wait for the GPU: what is resolved goes to its recording thread first)
        const Core::C8::Reads::JobScope reads{job->c8_guard, Core::C8::Reads::Role::JobRun};
        job->Run(vk::CommandBuffer{});
        return;
    }
    if (!job->locked) { // an unlocked job with layout changes: they go into the stream, the job runs here
        auto t = std::make_unique<TransitionJob>();
        t->locked = false;
        t->transitions.swap(job->transitions);
        AddToSubmission(std::move(t));
        c_r4a_transition_jobs.fetch_add(1, std::memory_order_relaxed);
        FlushBatch();
        const Core::C8::Reads::JobScope reads{job->c8_guard, Core::C8::Reads::Role::JobRun};
        job->Run(vk::CommandBuffer{});
        return;
    }
    t_preparing = job.get();
    {
        const Core::C8::Reads::JobScope reads{job->c8_guard, Core::C8::Reads::Role::JobPrepare};
        job->Prepare();
    }
    t_preparing = nullptr;
    if (Hold(job, [](std::unique_ptr<Job> j) {
            if (!j->locked && j->transitions.empty()) {
                return;
            }
            if (!j->locked) {
                c_r4a_transition_jobs.fetch_add(1, std::memory_order_relaxed);
            }
            AddToSubmission(std::move(j));
        })) {
        return; // issue 74: until the game's submit of its queue
    }
    AddToSubmission(std::move(job));
}
void WorkerThread(u32 index) {
    Common::SetCurrentThreadName(index == MaxWorkers + 1 ? "vkb:Async" : index == MaxWorkers ? "vkb:Queries" : index == 0 ? "vkb:Record1" : index == 1 ? "vkb:Record2" : index == 2 ? "vkb:Record3" : "vkb:Record4");
    on_recorder = true;
    u64 measured=0;
    const bool timing=Head::Timing();
    Worker& w = index == MaxWorkers + 1 ? async_worker : index == MaxWorkers ? lane_worker : workers[index];
    t_rec = &w.rec;
    std::vector<Item> mine;
    for (;;) {
        {
            std::unique_lock lock{w.m};
            if (w.items.empty()) {
                c_r4a_worker_waits.fetch_add(1, std::memory_order_relaxed);
                w.waiting = true;
                w.cv.wait(lock, [&] { return !w.items.empty(); });
                w.waiting = false;
            }
            mine.swap(w.items);
        }
        for (const Item& item : mine) {
            t_rec->value = item.value;
            if (timing && item.value!=measured) {
                measured=item.value;
                Head::Mark(measured,[now=SteadyNs()](auto& p){ p.begin=now; });
            }
            if (item.job != nullptr) {
                RunJob(*item.job);
                delete item.job;
            } else {
                if (timing) Head::Mark(item.value,[now=SteadyNs()](auto& p){ p.end=now; });
                (void)SubmitLocked();
            }
        }
        mine.clear();
    }
}

/// Run-ahead placeholders: a runner takes a worker pass's placeholder the resolver met before the pass was made, with a submission value of its own. It
/// prepares and records each job as the worker makes it (in the pass's order, into its own command buffer, which begins with a full barrier like every
/// submission), then submits in value order. The resolver goes on with what follows in later submissions; its in-order jobs wait for the runners' Prepare.
struct Runner {
    std::mutex m;
    std::condition_variable cv;
    Splice* sp = nullptr; ///< (under m) the placeholder handed over; null: free
    u64 value = 0, seq = 0;
    std::atomic<bool> busy{false};
    Rec rec;
};
std::array<Runner, 4> runners;
void RunnerThread(u32 index) {
    Common::SetCurrentThreadName(index == 0 ? "vkb:Ahead1" : index == 1 ? "vkb:Ahead2" : index == 2 ? "vkb:Ahead3" : "vkb:Ahead4");
    on_recorder = true;
    Runner& r = runners[index];
    t_rec = &r.rec;
    for (;;) {
        Splice* sp = nullptr;
        {
            std::unique_lock lock{r.m};
            r.cv.wait(lock, [&] { return r.sp != nullptr; });
            sp = r.sp;
            t_rec->value = r.value;
            t_ahead_seq = r.seq;
        }
        size_t next = 0;
        for (;;) {
            const u32 state = sp->pushed.load(std::memory_order_acquire);
            const u32 count = state & 0x7fffffffu;
            if (next < count) {
                std::vector<std::unique_ptr<Job>> take;
                {
                    std::scoped_lock lock{sp->m};
                    for (; next < sp->jobs.size(); ++next) {
                        take.push_back(std::move(sp->jobs[next]));
                    }
                }
                c_splice_jobs.fetch_add(take.size(), std::memory_order_relaxed);
                c_ahead_jobs.fetch_add(take.size(), std::memory_order_relaxed);
                for (auto& inner : take) {
                    if (!inner->locked) { // (in the pass's order; its layout changes recorded first)
                        if (!inner->transitions.empty()) {
                            TransitionJob t;
                            t.transitions.swap(inner->transitions);
                            RunJob(t);
                        }
                        {
                            const Core::C8::Reads::JobScope reads{inner->c8_guard, Core::C8::Reads::Role::JobRun};
                            inner->Run(vk::CommandBuffer{});
                        }
                        c_ahead_unlocked.fetch_add(1, std::memory_order_relaxed);
                        continue;
                    }
                    t_preparing = inner.get();
                    {
                        const Core::C8::Reads::JobScope reads{inner->c8_guard, Core::C8::Reads::Role::JobPrepare};
                        inner->Prepare();
                    }
                    t_preparing = nullptr;
                    RunJob(*inner);
                }
                continue;
            }
            if ((state & 0x80000000u) != 0) {
                break;
            }
            const u64 w0 = RecNs();
            sp->pushed.wait(state, std::memory_order_acquire);
            c_ahead_runner_wait_us.fetch_add((RecNs() - w0) / 1000, std::memory_order_relaxed);
        }
        if (sp->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) { // (the resolver's reference, handed over)
            delete sp;
        }
        t_ahead_seq = 0;
        g_ahead_open.fetch_sub(1, std::memory_order_acq_rel); // its Prepare is done: the resolver's in-order jobs may go
        g_ahead_open.notify_all();
        (void)SubmitLocked(); // in value order (an empty one only signals its value)
        t_rec->value = 0;
        {
            std::scoped_lock lock{r.m};
            r.sp = nullptr;
        }
        r.busy.store(false, std::memory_order_release);
    }
}
/// The resolver: hands `sp` (not closed yet) to a free runner with a submission of its own; false: none free (the resolver waits at it as before)
bool HandToRunner(Splice* sp) {
    for (u32 i = 0; i < runners.size(); ++i) {
        Runner& r = runners[i];
        bool expected = false;
        if (!r.busy.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
            continue;
        }
        (void)CloseSubmission(); // what came before goes first
        const u64 value = next_value.fetch_add(1, std::memory_order_relaxed) + 1;
        RaiseClosed(value); // (Drain waits until it is on the queue)
        const u64 seq = g_ahead_seq.fetch_add(1, std::memory_order_acq_rel) + 1;
        g_ahead_open.fetch_add(1, std::memory_order_acq_rel);
        {
            std::scoped_lock lock{r.m};
            r.value = value;
            r.seq = seq;
            r.sp = sp;
        }
        r.cv.notify_one();
        Core::Vkb::CoordTrace::Ev(Core::Vkb::CoordTrace::Ahead, sp->coord_id, value);
        c_ahead_splices.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    c_ahead_no_runner.fetch_add(1, std::memory_order_relaxed);
    return false;
}

void RecorderThread() {
    Common::SetCurrentThreadName("vkb:Recorder");
    on_recorder = true;
    if (Recorders() > 1) {
        for (u32 i = 0; i < Recorders(); ++i) {
            std::thread{WorkerThread, i}.detach();
        }
    }
    if (Recorders() > 1) {
        for (u32 i = 0; i < runners.size(); ++i) {
            std::thread{RunnerThread, i}.detach();
        }
    }
    for (;;) {
        std::unique_ptr<Job> job;
        job_running.store(true, std::memory_order_seq_cst);
        if (Job* j = QueuePop(); j != nullptr) {
            job.reset(j);
            queue_size.fetch_sub(1, std::memory_order_seq_cst);
        } else if (queue_size.load(std::memory_order_seq_cst) != 0) { // a producer is between its count and its link: a few instructions, unless it lost its core there
            static thread_local u32 looks = 0;
            if ((++looks & 63) != 0) {
                _mm_pause();
            } else {
                std::this_thread::yield();
            }
            continue;
        } else {
            if (Recorders() > 1) {
                FlushBatch(); // R4a: nothing resolved waits while the resolver sleeps
                PrerecFlush(); // (C3: nor what the lanes may record ahead)
            }
            job_running.store(false, std::memory_order_seq_cst);
            recorder_idle_gen.fetch_add(1, std::memory_order_seq_cst);
            recorder_idle_gen.notify_all();
            // note 82: a short spin on the queue (pause instructions, no clock reads) before sleeping. The render thread is the slower side, so the queue runs
            // empty between draws; a sleeping resolver costs the render thread a wake-up system call at its next hand-over (ZwAlertThreadByThreadIdEx, 2.4 % of
            // it). TLG_VKB_RESOLVER_SPIN=<pause iterations> (default 2000, 0 off)
            static const u32 spin = [] { const char* e = std::getenv("TLG_VKB_RESOLVER_SPIN"); return e != nullptr ? static_cast<u32>(std::strtoul(e, nullptr, 10)) : 2000u; }();
            bool arrived = false;
            for (u32 i = 0, n = render::NoRecorderSpin() ? 0 : spin; i < n; ++i) {
                if (queue_size.load(std::memory_order_relaxed) != 0) {
                    arrived = true;
                    break;
                }
                _mm_pause();
            }
            if (arrived) {
                c_rec_spin_hits.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            recorder_sleeping.store(true, std::memory_order_seq_cst);
            if (queue_size.load(std::memory_order_seq_cst) == 0) {
                const u64 s0 = RecNs();
                recorder_sleeping.wait(true, std::memory_order_seq_cst);
                c_rec_sleep_ns.fetch_add(RecNs() - s0, std::memory_order_relaxed);
                c_rec_sleeps.fetch_add(1, std::memory_order_relaxed);
            }
            recorder_sleeping.store(false, std::memory_order_seq_cst);
            continue;
        }
        // sensitivity experiment: TLG_VKB_RECORDER_SPIN_NS=N spends N ns more per draw job on the recording thread (is it on the frame's critical path)
        static const u64 spin_ns = [] { const char* e = std::getenv("TLG_VKB_RECORDER_SPIN_NS"); return e != nullptr ? std::strtoull(e, nullptr, 10) : 0ull; }();
        if (spin_ns != 0 && job->work == Work::Draw) {
            const auto until = std::chrono::steady_clock::now() + std::chrono::nanoseconds(spin_ns);
            while (std::chrono::steady_clock::now() < until) {
            }
        }
        if (job->splice) { // P1 / P2: the pass made on another thread, its jobs in this place, each as soon as it is made
            c_splice_by[static_cast<Splice*>(job.get())->label & 15].fetch_add(1, std::memory_order_relaxed);
            auto* sp = static_cast<Splice*>(job.get());
            c_splices.fetch_add(1, std::memory_order_relaxed);
            Core::Vkb::CoordTrace::Ev(Core::Vkb::CoordTrace::SpliceReach, sp->coord_id);
            if (PassTraceOn()) {
                sp->t_reach = RecNs();
                sp->q_reach = static_cast<u32>(queue_size.load(std::memory_order_relaxed));
            }
            if (!job->transitions.empty()) { // the layout changes the engine's thread decided before the placeholder (they ride on its next job: this one)
                auto t = std::make_unique<TransitionJob>();
                t->transitions.swap(job->transitions);
                if (Recorders() > 1) {
                    Resolve(std::move(t));
                } else {
                    RunJob(*t);
                }
            }
            if (Recorders() > 1 && Core::TestDelay::SpliceAhead() && (sp->pushed.load(std::memory_order_acquire) & 0x80000000u) == 0) {
                if (open_query) {
                    c_ahead_query_open.fetch_add(1, std::memory_order_relaxed); // (a query open across it: in order as before)
                } else if (ReleaseAtSubmitOn() && !held.empty() && !Core::TestDelay::AheadPastHold()) { // (C2 bound: ahead_past_hold=1 runs ahead anyway)
                    // issue 74: a runner submits the pass at once, past the hold: it would reach the GPU before the held work made before it (lost geometry on AMD)
                    c_ahead_held_work.fetch_add(1, std::memory_order_relaxed);
                } else if (HandToRunner(sp)) {
                    job.release(); // the runner holds the resolver's reference now
                    continue;
                }
            }
            size_t next = 0;
            for (;;) {
                const u32 state = sp->pushed.load(std::memory_order_acquire);
                const u32 count = state & 0x7fffffffu;
                if (next < count) {
                    std::vector<std::unique_ptr<Job>> take;
                    {
                        std::scoped_lock lock{sp->m};
                        for (; next < sp->jobs.size(); ++next) {
                            take.push_back(std::move(sp->jobs[next]));
                        }
                    }
                    c_splice_jobs.fetch_add(take.size(), std::memory_order_relaxed);
                    for (auto& inner : take) {
                        if (Recorders() > 1) {
                            Resolve(std::move(inner));
                        } else if (!HoldDirect(inner)) { // issue 74: held until the game's submit of its queue
                            RunJob(*inner);
                        }
                    }
                    continue;
                }
                if ((state & 0x80000000u) != 0) {
                    break;
                }
                c_splice_waits.fetch_add(1, std::memory_order_relaxed);
                const u64 w0 = RecNs();
                if (Recorders() > 1) {
                    FlushBatch(); // what is resolved so far goes to its recording thread while we wait
                }
                sp->pushed.wait(state, std::memory_order_acquire);
                sp->wait_ns += RecNs() - w0;
                c_splice_wait_us.fetch_add((RecNs() - w0) / 1000, std::memory_order_relaxed);
                c_splice_wait_us_by[sp->label & 15].fetch_add((RecNs() - w0) / 1000, std::memory_order_relaxed);
            }
            job.release();
            Core::Vkb::CoordTrace::Ev(Core::Vkb::CoordTrace::SpliceLeave, sp->coord_id, sp->wait_ns);
            if (PassTraceOn()) {
                sp->t_leave = RecNs();
                sp->q_leave = static_cast<u32>(queue_size.load(std::memory_order_relaxed));
                c_trace_behind_left.store(sp->wait_ns != 0 ? sp->q_leave : 0, std::memory_order_relaxed);
                std::scoped_lock lock{trace_mutex};
                trace_pending.push_back({sp->label, open_worker != nullptr ? open_value : closed_value.load(std::memory_order_relaxed) + 1, sp->t_leave});
            }
            if (sp->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                TraceDone(sp);
                delete sp;
            }
            continue;
        }
        if (PassTraceOn()) {
            if (const u64 left = c_trace_behind_left.load(std::memory_order_relaxed); left != 0) {
                c_trace_behind_left.store(left - 1, std::memory_order_relaxed);
                c_trace_behind[job->splice ? static_cast<u32>(Work::Count) : static_cast<u32>(job->work)].fetch_add(1, std::memory_order_relaxed);
            }
        }
        const u32 kind = job->locked ? static_cast<u32>(job->work) : static_cast<u32>(Work::Count);
        if (Recorders() > 1) {
            Resolve(std::move(job));
            continue;
        }
        if (HoldDirect(job)) {
            continue; // issue 74: until the game's submit of its queue
        }
        if (!RecTimesOn()) {
            RunJob(*job);
            continue;
        }
        const u64 r0 = RecNs();
        RunJob(*job);
        c_rec_run_ns[kind].fetch_add(RecNs() - r0, std::memory_order_relaxed);
        c_rec_run_n[kind].fetch_add(1, std::memory_order_relaxed);
    }
}
} // namespace

void ResolveFrameSeal(u64 frame,bool valid) {
    if (Recorders()<=1 || !on_recorder || t_rec!=&shared_rec) return;
    const auto mode=Seal::Setting();
    ++seal_offers;
    render::FrameSeal test;
    auto stop=SealStop::Ready;
    if (!valid) stop=SealStop::Previous;
    else if (seal_frame || seal_seq>=frame || !ReleaseAtSubmitOn() ||
        ScheduleMode()!=Scheduling::Native || !Core::Vkb::Seal::VolumesReady() ||
        open_query || resume_query || open_lane || (open_seg && !SealAhead()) || PrerecordOn() ||
        ((route_ready || route_active.load()) && !lane_gate.AllowsSeal(
            dedicated_lane, lane_started, route_failed.load(), Core::Vkb::Coord::ComputeRoute())) ||
        (Core::TestDelay::RecordAhead() && !SealAhead()) ||
        Core::Vkb::Coord::Graph::On() || Core::Vkb::Coord::ProducerAuthorizationOn() ||
        c_released_early.load() || differences.load() || fallback.load() || seal_failed.load())
        stop=SealStop::Gate;
    else {
        for (auto& h:held) {
            const auto& j=*h.job;
            if (!test.Add(j.queue,j.mark,j.mark?LabelOf(j):0,h.seq!=0,j.native,j.query,
                          (j.token && !SealAhead()) || j.splice || h.consumer || (j.native && j.work!=Work::Draw),
                          j.token)) break;
        }
        stop=test.Finish();
    }
    if (stop==SealStop::Ready) {
        if (mode==Seal::Mode::Check) {
            stop=SealStop::Observe;
            // Keep a CPU-only independent sample until the ordinary grant.
            std::map<u64,u64> sources;
            for (auto& h:held) if (auto* p=dynamic_cast<CoordTrace::Producer*>(h.job.get()))
                if (p->snapshots) for (auto& e:p->snapshots->entries)
                    sources[e.address]=std::max(sources[e.address],e.size);
            for (auto [addr,n]:sources) {
                auto* src=reinterpret_cast<const unsigned char*>(addr);
                seal_samples.push_back({addr,{src,src+n}});
            }
        } else if (mode==Seal::Mode::Pulse && !(frame%4)) stop=SealStop::Injected;
    }
    ++seal_stops[static_cast<size_t>(stop)];
    CoordTrace::Ev(Seal::Verdict,0,frame,static_cast<u64>(stop),
                   u64{test.graphics}|(u64{test.external}<<32));
    if (stop!=SealStop::Ready) return;
    // As a game submit does: what is still being gathered ends here.
    PrerecClose(c_prerec_cut_submit);
    PrerecFlush();
    seal_ahead_jobs.fetch_add(test.recorded,std::memory_order_relaxed);
    seal_ahead_frames.fetch_add(test.recorded!=0,std::memory_order_relaxed);
    // The existing graphics and compute callbacks stay on their original
    // path. No increment of submit_seq, fake grant, or early label write.
    seal_frame=seal_seq=frame;
    if (dedicated_lane) ++lane_seals;
    ++plans;
    selected.fetch_add(test.graphics+test.external,std::memory_order_relaxed);
    if (CoordTrace::WatchProducers()) RetainProducerGroup(frame|(1ull<<61));
    record_ahead.Released();
    // Only the first new command buffer of this fully authorized list.
    // Never split an inherited prefix or change the fallback schedule.
    const bool fresh=!open_worker && !open_jobs && !open_task;
    render::FirstBatch prefix(Head::Weight(),fresh);
    const u64 decision=Head::Timing() && fresh ? SteadyNs() : 0;
    u32 remaining=test.graphics+test.external;
    while (!held.empty()) {
        auto job=std::move(held.front().job);
        held.pop_front();
        Forget(*job);
        if (!job->mark) {
            CoordTrace::Ev(CoordTrace::Release,job->coord_id);
            ++c_released;
            ++seal_released;
            const bool token=job->token;
            AddToSubmission(std::move(job));
            if (decision && remaining==test.graphics+test.external)
                Head::Mark(token ? last_released_value : open_value,[=](auto& p){ p.frame=frame; p.decision=decision; });
            --remaining;
            if (prefix.After(open_worker!=nullptr,open_jobs,
                             open_query || resume_query || open_lane || open_task,remaining!=0)) {
                (void)CloseSubmission();
                ++Head::cuts;
            }
        }
    }
    seal_value=CloseSubmission();
    if (held_count[GraphicsQueue] || !held_signals.empty()) ++seal_failed;
    CoordTrace::Ev(Seal::Closed,0,frame,seal_value,test.markers);
}

u64 AheadSeqNow() {
    return g_ahead_open.load(std::memory_order_acquire) != 0 ? g_ahead_seq.load(std::memory_order_acquire) : 0;
}
u64 RunnerSeq() {
    return t_ahead_seq;
}
u64 RecordingGeneration() {
    return t_rec->generation; // R4a: this thread's command buffer (each one begun takes a new number)
}
bool JobPoolOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_JOB_POOL"); return e == nullptr || e[0] != '0'; }();
    return on;
}
void EnqueueImpl(std::unique_ptr<Job> job);
std::atomic<void (*)(u32)> g_before_enqueue{nullptr};
void SetBeforeEnqueue(void (*hook)(u32)) {
    g_before_enqueue.store(hook, std::memory_order_release);
}
void EnqueueNoHook(std::unique_ptr<Job> job) {
    EnqueueImpl(std::move(job));
}
void Enqueue(std::unique_ptr<Job> job) {
    if (auto* hook = g_before_enqueue.load(std::memory_order_acquire)) {
        hook(static_cast<u32>(job->work));
    }
    if (!RecTimesOn()) {
        EnqueueImpl(std::move(job));
        return;
    }
    const u64 e0 = RecNs();
    EnqueueImpl(std::move(job));
    c_enqueue_ns.fetch_add(RecNs() - e0, std::memory_order_relaxed);
}
std::atomic<u64> g_order_serial{1};
std::atomic<u32> g_open_splices{0};
u64 OrderSerial() {
    return g_order_serial.fetch_add(1, std::memory_order_acq_rel);
}
u64 SinkOpenSerial() {
    return t_sink != nullptr ? t_sink->open_serial : 0;
}
u32 OpenSplices() {
    return g_open_splices.load(std::memory_order_acquire);
}
std::mutex open_splices_mutex;
std::vector<Splice*> open_splices; ///< (open_splices_mutex) placeholders not yet closed, in stream order
thread_local bool t_mover = false; ///< issue 130: this thread runs the engine's heap mover
std::atomic<u64> c_mover_into_splice{0}, c_mover_into_stream{0};
bool MoverSinkBegin() {
    static const bool legacy = [] { const char* e = std::getenv("TLG_LEGACY_MOVER_IN_STREAM"); return e != nullptr && e[0] == '1'; }();
    if (legacy || t_sink != nullptr || t_mover) {
        return false;
    }
    t_mover = true;
    return true;
}
bool MoverIntoSplice() {
    return t_mover && g_open_splices.load(std::memory_order_acquire) != 0;
}
void MoverSinkEnd(bool begun) {
    if (begun) {
        t_mover = false;
    }
}
/// A heap mover job into the oldest placeholder still open (under the registry lock, so the placeholder cannot be freed meanwhile; under its own lock, so it is not
/// closed meanwhile); false: none open
bool PushToOldestSplice(std::unique_ptr<Job>& job) {
    std::scoped_lock lock{open_splices_mutex};
    for (Splice* s : open_splices) {
        std::scoped_lock splice_lock{s->m};
        if (s->closed.load(std::memory_order_acquire) != 0) {
            continue;
        }
        Core::Vkb::CoordTrace::Ev(Core::Vkb::CoordTrace::MoverPush, job->coord_id, 0, s->coord_id);
        s->jobs.push_back(std::move(job));
        s->pushed.fetch_add(1, std::memory_order_acq_rel);
        s->pushed.notify_all();
        return true;
    }
    return false;
}
bool PassTraceOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_PASS_TRACE"); return e != nullptr && e[0] == '1'; }();
    return on;
}
void PassTracePick(Splice* splice) {
    if (PassTraceOn() && splice != nullptr) {
        splice->t_pick = RecNs();
        splice->cpu_cycles = TraceThreadCycles();
    }
}
void PassTraceWorkerEnd(Splice* splice) {
    if (PassTraceOn() && splice != nullptr) {
        splice->t_wend = RecNs();
        splice->cpu_cycles = TraceThreadCycles() - splice->cpu_cycles;
    }
}
Splice* OpenSplice() {
    auto job = std::make_unique<Splice>();
    job->work = Work::Draw;
    job->open_serial = OrderSerial();
    if (PassTraceOn()) {
        job->t_open = RecNs();
        job->t_frame = g_trace_frame_ns.load(std::memory_order_relaxed);
    }
    g_open_splices.fetch_add(1, std::memory_order_acq_rel);
    {
        std::scoped_lock lock{open_splices_mutex};
        open_splices.push_back(job.get());
    }
    Splice* p = job.get();
    Enqueue(std::move(job));
    return p;
}
void SinkTo(Splice* splice) {
    t_sink = splice;
}
void CloseSplice(Splice* splice) {
    {
        std::scoped_lock lock{open_splices_mutex};
        std::erase(open_splices, splice);
    }
    g_open_splices.fetch_sub(1, std::memory_order_acq_rel);
    {
        std::scoped_lock splice_lock{splice->m}; // (a heap mover job pushed under this lock is counted before the close)
        if (PassTraceOn()) {
            splice->t_close = RecNs();
        }
        Core::Vkb::CoordTrace::Ev(Core::Vkb::CoordTrace::SpliceClose, splice->coord_id);
        splice->closed.store(1, std::memory_order_release);
        splice->pushed.fetch_or(0x80000000u, std::memory_order_acq_rel);
    }
    splice->pushed.notify_all();
    if (splice->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        TraceDone(splice);
        delete splice;
    }
}
namespace {
/// Issue 74: the kinds of work only a game queue's call makes (a draw, dispatch, copy, clear, fill or query); made outside such a call, it is counted
std::array<std::atomic<u64>, static_cast<u32>(Work::Count) + 1> c_untagged{}; ///< [Count]: a query
std::atomic<u64> c_unknown_queue{0};
bool QueueWork(const Job& job) {
    switch (job.work) {
    case Work::Draw: case Work::Dispatch: case Work::Copy: case Work::Clear: case Work::CopyBuffer: case Work::CopyGds: case Work::Fill:
        return true;
    default:
        return job.query != 0;
    }
}
/// The job's queue: the one whose call made it. Unlocked jobs (submits, deletions, the objects tick) and our copies of what the CPU wrote have none.
/// The queue was taken where the job was made (Job::queue): a draw batch made at its first draw and enqueued at a later call keeps its draws' queue.
void TagQueue(Job& job) {
    if (job.mark != 0 || job.splice || !ReleaseAtSubmitOn()) {
        return; // a mark: its queue is set where it is made; a splice placeholder: its jobs carry their own; switch off: nothing is held
    }
    if (!job.locked || job.work == Work::Upload || job.work == Work::UploadInitial || job.work == Work::UploadCpuWritten) {
        job.queue = Core::Vkb::NoQueue;
        return;
    }
    const u8 q = job.queue;
    if (q <= 64) {
        return;
    }
    job.queue = Core::Vkb::NoQueue;
    if (q == Core::Vkb::UnknownQueue) {
        c_unknown_queue.fetch_add(1, std::memory_order_relaxed);
    } else if (QueueWork(job)) {
        c_untagged[job.query != 0 ? static_cast<u32>(Work::Count) : static_cast<u32>(job.work)].fetch_add(1, std::memory_order_relaxed);
    } else {
        return;
    }
    static std::atomic<bool> warned{false};
    if (!warned.exchange(true)) {
        LOG_WARNING(Render_Vulkan, "vkb: {} work made outside a hook that names its game queue goes to the GPU at the next cut (issue 74; counted: stream.release_at_submit.{})",
                    q == Core::Vkb::UnknownQueue ? "a compute context's (queue not read)" : "a draw, dispatch, copy, clear, fill or query's",
                    q == Core::Vkb::UnknownQueue ? "unknown_queue" : "untagged");
    }
}
} // namespace
void EnqueueImpl(std::unique_ptr<Job> job) {
    MergePins(job->ring_pins, t_pending_pins); // C6a (D24): ring data made for it (a texture upload) is its own until it is recorded
    if (Core::C8::View::GuestReadsForbidden()) [[unlikely]] { // C8 rev3 r3g5 H1: made inside a guarded unit: its resolver / recording side is counted too
        job->c8_guard = true;
        Core::C8::Reads::NoteJobTagged();
    }
    if (Core::G0Census::On() && job->g0_class == 0xff) [[unlikely]] {
        job->g0_class = Core::G0Census::Current(); // G0 census: the class of the draw being captured on this thread
    }
    if (Core::TestDelay::OwnCensusOn()) [[unlikely]] {
        job->census_tag = Core::TestDelay::OwnJobTag(), job->census_program = Core::TestDelay::OwnJobProgram();
    } else {
        job->census_tag = 0;
    }
    if (job->mark == 0) { // issue 74: a mark carries no layout change (the next job does)
        job->transitions.swap(pending_transitions);
        pending_transitions.clear();
    }
    c_jobs.fetch_add(1, std::memory_order_relaxed);
    TagQueue(*job); // issue 74 (before a splice takes it: its queue was taken where it was made)
    job->slack = std::exchange(t_slack_next, u8{0});
    if (t_no_prerecord_next) [[unlikely]] { // C3
        job->no_prerecord = true, job->order_only = t_order_only_next;
        t_no_prerecord_next = t_order_only_next = false;
    }
    job->coord_frame = Core::Vkb::Coord::CurrentFrame(); // C4: the frame of its identity
    if (Core::Vkb::CoordTrace::Armed()) [[unlikely]] { // COORD-1212 trace: the job enters the stream
        job->coord_id = Core::Vkb::CoordTrace::NewId();
        const u64 a = static_cast<u64>(job->work) | static_cast<u64>(job->queue) << 8 | static_cast<u64>(job->mark) << 16 | static_cast<u64>(job->locked) << 24 |
                      static_cast<u64>(job->splice) << 25 | static_cast<u64>(t_sink != nullptr) << 26;
        Core::Vkb::CoordTrace::Ev(Core::Vkb::CoordTrace::Enq, job->coord_id, a, t_sink != nullptr ? t_sink->coord_id : 0);
    }
    if (t_stage.active) [[unlikely]] { // C8 rev. 3: kept privately until StageCommit / StageDiscard (identity, pins and transitions taken above)
        if (!job->splice) {
            t_stage.jobs.push_back(std::move(job));
            return;
        }
        t_stage.split = true; // (a placeholder must sit in the stream before its worker fills it: it goes now; the commit is not one position)
        c_stage_split.fetch_add(1, std::memory_order_relaxed);
    }
    if (t_mover) { // issue 130: the heap mover's copies ahead of every draw made after its swap
        if (PushToOldestSplice(job)) {
            c_mover_into_splice.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        c_mover_into_stream.fetch_add(1, std::memory_order_relaxed);
    }
    if (t_sink != nullptr) { // P1: a pass made on another thread (P2: the resolver takes it now)
        {
            std::scoped_lock lock{t_sink->m};
            t_sink->jobs.push_back(std::move(job));
            if (PassTraceOn()) {
                if (t_sink->jobs_total++ == 0) {
                    t_sink->t_first = RecNs();
                }
            }
        }
        t_sink->pushed.fetch_add(1, std::memory_order_acq_rel);
        t_sink->pushed.notify_all();
        return;
    }
    if (!RecorderOn()) {
        if (!HoldDirect(job)) {
            RunJob(*job);
        }
        return;
    }
    static std::once_flag started;
    std::call_once(started, [] { std::thread{RecorderThread}.detach(); });
    if (queue_size.load(std::memory_order_relaxed) >= MaxJobs) {
        c_job_waits_full.fetch_add(1, std::memory_order_relaxed);
        while (queue_size.load(std::memory_order_relaxed) >= MaxJobs) {
            std::this_thread::yield();
        }
    }
    // counted before it is linked: the resolver can take it the moment it is linked, and an empty count below zero looked like a full queue and like a producer at work
    const u64 size = queue_size.fetch_add(1, std::memory_order_seq_cst) + 1;
    QueuePush(job.release());
    if (size > c_jobs_most.load(std::memory_order_relaxed)) {
        c_jobs_most.store(size, std::memory_order_relaxed);
    }
    if (recorder_sleeping.load(std::memory_order_seq_cst)) {
        recorder_sleeping.store(false, std::memory_order_seq_cst);
        recorder_sleeping.notify_one();
    }
}

// ------------------------------------------------------------------------------------------------ C8 rev. 3: private staging of one unit
bool StageBegin() {
    if (t_stage.active || !RecorderOn()) {
        c_stage_refused.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    t_stage.active = true, t_stage.split = false;
    t_stage.jobs.clear();
    c_stage_begun.fetch_add(1, std::memory_order_relaxed);
    return true;
}
bool Staging() {
    return t_stage.active;
}
u32 StagedJobs() {
    return static_cast<u32>(t_stage.jobs.size());
}
bool StagedCommand(Work expected, u32 queue) {
    if (!t_stage.active || t_stage.split || queue > 64) return false;
    if (expected != Work::Dispatch && (expected != Work::Draw || queue != GraphicsQueue)) return false;
    bool found = false;
    for (const auto& job : t_stage.jobs) {
        if (job->mark != 0 || job->splice) return false;
        if (job->work == Work::Upload || job->work == Work::UploadInitial || job->work == Work::UploadCpuWritten ||
            job->work == Work::Copy || job->work == Work::CopyBuffer) continue;
        if (found || job->work != expected || job->weight != 1 || job->queue != queue || !job->locked) return false;
        found = true;
    }
    return found;
}
// Keep the fallback commands, including the original release cuts and
// their individual ring pin transfers. An undeclared job is a boundary.
namespace {
struct DepthPart final : Job {
    std::shared_ptr<DepthChoice> choice;
    std::unique_ptr<Job> game;
    bool first;
    DepthPart(std::shared_ptr<DepthChoice> pick, std::unique_ptr<Job> old, bool starts)
        : choice(std::move(pick)), game(std::move(old)), first(starts) {
        queue=game->queue;
        work=game->work;
        weight=game->weight;
        transitions=std::move(game->transitions);
        ring_pins.mask=std::exchange(game->ring_pins.mask,0);
        ring_pins.guest=std::exchange(game->ring_pins.guest,0);
        coord_id=game->coord_id;
        coord_frame=game->coord_frame;
        coord_index=game->coord_index;
        g0_class=game->g0_class;
        census_tag=game->census_tag;
        census_program=game->census_program;
        no_prerecord=true;
    }
    u8 PassKind() const override { return 0; }
    u16 PassShape() const override { return 1; }
    bool Publish(UseSink&) const override { return false; }
    void Prepare() override {
        if(first)choice->accepted.store(choice->Resolve(),std::memory_order_release);
        if(!choice->accepted.load(std::memory_order_acquire))game->Prepare();
    }
    void Run(vk::CommandBuffer cb) override {
        if(!choice->accepted.load(std::memory_order_acquire))game->Run(cb);
        else if(first)choice->Record(cb);
    }
};
}
const char* StageDepthChoice(vk::ImageView target,const std::shared_ptr<DepthChoice>& choice) {
    if(!target || !choice || !t_stage.active || t_stage.split)return "incomplete depth stage";
    frame_passes::DepthStage stage;
    for(const auto& j:t_stage.jobs) {
        const bool sideEffect=j->mark || j->query || j->splice || j->token || j->native ||
            j->producer_authorized || j->c8_guard || !j->locked || !j->copies_first.empty();
        const bool upload=j->work==Work::Upload || j->work==Work::UploadInitial ||
            j->work==Work::UploadCpuWritten || j->work==Work::CopyBuffer;
        const bool draw=j->work==Work::Draw;
        if(const auto why=stage.Add(sideEffect,upload,draw,j->queue==GraphicsQueue,
                                    !j->transitions.empty(),draw && Graphics::MatchesDepth(*j,target)))return why;
    }
    if(!stage.draws)return "no fallback draws";
    bool first=true;
    for(auto& j:t_stage.jobs)if(j->work==Work::Draw) {
        j=std::make_unique<DepthPart>(choice,std::move(j),first);
        first=false;
    }
    return nullptr;
}

StageResult StageCommit() {
    StageResult r{};
    if (!t_stage.active) {
        return r;
    }
    t_stage.active = false;
    r.split = t_stage.split;
    std::vector<std::unique_ptr<Job>> jobs = std::move(t_stage.jobs);
    t_stage.jobs.clear();
    r.jobs = static_cast<u32>(jobs.size());
    if (jobs.empty()) {
        return r;
    }
    for (u64 most = c_stage_most.load(std::memory_order_relaxed); jobs.size() > most && !c_stage_most.compare_exchange_weak(most, jobs.size());) {
    }
    c_stage_commits.fetch_add(1, std::memory_order_relaxed);
    c_stage_commit_jobs.fetch_add(jobs.size(), std::memory_order_relaxed);
    if (t_sink != nullptr) { // a worker pass: all of them into its placeholder in one push (the heap mover's pushes take the same lock: none lands in between)
        r.into_sink = true;
        c_stage_into_sink.fetch_add(1, std::memory_order_relaxed);
        {
            std::scoped_lock lock{t_sink->m};
            for (auto& j : jobs) {
                t_sink->jobs.push_back(std::move(j));
            }
            if (PassTraceOn() && t_sink->jobs_total == 0) {
                t_sink->t_first = RecNs();
            }
            t_sink->jobs_total += static_cast<u32>(jobs.size());
        }
        t_sink->pushed.fetch_add(static_cast<u32>(jobs.size()), std::memory_order_acq_rel);
        t_sink->pushed.notify_all();
        return r;
    }
    // one stream position: a placeholder already filled and closed (the resolver takes its jobs in place, in order, nothing between them; a closed
    // placeholder is never handed to a run-ahead runner; it is not in open_splices, so the heap mover cannot push into it; only the resolver holds it)
    auto sp = std::make_unique<Splice>();
    sp->work = Work::Draw;
    sp->open_serial = OrderSerial();
    sp->label = 14; // (census: a C8 committed unit)
    sp->jobs = std::move(jobs);
    sp->closed.store(1, std::memory_order_release);
    sp->pushed.store(static_cast<u32>(sp->jobs.size()) | 0x80000000u, std::memory_order_release);
    sp->refs.store(1, std::memory_order_release);
    EnqueueImpl(std::move(sp)); // (no before-enqueue hook: the caller flushed its open batch into the stage)
    return r;
}
u32 StageDiscard() {
    if (!t_stage.active) {
        return 0;
    }
    t_stage.active = false;
    std::vector<std::unique_ptr<Job>> jobs = std::move(t_stage.jobs);
    t_stage.jobs.clear();
    // the layout changes the jobs carried still have to happen: back to this thread's pending list, ahead of what is pending now
    std::vector<Transition> back;
    for (auto& j : jobs) {
        back.insert(back.end(), j->transitions.begin(), j->transitions.end());
    }
    if (!back.empty()) {
        c_stage_transitions_returned.fetch_add(back.size(), std::memory_order_relaxed);
        back.insert(back.end(), pending_transitions.begin(), pending_transitions.end());
        pending_transitions.swap(back);
    }
    c_stage_discards.fetch_add(1, std::memory_order_relaxed);
    c_stage_discard_jobs.fetch_add(jobs.size(), std::memory_order_relaxed);
    const u32 n = static_cast<u32>(jobs.size());
    jobs.clear(); // (each job's RingPins releases its never-recorded ring sections, D24)
    return n;
}
u64 GameReleaseSeq(u32 queue) {
    std::scoped_lock lock{release_marks_mutex};
    return queue <= 64 ? release_seq[queue] : 0;
}
bool GameReleaseAfter(u32 queue, u64 seq, ReleaseMark& out) {
    std::scoped_lock lock{release_marks_mutex};
    const u64 n = std::min<u64>(release_count, release_marks.size());
    bool found = false;
    for (u64 i = 0; i < n; ++i) {
        const ReleaseMark& m = release_marks[(release_count - n + i) % release_marks.size()];
        if (m.queue == queue && m.seq > seq && (!found || m.seq < out.seq)) {
            out = m, found = true;
        }
    }
    return found;
}
bool GpuSubmitNs(u64 value, u64& ns) {
    std::scoped_lock lock{release_marks_mutex};
    const u64 n = std::min<u64>(gpu_submit_count, gpu_submit_marks.size());
    for (u64 i = 0; i < n; ++i) { // (oldest first: the first submission whose value reaches `value` carried it)
        const GpuSubmitMark& m = gpu_submit_marks[(gpu_submit_count - n + i) % gpu_submit_marks.size()];
        if (m.value >= value) {
            ns = m.ns;
            return true;
        }
    }
    return false;
}

nlohmann::json StageReport() {
    return {{"begun", c_stage_begun.load()},         {"refused", c_stage_refused.load()},       {"commits", c_stage_commits.load()},
            {"commit_jobs", c_stage_commit_jobs.load()}, {"into_sink", c_stage_into_sink.load()}, {"discards", c_stage_discards.load()},
            {"discard_jobs", c_stage_discard_jobs.load()}, {"split_must_be_0", c_stage_split.load()},
            {"transitions_returned", c_stage_transitions_returned.load()}, {"most_jobs", c_stage_most.load()}};
}

namespace {
struct PendingDone {
    u32 queue;
    u64 seq;
    std::function<void(u64)> done;
};
std::mutex done_mutex;
std::deque<PendingDone> pending_dones; ///< in the order of their submits
/// The `done`s run one at a time: they touch the submit bookkeeping of native_vkb.cpp, which the game's submits ran on one thread before. On the recorder paths every
/// submit runs on the resolver (or the single recorder); on the direct path (TLG_VKB_RECORDER=0) a deferred one can run on another engine thread's submit.
std::mutex done_run_mutex;
} // namespace
void SubmitQueue(u32 queue, std::function<void(u64)> done) {
    Core::Vkb::CoordTrace::Ev(Core::Vkb::CoordTrace::GameSubmitCall, 0, queue);
    if (queue == 0 && route_active.load(std::memory_order_relaxed)) {
        route_join_request.store(true, std::memory_order_release); // C5b: what the compute queue holds is joined at the next graphics submission (once a frame)
    }
    if (!ReleaseAtSubmitOn() || queue > 64) {
        done(Submit(queue));
        return;
    }
    const u64 release_ns = MarkNs();
    Snapshot snap{};
    const bool ack=queue==GraphicsQueue && Seal::Setting()!=Seal::Mode::Off &&
                   Recorders()>1 && on_recorder && t_rec==&shared_rec;
    if (ack && !seal_samples.empty()) {
        u64 same=0;
        for (auto& sample:seal_samples)
            same+=std::memcmp(sample.bytes.data(),reinterpret_cast<const void*>(sample.address),sample.bytes.size())==0;
        sample_same+=same;
        sample_changed+=seal_samples.size()-same;
        CoordTrace::Ev(Seal::RingCompare,0,GraphicsSubmits(),same,seal_samples.size()-same);
        seal_samples.clear();
    }
    const auto extra=ack && seal_frame ? held.size() : 0;
    const u64 value = SubmitImpl(queue, &snap);
    if (ack && seal_frame) {
        CoordTrace::Ev(Seal::Ack,0,seal_frame,value,extra);
        seal_after+=extra;
        if (extra || value<seal_value || !seal_value) ++seal_failed;
        else ++seal_matched;
        seal_frame=seal_value=0;
    }
    {
        std::scoped_lock lock{release_marks_mutex};
        const u64 seq = ++release_seq[queue];
        const bool deferred = snap.seq >= snap.oldest_waiting[queue]; // (part of its work waits behind another queue's label: SubmitQueue's own test)
        release_marks[release_count++ % release_marks.size()] = {.seq = seq, .ns = release_ns, .value = value, .queue = queue, .deferred = deferred};
    }
    std::vector<std::function<void(u64)>> ready;
    {
        std::scoped_lock lock{done_mutex};
        pending_dones.push_back({queue, snap.seq, std::move(done)});
        for (auto it = pending_dones.begin(); it != pending_dones.end();) {
            if (it->seq >= snap.oldest_waiting[it->queue]) { // part of that submit's work still waits behind another queue's signal
                ++it;
                continue;
            }
            CoordTrace::Ev(CoordTrace::Callback,0,it->queue,it->seq,value);
            ready.push_back(std::move(it->done));
            it = pending_dones.erase(it);
        }
        if (!pending_dones.empty() && pending_dones.back().queue == queue && pending_dones.back().seq == snap.seq) {
            c_done_later.fetch_add(1, std::memory_order_relaxed);
        }
        if (pending_dones.size() > c_done_later_most_jobs.load(std::memory_order_relaxed)) {
            c_done_later_most_jobs.store(pending_dones.size(), std::memory_order_relaxed);
        }
    }
    std::scoped_lock run_lock{done_run_mutex};
    for (std::function<void(u64)>& d : ready) {
        d(value);
    }
}
namespace {
void NoteMark(u32 queue, u64 label, u8 mark) {
    if (!ReleaseAtSubmitOn() || !Ready() || queue > 64 || label == 0) {
        return;
    }
    auto job = std::make_unique<MarkJob>();
    job->locked = false;
    job->queue = static_cast<u8>(queue);
    job->mark = mark;
    job->label = label & 0xfffffffffffcull; // the label's dword pair (as the async census keys it)
    Enqueue(std::move(job));
}
} // namespace
void NoteSignal(u32 queue, u64 label) {
    NoteMark(queue, label, MarkSignal);
}
void NoteWait(u32 queue, u64 label) {
    NoteMark(queue, label, MarkWait);
}

void Drain() {
    if (!RecorderOn() || on_recorder) {
        return;
    }
    const auto t0 = std::chrono::steady_clock::now();
    for (;;) {
        const u64 gen = recorder_idle_gen.load(std::memory_order_seq_cst);
        if (queue_size.load(std::memory_order_seq_cst) == 0 && !job_running.load(std::memory_order_seq_cst)) {
            break;
        }
        recorder_idle_gen.wait(gen, std::memory_order_seq_cst);
    }
    if (graphics_waiting.load(std::memory_order_acquire)) {
        c_flip_graphics_waiting.fetch_add(1, std::memory_order_relaxed); // issue 74: the flip's frame still has device context work behind a wait (counted)
    }
    if (Recorders() > 1) { // R4a: and the submissions the resolver closed are on the queue
        const u64 target = closed_value.load(std::memory_order_acquire);
        for (u64 last = last_value.load(std::memory_order_acquire); last < target; last = last_value.load(std::memory_order_acquire)) {
            last_value.wait(last, std::memory_order_acquire);
        }
    }
    c_drains.fetch_add(1, std::memory_order_relaxed);
    if (PassTraceOn()) {
        g_trace_frame_ns.store(RecNs(), std::memory_order_relaxed);
    }
    c_drain_us.fetch_add(static_cast<u64>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count()), std::memory_order_relaxed);
}

bool InTurn(std::function<void()> then) {
    if (!RecorderOn() || on_recorder || Recorders() < 2) {
        return false;
    }
    c_turns_asked.fetch_add(1, std::memory_order_relaxed);
    DeferUnlocked([then = std::move(then)](vk::CommandBuffer) mutable { // (after every job this thread made: the submissions they went to are closed, as Drain takes it)
        if (graphics_waiting.load(std::memory_order_acquire)) {
            c_flip_graphics_waiting.fetch_add(1, std::memory_order_relaxed); // issue 74: the flip's frame still has device context work behind a wait (counted)
        }
        if (in_turn.Behind(closed_value.load(std::memory_order_acquire), then)) {
            c_turns_at_once.fetch_add(1, std::memory_order_relaxed);
            RunInTurn(then);
        }
    });
    return true;
}
void WaitInTurn() {
    if (t_through != 0) {
        return;
    }
    const u64 asked = c_turns_asked.load(std::memory_order_relaxed);
    u64 done = c_turns_done.load(std::memory_order_acquire);
    if (done >= asked || on_recorder) {
        return;
    }
    const auto t0 = std::chrono::steady_clock::now();
    for (; done < asked; done = c_turns_done.load(std::memory_order_acquire)) {
        c_turns_done.wait(done, std::memory_order_acquire);
    }
    c_turns_waited.fetch_add(1, std::memory_order_relaxed);
    c_turns_waited_us.fetch_add(static_cast<u64>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count()), std::memory_order_relaxed);
}

void Wait(u64 value) {
    WaitFor(value, false);
}
void WaitFor(u64 value, bool picture_only) {
    if (value >= TicketBase) [[unlikely]] { // C3: a ticket: its value once released (a wait before the release is not expected: counted, bounded)
        const auto t0 = std::chrono::steady_clock::now();
        u64 real = ResolveTicket(value);
        while (real == ~0ull && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(1)) {
            std::this_thread::yield();
            real = ResolveTicket(value);
        }
        if (real == ~0ull) {
            c_prerec_value_unhandled.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        value = real;
    }
    if (instance == nullptr || value == 0) {
        return;
    }
    const vk::Device device = instance->GetDevice();
    const auto t0 = std::chrono::steady_clock::now();
    while (device.getSemaphoreCounterValue(timeline).value < value) {
        const vk::SemaphoreWaitInfo wait{.semaphoreCount = 1, .pSemaphores = &timeline, .pValues = &value};
        if (device.waitSemaphores(wait, 100'000'000ull) == vk::Result::eErrorDeviceLost) {
            LOG_ERROR(Render_Vulkan, "vkb: device lost while waiting for the frame stream");
            return;
        }
    }
    if (const u64 cv = ComputeNeededFor(value); cv != 0) { // C5b: routed units up to it run on the compute queue: done when it has passed them too
        while (ComputeDone() < cv) {
            const vk::SemaphoreWaitInfo wait{.semaphoreCount = 1, .pSemaphores = &compute_timeline, .pValues = &cv};
            if (device.waitSemaphores(wait, 100'000'000ull) == vk::Result::eErrorDeviceLost) {
                LOG_ERROR(Render_Vulkan, "vkb: device lost while waiting for the coordination compute queue");
                route_failed.store(true);
                return;
            }
        }
    }
    if (const u64 ticket = picture_only ? 0 : AsyncNeededFor(value); ticket != 0) { // (and the async compute in front of it)
        while (AsyncDone() < ticket) {
            const vk::SemaphoreWaitInfo wait{.semaphoreCount = 1, .pSemaphores = &async_timeline, .pValues = &ticket};
            if (device.waitSemaphores(wait, 100'000'000ull) == vk::Result::eErrorDeviceLost) {
                LOG_ERROR(Render_Vulkan, "vkb: device lost while waiting for the async compute queue");
                route_failed.store(true);
                return;
            }
        }
    }
    const u64 us = static_cast<u64>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count());
    const u64 ms = us / 1000;
    if (ms > c_wait_ms_max.load(std::memory_order_relaxed)) {
        c_wait_ms_max.store(ms, std::memory_order_relaxed);
    }
    c_waits.fetch_add(1, std::memory_order_relaxed);
    c_wait_us_total.fetch_add(us, std::memory_order_relaxed);
}

std::atomic<u64> g_ring_generation{0};
u64 HostRingGeneration() {
    return g_ring_generation.load(std::memory_order_acquire);
}
/// (ring_mutex) D24: may section `s` be entered again (its data overwritten)? Nothing pins it, and its data's value is done. A value already on the queue
/// is waited for (the GPU alone finishes it); one not on the queue yet (its unit is recorded or submitted by other threads, maybe by this one) is not: the
/// section is skipped.
bool RingSectionFree(u32 s) {
    if (ring_unsub[s].load(std::memory_order_seq_cst) != 0) {
        return false;
    }
    const u64 v = ring_value[s].load(std::memory_order_seq_cst);
    if (v == 0 || v <= SafeCompleted()) {
        return true;
    }
    if (v <= last_value.load(std::memory_order_acquire)) {
        c_ring_value_waits.fetch_add(1, std::memory_order_relaxed);
        Wait(v);
        return true;
    }
    return false;
}
void ShareHostPins(RingPins& dst,const RingPins& src) {
    ForEachPin(src.mask,[&](u32 section){ PinSection(dst,section); });
}
Slice HostRing(u64 size, u64 alignment) {
    return HostRingFor(RingOwner(), size, alignment);
}
Slice HostRingFor(RingPins& owner, u64 size, u64 alignment) {
    std::unique_lock lock{ring_mutex};
    alignment = std::max<u64>(alignment, 16);
    const auto t0 = std::chrono::steady_clock::now();
    bool forced = false, warned_full = false;
    u32 scanned = 0;
    u64 at = 0;
    u32 first = 0, last = 0;
    bool wrapped = false;
    for (;;) {
        at = (ring_head + alignment - 1) & ~(alignment - 1);
        wrapped = false;
        if (at + size > RingBytes) {
            at = 0;
            wrapped = true;
        }
        first = static_cast<u32>(at / RingSection), last = static_cast<u32>((at + size - 1) / RingSection);
        u32 blocked = ~0u;
        for (u32 sec = first; sec <= last && blocked == ~0u; ++sec) {
            if ((sec == ring_cur_sec && !wrapped) || forced) {
                continue; // (the section the head is in: entered already)
            }
            if (!RingSectionFree(sec)) {
                blocked = sec;
            }
        }
        if (blocked == ~0u) {
            break;
        }
        // its data is still needed: the head goes past it (nothing is overwritten); per-thread chunks are taken again
        c_ring_skips.fetch_add(1, std::memory_order_relaxed);
        g_ring_generation.fetch_add(1, std::memory_order_seq_cst);
        ring_head = std::min<u64>(u64{blocked + 1} * RingSection, RingBytes);
        ring_cur_sec = ~0u;
        if (++scanned > 2 * RingSections) { // every section is held by work not on the queue yet: wait for it to go out (other threads record and submit it)
            if (!warned_full) {
                warned_full = true;
                c_ring_full_waits.fetch_add(1, std::memory_order_relaxed);
            }
            lock.unlock();
            std::this_thread::sleep_for(std::chrono::microseconds(200));
            lock.lock();
            scanned = 0;
            if (std::chrono::steady_clock::now() - t0 > std::chrono::seconds(2)) { // (should never happen: counted, warned)
                forced = true;
                c_ring_forced.fetch_add(1, std::memory_order_relaxed);
                LOG_WARNING(Render_Vulkan, "vkb: the host ring is held whole by work not submitted for 2 s: a section is overwritten (stream.host_ring_forced)");
            }
        }
    }
    if (wrapped) {
        c_ring_wraps.fetch_add(1, std::memory_order_relaxed);
        g_ring_generation.fetch_add(1, std::memory_order_seq_cst); // R3c: per-thread chunks taken before the wrap are not used further
    }
    for (u32 sec = first; sec <= last; ++sec) {
        if (sec != ring_cur_sec || wrapped) {
            ring_value[sec].store(0, std::memory_order_seq_cst); // (entered: its old data is done with)
        }
    }
    ring_cur_sec = last;
    frame_ring_bytes += size;
    if (frame_ring_bytes > RingBytes) {
        c_ring_overrun.fetch_add(1, std::memory_order_relaxed); // one frame used more than the ring (counted)
    }
    ring_head = at + size;
    c_ring_bytes.fetch_add(size, std::memory_order_relaxed);
    for (u32 sec = first; sec <= last; ++sec) {
        PinSection(owner, sec);
    }
    return {vk::Buffer{ring_buffer.buffer}, at, static_cast<u8*>(ring_buffer.mapped) + at};
}
void PinGuestRing(u32 first, u32 last) {
    RingPins& owner = t_preparing != nullptr ? t_preparing->ring_pins : RingOwner(); // (a job's Prepare on the resolver: the job itself)
    for (u32 s = first; s <= last && s < GuestSections; ++s) {
        if ((owner.guest & (1ull << s)) == 0) {
            owner.guest |= 1ull << s;
            guest_unsub[s].fetch_add(1, std::memory_order_seq_cst);
            c_guest_pins.fetch_add(1, std::memory_order_relaxed);
        }
    }
}
bool GuestSectionFree(u32 s) {
    if (s >= GuestSections || guest_unsub[s].load(std::memory_order_seq_cst) != 0) {
        return false;
    }
    const u64 v = guest_value[s].load(std::memory_order_seq_cst);
    if (v == 0 || v <= SafeCompleted()) {
        return true;
    }
    if (v <= last_value.load(std::memory_order_acquire)) {
        c_guest_value_waits.fetch_add(1, std::memory_order_relaxed);
        Wait(v);
        return true;
    }
    return false;
}
void GuestSectionEntered(u32 s) {
    if (s < GuestSections) {
        guest_value[s].store(0, std::memory_order_seq_cst);
    }
}
nlohmann::json GuestPinReport() {
    u32 pinned = 0;
    for (const auto& u : guest_unsub) {
        pinned += u.load(std::memory_order_relaxed) != 0 ? 1 : 0;
    }
    return {{"pins", c_guest_pins.load()}, {"value_waits", c_guest_value_waits.load()}, {"owners_dropped_unrecorded", c_guest_pins_released.load()},
            {"sections_pinned_now", pinned}};
}
bool PinRing(u64 offset, u64 size, u64 generation) {
    RingPins& owner = RingOwner();
    const u32 first = static_cast<u32>(offset / RingSection), last = static_cast<u32>((offset + std::max<u64>(size, 1) - 1) / RingSection);
    u64 added = 0;
    for (u32 sec = first; sec <= last; ++sec) {
        if ((owner.mask & (1ull << sec)) == 0) {
            PinSection(owner, sec);
            added |= 1ull << sec;
        }
    }
    if (added != 0 && g_ring_generation.load(std::memory_order_seq_cst) != generation) { // the ring moved on before the pin: the section may be in use again
        ForEachPin(added, [](u32 sec) { ring_unsub[sec].fetch_sub(1, std::memory_order_seq_cst); });
        owner.mask &= ~added;
        c_ring_pins_retaken.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    return true;
}

vk::Buffer HostRingBuffer() {
    return vk::Buffer{ring_buffer.buffer};
}
vk::Buffer GdsBuffer() {
    return vk::Buffer{gds_buffer.buffer};
}
vk::Buffer HostCacheArena() {
    return vk::Buffer{cache_arena.buffer};
}
vk::Buffer HostScratch() {
    return vk::Buffer{scratch_buffer.buffer};
}
namespace {
struct TickCopyJob final : Job {
    void Run(vk::CommandBuffer cmd) override {
        const vk::Buffer b{tick_copy_buffer.buffer};
        const u64 n = TickCopyBytes();
        Hazard(cmd, {BufferUse(b, 0, n, false), BufferUse(b, n, n, true)}, Agent::Transfer);
        cmd.copyBuffer(b, b, vk::BufferCopy{0, n, n});
    }
};
} // namespace
void TestTickCopy() {
    if (TickCopyBytes() == 0 || !tick_copy_buffer.buffer) {
        return;
    }
    auto job = std::make_unique<TickCopyJob>();
    job->work = Work::CopyBuffer;
    Enqueue(std::move(job));
    c_tick_copies.fetch_add(1, std::memory_order_relaxed);
}
vk::Buffer NullBuffer() {
    return vk::Buffer{null_buffer.buffer};
}
vk::ImageView NullImageView(bool) {
    return null_view;
}

void NoteBytes(Work work, u64 bytes) {
    const u32 k = static_cast<u32>(work);
    if (k < WorkKinds) {
        work_bytes[k].fetch_add(bytes, std::memory_order_relaxed);
        work_jobs[k].fetch_add(1, std::memory_order_relaxed);
    }
}

u32 Stamp(vk::CommandBuffer cmd) {
    return StampsLean() ? ~0u : StampLocked(cmd);
}
bool StampsForcedFull() {
    // R5 (note 31): lean by default; the detailed meters (per kind, per pass, per dispatch) cost about 0.9 ms of GPU a frame (+9 fps without them).
    // TLG_VKB_STAMPS=1 (or TLG_VKB_PASS_STATS=1 / TLG_VKB_PASS_DUMP=1, which need them) turns them on for the whole run.
    static const bool on = [] {
        for (const char* name : {"TLG_VKB_STAMPS", "TLG_VKB_PASS_STATS", "TLG_VKB_PASS_DUMP"}) {
            if (const char* e = std::getenv(name); e != nullptr && e[0] == '1') {
                return true;
            }
        }
        return false;
    }();
    return on;
}
bool StampsLean() {
    // note 87: decided per command buffer at its begin (full with TLG_VKB_STAMPS=1, and while debugger mode records)
    return t_rec->lean;
}

void NoteInPlaceWrite(vk::Buffer buffer, u64 offset, u64 size) {
    if (StageOn()) {
        std::scoped_lock written_lock{frame_written_mutex};
        Note(frame_written, BufferUse(buffer, offset, size, true), 4);
    }
}

void NewFrame() {
    OverlapCensus::frame_now.fetch_add(1, std::memory_order_relaxed);
    std::scoped_lock lock{mutex};
    t_rec->stage_map.clear();
    t_rec->stage_regions.clear();
    std::scoped_lock written_lock{frame_written_mutex};
    frame_written.Clear();
}

void FirstAnswer(u64 address, u32 pairs) {
    std::scoped_lock lock{blocks_mutex};
    QueryBlock& block = query_blocks[address];
    block.pairs = pairs;
    if (!block.answered) {
        block.answered = true;
        WriteAnswerLocked(address, true); // nothing measured for this block yet: "visible" until the first real answer
        c_q_first.fetch_add(1, std::memory_order_relaxed);
    }
}

void QueryBegin(vk::CommandBuffer cmd, u64 address, bool chained) {
    if (!occlusion_pool) {
        return;
    }
    if (t_rec->query_open) {
        c_q_nested.fetch_add(1, std::memory_order_relaxed); // (the game does not nest them) the new block keeps its last answer
        return;
    }
    u32 index = 0;
    {
        std::scoped_lock blocks_lock{blocks_mutex}; // R4a: the slots are shared by the recording threads and the poll
        index = query_next;
        query_next = (query_next + 1) % QuerySlots;
        if (query_slots[index].pending) {
            c_q_dropped.fetch_add(1, std::memory_order_relaxed);
        }
        query_slots[index] = {address, 0, false, false, chained};
    }
    cmd.resetQueryPool(occlusion_pool, index, 1);
    cmd.beginQuery(occlusion_pool, index, {});
    t_rec->query_open = true;
    t_rec->query_open_index = index;
    t_rec->query_open_address = address;
    if (!chained) {
        c_q_begun.fetch_add(1, std::memory_order_relaxed);
    }
}

void QueryCut(vk::CommandBuffer cmd) {
    if (!t_rec->query_open) {
        return;
    }
    cmd.endQuery(occlusion_pool, t_rec->query_open_index);
    {
        std::scoped_lock blocks_lock{blocks_mutex};
        QuerySlot& slot = query_slots[t_rec->query_open_index];
        slot.pending = true;
        slot.cut = true;
        slot.value = RecValue(); // this command buffer's
    }
    t_rec->query_open = false;
    c_q_carried.fetch_add(1, std::memory_order_relaxed);
}

void QueryEnd(vk::CommandBuffer cmd, u64 address) {
    if (!t_rec->query_open || t_rec->query_open_address != address) {
        c_q_unmatched_end.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    cmd.endQuery(occlusion_pool, t_rec->query_open_index);
    {
        std::scoped_lock blocks_lock{blocks_mutex};
        query_slots[t_rec->query_open_index].pending = true;
        query_slots[t_rec->query_open_index].value = RecValue(); // this command buffer's
    }
    t_rec->query_open = false;
    c_q_ended.fetch_add(1, std::memory_order_relaxed);
}

void PollQueries() {
    if (!occlusion_pool) {
        return;
    }
    std::scoped_lock lock{mutex};
    const u64 done = CompletedValue();
    std::scoped_lock blocks_lock{blocks_mutex};
    // in issue order: from the oldest slot (the next one to be handed out) around the ring, so a newer answer for the same block is written last
    // (api-contract review B4: index order wrote an older answer over a newer one across the wrap)
    const u32 oldest = query_next;
    for (u32 k = 0; k < QuerySlots; ++k) {
        const u32 index = (oldest + k) % QuerySlots;
        QuerySlot& slot = query_slots[index];
        if (!slot.pending || slot.value > done) {
            continue;
        }
        std::array<u64, 2> result{}; // the sample count, its availability
        const vk::Result status = instance->GetDevice().getQueryPoolResults(occlusion_pool, index, 1, sizeof(result), result.data(), sizeof(result),
                                                                           vk::QueryResultFlagBits::e64 | vk::QueryResultFlagBits::eWithAvailability);
        if (status != vk::Result::eSuccess || result[1] == 0) {
            continue;
        }
        slot.pending = false;
        bool seen = result[0] != 0;
        if (slot.chained) { // D4-10: the earlier parts of this interval (the GPU finishes submissions in order, and this loop goes in issue order)
            if (const auto it = query_chain_seen.find(slot.address); it != query_chain_seen.end()) {
                seen = seen || it->second;
                query_chain_seen.erase(it);
            }
            c_q_chained_answers.fetch_add(1, std::memory_order_relaxed);
        }
        if (slot.cut) {
            query_chain_seen[slot.address] = seen; // the interval goes on in a chained query: no answer yet
            continue;
        }
        (seen ? c_q_seen : c_q_hidden).fetch_add(1, std::memory_order_relaxed);
        WriteAnswerLocked(slot.address, seen);
    }
}

bool StageRead(vk::Buffer& buffer, u64& offset, u64 size) {
    if (!StageOn() || !stage_buffer.buffer || size == 0) {
        return false;
    }
    if (size > StageMaxRange) {
        c_stage_too_big.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    const Use u = BufferUse(buffer, offset, size, false);
    NoteTouches(std::span<const Use>{&u, 1});
    if (FootprintsOn()) [[unlikely]] {
        t_rec->fp.Add(u.handle, u.begin, u.end, false, Core::Vkb::Coord::AgentTransfer);
    }
    if (Touches(t_rec->cmd_written, u) != 0) { // (a write in an earlier submission is before the copy in queue order)
        c_stage_written.fetch_add(1, std::memory_order_relaxed); // our GPU work wrote it earlier in this submission: the copy in front would miss that
        return false;
    }
    const StageKey key{u.handle, offset, size};
    const bool merge = StageMergeOn();
    if (!merge) {
        if (const auto it = t_rec->stage_map.find(key); it != t_rec->stage_map.end()) {
            buffer = vk::Buffer{stage_buffer.buffer};
            offset = it->second;
            c_stage_reused.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
    }
    // issue 111: what is copied. Without merging: the read itself. With it: from the read's start rounded down to 256 bytes (the ring offset keeps the read's
    // offset modulo 256, so every alignment the draw met still holds), widened over the regions of this submission it overlaps; a region that holds the read
    // already is used as it is. Before: draws reading the same buffer with a different end (an index range up to the draw's last index) copied it once each.
    u64 copy_from = offset, copy_size = size;
    bool keep = false; // the copy is kept as a region of this submission
    if (merge) {
        auto& regions = t_rec->stage_regions;
        u64 lo = offset & ~255ull, hi = offset + size;
        auto next = regions.upper_bound({u.handle, offset});
        auto first = next;
        if (next != regions.begin()) {
            const auto before = std::prev(next);
            if (before->first.first == u.handle && before->second.first > lo) {
                if (before->second.first >= offset + size) {
                    buffer = vk::Buffer{stage_buffer.buffer};
                    offset = before->second.second + (offset - before->first.second);
                    c_stage_covered.fetch_add(1, std::memory_order_relaxed);
                    return true;
                }
                first = before;
                lo = std::min(lo, before->first.second);
            }
        }
        auto last = next;
        while (last != regions.end() && last->first.first == u.handle && last->first.second < hi) {
            hi = std::max(hi, last->second.first);
            ++last;
        }
        if (hi - lo <= StageMaxRange) {
            if (first != last) {
                c_stage_merged.fetch_add(1, std::memory_order_relaxed);
            }
            copy_from = lo, copy_size = hi - lo, keep = true;
            regions.erase(first, last); // the union takes their place (draws recorded before keep their own copies)
        } else {
            c_stage_merge_too_big.fetch_add(1, std::memory_order_relaxed); // the union would pass the size limit: the read alone, not kept as a region
        }
    }
    size = copy_size; // the ring space and the copy below are for the copied range
    std::unique_lock stage_lock{stage_mutex}; // R4a: the ring, its regions and its stamps are shared by the recording threads
    t_ticket_ok = true;
    const u64 mine = RecValue();
    t_ticket_ok = false;
    const u64 head_before = stage_head;
    boost::container::small_vector<StageRegion, 8> popped; // C3: restored when a pre-recording thread gives the copy up
    u64 at = (stage_head + 255) & ~255ull;
    if (at + size > StageBytes) {
        at = 0;
        t_rec->stage_map.clear(); // (copies of this frame before the wrap are not reused after it)
        t_rec->stage_regions.clear();
    }
    // the region is free once the submissions that used it are done on the GPU: the ring is used in order, so only its oldest regions can be in the way
    u64 wait_for = 0;
    while (!stage_in_flight.empty()) {
        const StageRegion& r = stage_in_flight.front();
        if (!(at < r.end && r.begin < at + size)) {
            break;
        }
        if (r.value >= mine) {
            c_stage_own_overlap.fetch_add(1, std::memory_order_relaxed); // R4a: this submission's own (or a later one's): never waited for (a wrap within it)
            break;
        }
        wait_for = std::max(wait_for, r.value);
        popped.push_back(r);
        stage_in_flight.pop_front();
    }
    if (t_rec->ticket != 0 && wait_for != 0 && (wait_for >= TicketBase || CompletedValue() < wait_for)) [[unlikely]] {
        // C3: a pre-recording thread never waits here (the submission it would wait for may wait in value order for a segment of this thread): read in place
        for (auto it = popped.rbegin(); it != popped.rend(); ++it) {
            stage_in_flight.push_front(*it);
        }
        stage_head = head_before;
        c_prerec_stage_skipped.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    stage_head = at + size;
    stage_in_flight.push_back({at, at + size, mine, ++stage_seq}); // reserved now; the wait below runs without the lock (the submission it waits for may be another recording thread's)
    if (mine >= TicketBase) {
        t_rec->ticket_regions.push_back(stage_seq);
    }
    stage_lock.unlock();
    if (wait_for != 0 && CompletedValue() < wait_for) {
        Wait(wait_for);
        c_stage_waits.fetch_add(1, std::memory_order_relaxed);
    }
    EnsureStageCmd();
    t_rec->stage_cmd.copyBuffer(buffer, vk::Buffer{stage_buffer.buffer}, vk::BufferCopy{copy_from, at, size});
    if (keep) {
        t_rec->stage_regions.insert_or_assign({u.handle, copy_from}, std::pair<u64, u64>{copy_from + size, at});
    } else if (!merge) {
        t_rec->stage_map.emplace(key, at);
    }
    if (u64 rh = 0, rb = 0, re = 0; Core::Vkb::FrameRingInPlace(rh, rb, re) && rh == u.handle && copy_from >= rb && copy_from + size <= re) {
        c_stage_ring.fetch_add(1, std::memory_order_relaxed);
        c_stage_ring_bytes.fetch_add(size, std::memory_order_relaxed);
    }
    buffer = vk::Buffer{stage_buffer.buffer};
    offset = at + (offset - copy_from);
    c_staged.fetch_add(1, std::memory_order_relaxed);
    c_staged_bytes.fetch_add(size, std::memory_order_relaxed);
    return true;
}
/// The command buffer in front of the current one (V4h copies, U1 hoisted uploads): made at its first use, with its barrier
void EnsureStageCmd() {
    if (!t_rec->stage_cmd) {
        MakePool();
        const vk::CommandBufferAllocateInfo ai{.commandPool = t_rec->pool, .level = vk::CommandBufferLevel::ePrimary, .commandBufferCount = 1};
        t_rec->stage_cmd = instance->GetDevice().allocateCommandBuffers(ai).value[0];
        (void)t_rec->stage_cmd.begin(vk::CommandBufferBeginInfo{.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
        const vk::MemoryBarrier2 barrier{.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands, .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
                                         .dstStageMask = vk::PipelineStageFlagBits2::eAllTransfer,
                                         .dstAccessMask = vk::AccessFlagBits2::eTransferRead | vk::AccessFlagBits2::eTransferWrite};
        t_rec->stage_cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &barrier});
        t_rec->stage_stamp_open = ~0u;
        bool stamp = false;
        {
            std::scoped_lock stamp_lock{stage_mutex};
            stamp = stage_stamp_pool && stage_stamped.size() < StageStampPairs;
            if (stamp) {
                t_rec->stage_stamp_open = 2 * (stage_stamp_next++ % StageStampPairs);
            }
        }
        if (stamp) {
            t_rec->stage_cmd.resetQueryPool(stage_stamp_pool, t_rec->stage_stamp_open, 2);
            t_rec->stage_cmd.writeTimestamp2(vk::PipelineStageFlagBits2::eAllCommands, stage_stamp_pool, t_rec->stage_stamp_open);
        }
    }
}

namespace {
u32 StampLocked(vk::CommandBuffer cmd) {
    // mutex held by the caller (Record)
    if (!t_rec->stamping || t_rec->stamp_count >= MaxStamps) {
        if (t_rec->cost_level != 0) {
            Core::Vkb::GpuCosts::NoteFull();
        }
        return ~0u;
    }
    if (t_rec->cost_level != 0) [[unlikely]] {
        Core::Vkb::GpuCosts::Label& l = t_rec->costs.emplace_back();
        l.job = Core::Vkb::CoordTrace::Current(), l.work = static_cast<u8>(t_rec->current_work);
        if (t_rec->pass_open && !t_rec->pass_stamps.empty() && t_rec->pass_stamps.back().end == ~0u) { // (its begin was written before it opened, its end while it was still open)
            const PassStamp& p = t_rec->pass_stamps.back();
            l.pass = static_cast<u32>(t_rec->pass_stamps.size() - 1), l.target = p.target, l.width = static_cast<u16>(p.width), l.height = static_cast<u16>(p.height);
            l.colours = static_cast<u8>(p.colors), l.b = p.ps, l.what = Core::Vkb::GpuCosts::Pass;
        }
    }
    cmd.writeTimestamp2(vk::PipelineStageFlagBits2::eAllCommands, stamp_pools[t_rec->generation % StampPools], t_rec->stamp_count);
    t_rec->last_stamp = t_rec->stamp_count;
    return t_rec->stamp_count++;
}
} // namespace

u64 Generation() {
    return t_rec->generation;
}
u32 Costing() {
    return t_rec->cost_level;
}
void CostLabel(u8 what, u64 a, u64 b, u32 count) {
    if (t_rec->cost_level != 0 && !t_rec->costs.empty()) {
        Core::Vkb::GpuCosts::Label& l = t_rec->costs.back();
        l.what = what, l.a = a, l.b = b != 0 ? b : l.b, l.count = count;
    }
}
void CostStamp(vk::CommandBuffer cmd, u8 what, u64 a, u64 b, u32 count) {
    if (t_rec->cost_level != 0 && StampLocked(cmd) != ~0u) {
        CostLabel(what, a, b, count);
    }
}
const u8* HostBytes(vk::Buffer buffer, u64 offset, u64 size) {
    if (static_cast<VkBuffer>(buffer) == ring_buffer.buffer && ring_buffer.mapped != nullptr) {
        return static_cast<const u8*>(ring_buffer.mapped) + offset;
    }
    return Core::Vkb::InPlaceBytes(reinterpret_cast<u64>(static_cast<VkBuffer>(buffer)), offset, size);
}

namespace {
// The frame timeline capture (F9 frame profiler, F8 stall profiler, timeline_report.py): the GPU time of our submissions, as the old PS4 path's
// GpuTimeline wrote it. Our stamps are in the GPU clock; VK_EXT_calibrated_timestamps maps them to the CPU clock of FrameTimeline::Now (QPC on Windows).
// Recorded only while a capture runs, from the stamps FinishedStamps reads anyway.
struct GpuClock {
    u64 gpu_ns = 0, cpu_ns = 0, taken_ns = 0;
    bool valid = false;
};
GpuClock gpu_clock; ///< under the stream lock
void CalibrateGpuClockLocked() {
    const u64 now = FrameTimeline::Now();
    if (gpu_clock.taken_ns && now - gpu_clock.taken_ns < 500'000'000ull) {
        return;
    }
    gpu_clock.taken_ns = now;
    gpu_clock.valid = false;
#if defined(_WIN32) || defined(__linux__)
    if (!instance->IsCalibratedTimestampsSupported()) {
        return;
    }
#ifdef _WIN32
    constexpr auto domain = vk::TimeDomainEXT::eQueryPerformanceCounter;
    static const long long frequency = [] {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return static_cast<long long>(f.QuadPart);
    }();
#else
    // Linux steady_clock uses CLOCK_MONOTONIC, not MONOTONIC_RAW.
    constexpr auto domain = vk::TimeDomainEXT::eClockMonotonic;
    const auto [result, domains] = instance->GetPhysicalDevice().getCalibrateableTimeDomainsEXT();
    if (result != vk::Result::eSuccess || std::find(domains.begin(), domains.end(), domain) == domains.end()) {
        return;
    }
    constexpr long long frequency = 1'000'000'000;
#endif
    const std::array<vk::CalibratedTimestampInfoEXT, 2> infos = {vk::CalibratedTimestampInfoEXT{.timeDomain = vk::TimeDomainEXT::eDevice},
                                                                 vk::CalibratedTimestampInfoEXT{.timeDomain = domain}};
    std::array<u64, 2> stamps{};
    u64 deviation = 0;
    if (frequency <= 0 ||
        instance->GetDevice().getCalibratedTimestampsEXT(static_cast<u32>(infos.size()), infos.data(), stamps.data(), &deviation) != vk::Result::eSuccess) {
        return;
    }
    gpu_clock.gpu_ns = static_cast<u64>(static_cast<double>(stamps[0]) * stamp_period_ns); // the same conversion as the stamps (FinishedStamps)
    gpu_clock.cpu_ns = static_cast<u64>(static_cast<double>(stamps[1]) * 1e9 / static_cast<double>(frequency));
    gpu_clock.valid = true;
    FrameTimeline::Record(FrameTimeline::GpuClockSync, stamps[0], gpu_clock.cpu_ns, static_cast<u64>(stamp_period_ns * 1000.0));
#endif
}
u64 GpuToCpuNs(u64 gpu_ns) {
    return gpu_clock.cpu_ns + static_cast<u64>(static_cast<s64>(gpu_ns - gpu_clock.gpu_ns));
}
/// GPU pass kinds of the timeline (timeline_report.py PASS_KIND): 0x11 depth only, 0x12 color, 0x13 g-buffer, 0x21 dispatch (the full stamps of TLG_VKB_STAMPS=1);
/// 0x30 a whole submission (lean stamps, the default: begin to end, every kind of work), 0x31 the staging copies submitted in front of a submission.
constexpr u64 GpuKindSubmission = 0x30, GpuKindStaging = 0x31;
void TimelineGpuPass(u64 kind, u64 begin, u64 end, u64 detail) {
    if (end >= begin) {
        FrameTimeline::Record(FrameTimeline::GpuPass, (end - begin) | (kind << 56), GpuToCpuNs(end), detail);
    }
}
/// note 87: GPU passes in debugger mode (Shift+F5 until the freeze). Every command buffer begun then has full stamps (per pass, per dispatch run; about 0.9 ms of
/// GPU a frame, accepted while recording), so the freeze's timeline holds every pass, and this keeps per submission its GPU time, its slowest passes and its
/// dispatch time: the newest RecentSubmissions and the WorstSubmissions slowest since debugger mode started. The freeze writes them (gpu_passes.json).
/// Off debugger mode nothing here runs: the stamps stay lean.
constexpr size_t RecentSubmissions = 600, WorstSubmissions = 16, PassesKept = 8;
struct GpuPass {
    double ms;
    u8 kind;
    u32 width, height, draws, colors, format, flags;
    u64 ps;
};
struct GpuDraw {
    double ms;
    u64 id, vs, ps;
    u32 count, instances;
};
struct GpuSubmission {
    u64 at_ns, value;
    double ms, dispatch_ms;
    u32 passes, dispatch_runs;
    std::vector<GpuPass> top;
    std::vector<GpuDraw> top_draws; ///< note 91: the slowest draws (debugger mode)
};
std::deque<GpuSubmission> gpu_recent;  ///< newest last (under the stamp lock)
std::vector<GpuSubmission> gpu_worst;  ///< slowest first
u64 gpu_noted = 0;
bool gpu_was_debugging = false;
/// note 90: pixel shaders of slow passes waiting for their dump, and the ones already dumped in this recording (under arm_mutex)
std::mutex arm_mutex;
std::vector<u64> armed_ps, dumped_ps;
std::atomic<u32> armed_count{0};
constexpr double SlowPassArmMs = 20.0;

void NoteGpuPassesLocked(const Submitted& s, const std::vector<u64>& ns) {
    const bool on = Core::FrameWalk::DebuggerMode();
    if (on != gpu_was_debugging) {
        gpu_was_debugging = on;
        if (on) {
            gpu_recent.clear(), gpu_worst.clear(), gpu_noted = 0; // a new recording starts empty
            std::scoped_lock arm_lock{arm_mutex};
            armed_ps.clear(), dumped_ps.clear();
            armed_count.store(0, std::memory_order_relaxed);
        }
    }
    if (!on || s.lean || s.count == 0 || s.segments.empty() || s.count > ns.size()) {
        return;
    }
    const u64 first = ns[s.segments.front().stamp], end = ns[s.count - 1];
    if (end < first) {
        return;
    }
    GpuSubmission rec{.at_ns = SteadyNs(), .value = s.value, .ms = static_cast<double>(end - first) / 1e6, .dispatch_ms = 0, .passes = static_cast<u32>(s.passes.size()),
                      .dispatch_runs = 0, .top = {}};
    for (size_t i = 0; i < s.segments.size(); ++i) {
        if (s.segments[i].work == Work::Dispatch) {
            const u64 a = ns[s.segments[i].stamp], b = i + 1 < s.segments.size() ? ns[s.segments[i + 1].stamp] : end;
            if (b >= a) {
                rec.dispatch_ms += static_cast<double>(b - a) / 1e6;
                ++rec.dispatch_runs;
            }
        }
    }
    for (const PassStamp& p : s.passes) {
        if (p.begin < s.count && p.end < s.count && ns[p.end] >= ns[p.begin]) {
            rec.top.push_back({static_cast<double>(ns[p.end] - ns[p.begin]) / 1e6, p.kind, p.width, p.height, p.draws, p.colors, p.format, p.flags, p.ps});
        }
    }
    std::sort(rec.top.begin(), rec.top.end(), [](const GpuPass& a, const GpuPass& b) { return a.ms > b.ms; });
    for (const GpuPass& p : rec.top) { // note 90: arm the slow passes' pixel shaders for a full draw dump
        if (p.ms >= SlowPassArmMs && p.ps != 0) {
            std::scoped_lock arm_lock{arm_mutex};
            if (std::ranges::find(armed_ps, p.ps) == armed_ps.end() && std::ranges::find(dumped_ps, p.ps) == dumped_ps.end()) {
                armed_ps.push_back(p.ps);
                armed_count.fetch_add(1, std::memory_order_relaxed);
                LOG_WARNING(Render_Vulkan, "vkb: debugger mode: pass of {:.1f} ms, pixel shader {:#x} armed: its next draw dumps its images and buffers", p.ms, p.ps);
            }
        }
    }
    for (const DrawStamp& d : s.draws) { // note 91
        if (d.stamp < s.count && d.prev < s.count && ns[d.stamp] >= ns[d.prev]) {
            const double dms = static_cast<double>(ns[d.stamp] - ns[d.prev]) / 1e6;
            rec.top_draws.push_back({dms, d.id, d.vs, d.ps, d.count, d.instances});
            std::scoped_lock cap_lock{capture_mutex};
            if (!capture_rows.empty() || frame_capture.load(std::memory_order_relaxed)) {
                capture_draw_ms[d.id] = dms;
            }
        }
    }
    std::sort(rec.top_draws.begin(), rec.top_draws.end(), [](const GpuDraw& a, const GpuDraw& b) { return a.ms > b.ms; });
    if (rec.top_draws.size() > 16) {
        rec.top_draws.resize(16);
    }
    if (rec.top.size() > PassesKept) {
        rec.top.resize(PassesKept);
    }
    ++gpu_noted;
    if (gpu_worst.size() < WorstSubmissions || rec.ms > gpu_worst.back().ms) {
        gpu_worst.push_back(rec);
        std::sort(gpu_worst.begin(), gpu_worst.end(), [](const GpuSubmission& a, const GpuSubmission& b) { return a.ms > b.ms; });
        if (gpu_worst.size() > WorstSubmissions) {
            gpu_worst.pop_back();
        }
    }
    gpu_recent.push_back(std::move(rec));
    if (gpu_recent.size() > RecentSubmissions) {
        gpu_recent.pop_front();
    }
}

void TimelineSubmissionLocked(const Submitted& s, const std::vector<u64>& ns) {
    if (!gpu_clock.valid || s.count == 0 || s.segments.empty() || s.count > ns.size()) {
        return;
    }
    const u64 first = ns[s.segments.front().stamp];
    const u64 end = ns[s.count - 1];
    if (end < first) {
        return;
    }
    FrameTimeline::Record(FrameTimeline::GpuCommandBuffer, end - first, GpuToCpuNs(end), s.value);
    if (s.lean) {
        TimelineGpuPass(GpuKindSubmission, first, end, s.value);
        return;
    }
    for (const PassStamp& p : s.passes) {
        if (p.begin < s.count && p.end < s.count) {
            TimelineGpuPass(0x11 + p.kind, ns[p.begin], ns[p.end], (p.draws & 0xffffffu) | (u64(p.width & 0xfffffu) << 24) | (u64(p.height) << 44));
        }
    }
    for (size_t i = 0; i < s.segments.size(); ++i) {
        if (s.segments[i].work == Work::Dispatch) {
            TimelineGpuPass(0x21, ns[s.segments[i].stamp], i + 1 < s.segments.size() ? ns[s.segments[i + 1].stamp] : end, 0);
        }
    }
}
} // namespace

void SetFrameCapture(bool on) {
    if (on) {
        std::scoped_lock lock{capture_mutex};
        capture_rows = nlohmann::json::array();
        capture_buffer_index.clear();
        capture_draw_ms.clear();
        capture_buffer_bytes = 0;
        capture_passes.store(0);
    }
    frame_capture.store(on, std::memory_order_relaxed);
}
bool FrameCaptureOn() {
    return frame_capture.load(std::memory_order_relaxed);
}
void CaptureDrawQueued() {
    capture_jobs_left.fetch_add(1, std::memory_order_relaxed);
}
u64 CaptureJobsLeft() {
    return capture_jobs_left.load(std::memory_order_relaxed);
}

u32 NoteCapturedDraw(nlohmann::json row, std::span<const vk::DescriptorBufferInfo> buffers) {
    if (t_rec->capture_pass == ~0u) {
        t_rec->capture_pass = capture_passes.fetch_add(1, std::memory_order_relaxed);
    }
    nlohmann::json files = nlohmann::json::array();
    {
        std::scoped_lock lock{capture_mutex};
        for (const vk::DescriptorBufferInfo& b : buffers) {
            if (!b.buffer || b.range == VK_WHOLE_SIZE || b.range == 0) {
                files.push_back(nullptr);
                continue;
            }
            const auto key = std::make_tuple(static_cast<VkBuffer>(b.buffer), static_cast<u64>(b.offset), static_cast<u64>(b.range));
            auto it = capture_buffer_index.find(key);
            if (it == capture_buffer_index.end()) {
                if (b.range > CaptureBufferMax || capture_buffer_bytes + b.range > CaptureBufferLimit) {
                    files.push_back("skipped (size limit)");
                    continue;
                }
                const u32 index = static_cast<u32>(capture_buffer_index.size());
                it = capture_buffer_index.emplace(key, index).first;
                capture_buffer_bytes += b.range;
                t_rec->capture_buffers.emplace_back(b.buffer, b.offset, b.range, index);
            }
            files.push_back(fmt::format("buffers/b{:05}_{}B.gpu", it->second, b.range));
        }
        row["pass"] = t_rec->capture_pass;
        row["buffer_files"] = std::move(files);
        capture_rows.push_back(std::move(row));
    }
    capture_jobs_left.fetch_sub(1, std::memory_order_relaxed);
    return t_rec->capture_pass;
}

void StampDraw(u64 id, u64 vs, u64 ps, u32 count, u32 instances) {
    if (!t_rec->stamping || t_rec->lean || t_rec->stamp_count + 8 >= MaxStamps) {
        return;
    }
    const u32 prev = t_rec->last_stamp;
    const u32 stamp = StampLocked(t_rec->current);
    if (stamp != ~0u && prev != ~0u) {
        t_rec->draw_stamps.push_back({stamp, prev, id, vs, ps, count, instances});
    }
}

nlohmann::json CaptureReport() {
    std::scoped_lock lock{capture_mutex};
    nlohmann::json rows = capture_rows;
    for (auto& r : rows) {
        if (const auto it = capture_draw_ms.find(r.value("id", 0ull)); it != capture_draw_ms.end()) {
            r["gpu_ms"] = it->second;
        }
    }
    return {{"note", "frame capture (note 91): every draw of one frame, in the order the game made them; pass = the passNNNN_* files (each attachment after that pass, "
                     "full size, raw texels: vkb_dump_png.py); buffer_files = the ranges the draw read as the GPU had them after its pass (buffers/); gpu_ms = the draw's GPU "
                     "time (from the stamp before it in its command buffer); images = the draw's image views (handles)"},
            {"passes", capture_passes.load()}, {"buffers_written", capture_buffer_index.size()}, {"buffer_mb", static_cast<double>(capture_buffer_bytes) / (1 << 20)},
            {"draws", rows}};
}

bool TakeSlowPsArm(u64 ps_hash) {
    if (armed_count.load(std::memory_order_relaxed) == 0) {
        return false;
    }
    std::scoped_lock lock{arm_mutex};
    const auto it = std::ranges::find(armed_ps, ps_hash);
    if (it == armed_ps.end()) {
        return false;
    }
    armed_ps.erase(it);
    armed_count.fetch_sub(1, std::memory_order_relaxed);
    dumped_ps.push_back(ps_hash);
    return true;
}

nlohmann::json GpuPassReport() {
    std::scoped_lock lock{stamp_mutex};
    const u64 now = SteadyNs();
    const auto one = [&](const GpuSubmission& r) {
        nlohmann::json passes = nlohmann::json::array();
        for (const GpuPass& p : r.top) {
            passes.push_back({{"ms", p.ms}, {"kind", p.kind == 0 ? "depth" : p.kind == 1 ? "color" : "gbuffer"}, {"size", fmt::format("{}x{}", p.width, p.height)},
                              {"draws", p.draws}, {"colors", p.colors}, {"format", p.format}, {"flags", p.flags}, {"ps", fmt::format("{:016x}", p.ps)}});
        }
        nlohmann::json draws = nlohmann::json::array();
        for (const GpuDraw& d : r.top_draws) {
            draws.push_back({{"ms", d.ms}, {"draw_id", d.id}, {"vs", fmt::format("{:016x}", d.vs)}, {"ps", fmt::format("{:016x}", d.ps)}, {"count", d.count},
                             {"instances", d.instances}});
        }
        return nlohmann::json{{"seconds_before_the_report", static_cast<double>(now - r.at_ns) / 1e9}, {"timeline_value", r.value}, {"gpu_ms", r.ms}, {"passes", r.passes},
                              {"dispatch_ms", r.dispatch_ms}, {"dispatch_runs", r.dispatch_runs}, {"slowest_passes", passes}, {"slowest_draws", draws}};
    };
    nlohmann::json worst = nlohmann::json::array(), recent = nlohmann::json::array();
    for (const GpuSubmission& r : gpu_worst) {
        worst.push_back(one(r));
    }
    for (const GpuSubmission& r : gpu_recent) {
        recent.push_back(one(r));
    }
    return {{"note", "debugger mode (Shift+F5 .. freeze): every submission of the frame stream with full GPU stamps; worst = the slowest since debugger mode started, "
                     "recent = the newest (oldest first). Per submission its GPU ms, dispatch time and its slowest passes (kind, size, draws, ps = pixel shader hash; "
                     "flags: 1 depth, 2 stencil, 4 depth test, 8 stencil test, 16 depth bounds, 32 depth write). The timeline of the freeze has every pass as well."},
            {"submissions_noted", gpu_noted}, {"worst", worst}, {"recent", recent}};
}

std::vector<Stamps> FinishedStamps() {
    std::scoped_lock lock{mutex};
    std::vector<Stamps> out;
    if (instance == nullptr) {
        return out;
    }
    const u64 done = instance->GetDevice().getSemaphoreCounterValue(timeline).value;
    const bool capture = FrameTimeline::capture_active.load(std::memory_order_relaxed);
    if (capture || Head::Timing() || Core::QueryTrace::On() || Core::Vkb::CoordTrace::Armed() || Core::Vkb::GpuCosts::Level() != 0) { // (COORD-1212 trace: calibrated GPU stamps)
        CalibrateGpuClockLocked();
    }
    std::unique_lock stage_lock{stage_mutex};
    while (!stage_stamped.empty() && stage_stamped.front().value <= done) {
        std::array<u64, 2> t{};
        if (instance->GetDevice().getQueryPoolResults(stage_stamp_pool, stage_stamped.front().index, 2, sizeof(t), t.data(), sizeof(u64), vk::QueryResultFlagBits::e64) ==
                vk::Result::eSuccess &&
            t[1] >= t[0]) {
            stage_gpu_ns_total += static_cast<u64>(static_cast<double>(t[1] - t[0]) * stamp_period_ns);
            ++stage_gpu_timed;
            if (Head::Timing() && gpu_clock.valid)
                Head::Mark(stage_stamped.front().value,[&](auto& p){
                    p.stage0=GpuToCpuNs(static_cast<u64>(static_cast<double>(t[0])*stamp_period_ns));
                    p.stage1=GpuToCpuNs(static_cast<u64>(static_cast<double>(t[1])*stamp_period_ns));
                });
            if (capture && gpu_clock.valid) {
                TimelineGpuPass(GpuKindStaging, static_cast<u64>(static_cast<double>(t[0]) * stamp_period_ns), static_cast<u64>(static_cast<double>(t[1]) * stamp_period_ns),
                                stage_stamped.front().value);
            }
        }
        stage_stamped.pop_front();
    }
    stage_lock.unlock();
    std::scoped_lock stamp_lock{stamp_mutex};
    while (!stamped.empty() && stamped.front().value <= done) {
        const Submitted& s = stamped.front();
        Stamps& r = out.emplace_back();
        r.generation = s.generation;
        r.ns.resize(s.count);
        (void)instance->GetDevice().getQueryPoolResults(stamp_pools[s.pool], 0, s.count, r.ns.size() * sizeof(u64), r.ns.data(), sizeof(u64), vk::QueryResultFlagBits::e64);
        for (u64& t : r.ns) {
            t = static_cast<u64>(static_cast<double>(t) * stamp_period_ns);
        }
        if (Head::Timing() && r.ns.size()>=2 && gpu_clock.valid)
            Head::Mark(s.value,[&](auto& p){
                p.gpu0=GpuToCpuNs(r.ns.front());
                p.gpu1=GpuToCpuNs(r.ns.back());
            });
        if (Core::Vkb::CoordTrace::Armed() && !r.ns.empty() && gpu_clock.valid) { // COORD-1212 trace: the submission's GPU interval
            Core::Vkb::CoordTrace::Ev(Core::Vkb::CoordTrace::Gpu, 0, s.value, GpuToCpuNs(r.ns.front()), GpuToCpuNs(r.ns.back()));
        }
        if (Core::QueryTrace::On() && !r.ns.empty()) { // query round trip trace: this submission's GPU begin (its first work, after its leading barrier) and end
            Core::QueryTrace::NoteGpuSubmission(s.value, gpu_clock.valid ? GpuToCpuNs(r.ns.front()) : 0, gpu_clock.valid ? GpuToCpuNs(r.ns.back()) : 0);
        }
        if (capture) {
            TimelineSubmissionLocked(s, r.ns);
        }
        if (s.cost_level != 0 && gpu_clock.valid) [[unlikely]] {
            std::vector<u64> at(r.ns.size());
            std::ranges::transform(r.ns, at.begin(), GpuToCpuNs);
            Core::Vkb::GpuCosts::Done(s.value, s.cost_level, at, s.costs);
        }
        NoteGpuPassesLocked(s, r.ns);
        static const bool dump = [] { const char* e = std::getenv("TLG_VKB_PASS_DUMP"); return e != nullptr && e[0] == '1'; }();
        static u64 dump_seen = 0;
        static u32 dump_left = 6; // the submissions of about one frame, after 9,000 timed ones (gameplay)
        static FILE* dump_file = nullptr;
        if (dump && ++dump_seen > 9000 && dump_left != 0) {
            if (dump_file == nullptr) {
                dump_file = std::fopen((Common::FS::GetUserPath(Common::FS::PathType::LogDir) / "vkb_pass_dump.txt").string().c_str(), "w");
            }
            if (dump_file != nullptr) {
                std::fprintf(dump_file, "submission (timeline value %llu): %zu passes\n", static_cast<unsigned long long>(s.value), s.passes.size());
                for (const PassStamp& p : s.passes) {
                    const double ms = p.begin < s.count && p.end < s.count && r.ns[p.end] >= r.ns[p.begin] ? static_cast<double>(r.ns[p.end] - r.ns[p.begin]) / 1e6 : -1.0;
                    std::array<u64, 3> st{};
                    if (p.stat != ~0u && stat_pools[s.pool]) {
                        (void)instance->GetDevice().getQueryPoolResults(stat_pools[s.pool], p.stat, 1, sizeof(st), st.data(), sizeof(st), vk::QueryResultFlagBits::e64);
                    }
                    std::fprintf(dump_file, "    counts: vs %llu  prims %llu  fs %llu\n", static_cast<unsigned long long>(st[0]), static_cast<unsigned long long>(st[1]),
                                 static_cast<unsigned long long>(st[2]));
                    std::fprintf(dump_file, "  %-7s %4ux%-4u colors %u fmt %3u  %7.3f ms  draws %4u  flags%s%s%s%s%s%s  ps %016llx  vp %.0f,%.0f %.0fx%.0f  sc %d,%d %ux%u\n", p.kind == 0 ? "depth" : p.kind == 1 ? "color" : "gbuffer",
                                 p.width, p.height, p.colors, p.format, ms, p.draws, (p.flags & 1) ? " D" : "", (p.flags & 2) ? " S" : "", (p.flags & 4) ? " dtest" : "",
                                 (p.flags & 8) ? " stest" : "", (p.flags & 16) ? " dbounds" : "", (p.flags & 32) ? " dwrite" : "", static_cast<unsigned long long>(p.ps),
                                 p.viewport.x, p.viewport.y, p.viewport.width, p.viewport.height, p.scissor.offset.x, p.scissor.offset.y, p.scissor.extent.width,
                                 p.scissor.extent.height);
                }
                if (--dump_left == 0) {
                    std::fclose(dump_file);
                    dump_file = nullptr;
                }
            }
        }
        for (const PassStamp& p : s.passes) {
            if (p.begin < s.count && p.end < s.count && r.ns[p.end] >= r.ns[p.begin]) {
                PassTotal& t = pass_totals[PassKey{p.kind, p.width, p.height}];
                t.ns += r.ns[p.end] - r.ns[p.begin];
                ++t.passes;
                t.draws += p.draws;
                std::array<u64, 3> st{};
                if (p.stat != ~0u && stat_pools[s.pool] &&
                    instance->GetDevice().getQueryPoolResults(stat_pools[s.pool], p.stat, 1, sizeof(st), st.data(), sizeof(st), vk::QueryResultFlagBits::e64) == vk::Result::eSuccess) {
                    t.vs += st[0], t.prims += st[1], t.fs += st[2];
                    ++t.counted;
                }
            }
        }
        if (!s.segments.empty() && s.count != 0) {
            // GPU time per kind of work: from each kind change to the next (the last to the stamp at the submit)
            const u64 end = r.ns[s.count - 1];
            const u64 first = r.ns[s.segments.front().stamp];
            for (size_t i = 0; i < s.segments.size(); ++i) {
                const u64 a = r.ns[s.segments[i].stamp];
                const u64 b = i + 1 < s.segments.size() ? r.ns[s.segments[i + 1].stamp] : end;
                if (b >= a) {
                    work_ns[static_cast<u32>(s.segments[i].work)] += b - a;
                    work_window_ns[static_cast<u32>(s.segments[i].work)] += b - a;
                }
            }
            if (work_window_first_ns == 0 || first < work_window_first_ns) {
                work_window_first_ns = first;
            }
            work_window_last_ns = std::max(work_window_last_ns, end);
            if (end >= first) {
                work_total_ns += end - first;
                work_window_total_ns += end - first;
                work_window_max_ns = std::max(work_window_max_ns, end - first);
            }
            ++work_submits;
            if (++work_window_submits == WorkWindow) {
                work_last_window_ns = work_window_ns;
                work_last_window_total_ns = work_window_total_ns;
                work_last_window_max_ns = work_window_max_ns;
                work_last_window_span_ns = work_window_last_ns > work_window_first_ns ? work_window_last_ns - work_window_first_ns : 0;
                work_window_first_ns = work_window_last_ns = 0;
                work_window_ns = {};
                work_window_total_ns = work_window_max_ns = work_window_submits = 0;
            }
        }
        pool_busy[s.pool] = false;
        stamped.pop_front();
    }
    return out;
}

namespace {
/// Issue 74: stats.json `stream.release_at_submit`
nlohmann::json LaneReport() { // exp-shadow-scene: the query lane
    nlohmann::json undeclared = nlohmann::json::object();
    for (u32 k = 0; k < WorkKinds; ++k) {
        if (const u64 n = c_lane_undeclared[k].load(); n != 0) {
            undeclared[WorkNames[k]] = n;
        }
    }
    static constexpr const char* states[] = {"untested", "testing", "passed", "failed"};
    nlohmann::json clashes;
    {
        std::scoped_lock lock{undeclared_names_mutex};
        clashes["undeclared_by_type"] = undeclared_names;
    }
    {
        static constexpr const char* kinds[] = {"none", "undeclared", "new_place", "frame_writes", "lane_writes", "both_write"};
        std::scoped_lock lock{lane_clash_mutex};
        for (size_t k = 0; k < lane_clash_kinds.size(); ++k) clashes["kinds"][kinds[k]] = lane_clash_kinds[k];
        clashes["count"] = lane_clash_n, clashes["units_waited_through"] = lane_clash_ahead, clashes["units_passed"] = lane_clash_passed;
        clashes["last"] = nlohmann::json::array();
        for (u64 i = lane_clash_n > lane_clashes.size() ? lane_clash_n - lane_clashes.size() : 0; i < lane_clash_n; ++i) {
            const LaneClash& c = lane_clashes[i % lane_clashes.size()];
            clashes["last"].push_back({c.unit, c.waits_for, c.done, kinds[static_cast<size_t>(c.at.kind)], c.at.lane.place, c.at.frame.begin, c.at.frame.end, c.at.lane.begin, c.at.lane.end});
        }
    }
    return {{"async", {{"queue", async_started}, {"on", AsyncOn()}, {"units", c_async_units.load()}, {"waited_for_the_picture", c_async_waits.load()}, {"free", c_async_free.load()}, {"the_picture_waited", c_async_joins.load()},
                       {"undescribed", c_async_unknown.load()}, {"refused_kind_query_number_layout_work_graph", {c_async_refused[0].load(), c_async_refused[1].load(), c_async_refused[2].load(), c_async_refused[3].load(), c_async_refused[4].load(), c_async_refused[5].load()}},
                       {"places", lane_watch.Places()}, {"full", lane_watch.Full()}}}, {"dedicated", dedicated_lane}, {"sent_first", c_lane_first.load()}, {"clashes", clashes}, {"frame_seals",lane_seals.load()}, {"queue_made", lane_started}, {"gate", states[static_cast<size_t>(lane_gate.Now())]}, {"asked_for", Core::TestDelay::QueryLane()}, {"takes_the_games_queries", LaneMayTake(LaneQueue)},
            {"units", c_lane_units.load()}, {"units_of_the_game", c_lane_game_units.load()},
            {"waited_for", {{"nothing_running", c_lane_waits[0].load()}, {"a_conflict", c_lane_waits[1].load()}, {"work_not_described", c_lane_waits[2].load()}, {"an_upload_batch", c_lane_behind_upload.load()}}},
            {"frame_waited_for_it", c_lane_joins.load()}, {"frame_found_it_done", c_lane_joins_free.load()}, {"with_an_image", c_lane_images.load()},
            {"refused", {{"route", c_lane_refused[0].load()}, {"empty", c_lane_refused[1].load()}, {"query_open", c_lane_refused[2].load()}, {"waits_for_a_label", c_lane_refused[3].load()},
                         {"job_of_another_queue", c_lane_refused[4].load()}, {"work_kind", c_lane_refused[5].load()}, {"recorded_elsewhere", c_lane_refused[6].load()},
                         {"reads_the_value", c_lane_refused[7].load()}, {"occlusion_query", c_lane_refused[8].load()}, {"layout_change", c_lane_refused[9].load()}}},
            {"undeclared_jobs", undeclared}, {"watched", lane_watch.Places()}, {"watch_full", lane_watch.Full()}};
}
nlohmann::json ReleaseReport() {
    static constexpr std::array<const char*, static_cast<u32>(Work::Count) + 1> kinds{"draw", "dispatch", "copy", "clear", "other", "upload", "copy_buffer", "copy_gds",
                                                                                     "fill", "upload_initial", "upload_cpu_written", "query"};
    nlohmann::json untagged = nlohmann::json::object();
    for (u32 i = 0; i < kinds.size(); ++i) {
        if (const u64 n = c_untagged[i].load(); n != 0) {
            untagged[kinds[i]] = n;
        }
    }
    nlohmann::json by_queue = nlohmann::json::object();
    for (u32 q = 0; q < c_held_by_queue.size(); ++q) {
        if (const u64 n = c_held_by_queue[q].load(); n != 0) {
            by_queue[q == 0 ? std::string{"graphics"} : fmt::format("compute_{}", q)] = n;
        }
    }
    return {{"on", ReleaseAtSubmitOn()},
            {"what", "a job of a game queue goes to the GPU only after the game's submit of that queue (TLG_VKB_RELEASE_AT_SUBMIT, =0 off)"},
            {"held", c_held.load()},
            {"held_by_queue", std::move(by_queue)},
            {"released_at_its_submit", c_released.load()},
            {"most_held_at_once", c_held_most.load()},
            {"held_jobs_left_at_compute_submits", c_held_at_compute_cut.load()},
            {"held_jobs_left_at_graphics_submits", c_held_at_graphics_cut.load()},
            {"held_jobs_left_at_splits", c_held_at_split.load()},
            {"released_early", c_released_early.load()},
            {"transfer_plan", {{"mode",static_cast<unsigned>(CoordTrace::UploadMode())},
                               {"owned",upload_seen.load()},{"ready",upload_ready.load()},
                               {"sent",upload_sent.load()},{"bytes",upload_bytes.load()},
                               {"refused",upload_refused.load()},
                               {"completed",CoordTrace::UploadMode()!=CoordTrace::PacketMode::Off &&
                                            Ready() && timeline ? CompletedValue() : 0}}},
            {"first_batch",Head::Report()},
            {"frame_seal",{{"mode",static_cast<u8>(Seal::Setting())},{"ahead_jobs",seal_ahead_jobs.load()},{"ahead_frames",seal_ahead_frames.load()},{"offered",seal_offers.load()},
                {"sent",seal_stops[0].load()},{"gate",seal_stops[1].load()},{"previous",seal_stops[2].load()},{"engine",seal_stops[3].load()},
                {"label",seal_stops[4].load()},{"query",seal_stops[5].load()},{"shape",seal_stops[6].load()},
                {"missing",seal_stops[7].load()},{"injected",seal_stops[8].load()},{"checked",seal_stops[9].load()},
                {"jobs",seal_released.load()},{"ack",seal_matched.load()},{"after",seal_after.load()},
                {"failed",seal_failed.load()},{"same",sample_same.load()},{"changed",sample_changed.load()}}},
            {"m5", {{"mode", static_cast<u8>(ScheduleMode())}, {"plans",plans.load()}, {"selected",selected.load()},
                    {"draw_graph",CoordTrace::DrawGraph()}, {"draw_admitted",draw_admitted.load()}, {"draw_external",draw_external.load()},
                    {"compared",compared.load()}, {"differences",differences.load()}, {"fallback",fallback.load()}, {"fallback_cuts",fallback_cuts.load()}, {"packets",packets.load()}}},
            {"cross_queue", {{"what", "the game's GPU waits between its queues (a queue's work behind a wait for a held signal stays held)"},
                             {"signals_held", c_signals_held.load()},
                             {"waits_held", c_waits_held.load()},
                             {"times_a_queue_stopped_at_a_wait", c_wait_blocks.load()},
                             {"submits_done_later", c_done_later.load()},
                             {"waits_made_before_their_held_signal", c_wait_before_signal.load()},
                             {"flips_with_device_work_still_waiting", c_flip_graphics_waiting.load()},
                             {"most_submits_waiting_at_once", c_done_later_most_jobs.load()}}},
            {"untagged", std::move(untagged)},
            {"unknown_queue", c_unknown_queue.load()},
            {"submits_of_no_queue", c_submit_no_queue.load()}};
}
} // namespace

nlohmann::json Report() {
    nlohmann::json work = nlohmann::json::object();
    {
        std::scoped_lock lock{mutex};
        nlohmann::json all = nlohmann::json::object(), last = nlohmann::json::object();
        for (u32 k = 0; k < WorkKinds; ++k) {
            all[WorkNames[k]] = work_submits ? static_cast<double>(work_ns[k]) / 1e6 / static_cast<double>(work_submits) : 0.0;
            last[WorkNames[k]] = static_cast<double>(work_last_window_ns[k]) / 1e6 / static_cast<double>(WorkWindow);
        }
        double all_copies = 0, all_uploads = 0, last_copies = 0, last_uploads = 0;
        nlohmann::json bytes = nlohmann::json::object();
        for (u32 k = 0; k < WorkKinds; ++k) {
            const Work w = static_cast<Work>(k);
            if (IsCopyKind(w)) {
                all_copies += all[WorkNames[k]].get<double>(), last_copies += last[WorkNames[k]].get<double>();
            } else if (IsUploadKind(w)) {
                all_uploads += all[WorkNames[k]].get<double>(), last_uploads += last[WorkNames[k]].get<double>();
            }
            if (work_jobs[k].load() != 0) {
                bytes[WorkNames[k]] = {{"jobs", work_jobs[k].load()}, {"mb", work_bytes[k].load() >> 20}};
            }
        }
        all["copies"] = all_copies, all["uploads"] = all_uploads, last["copies"] = last_copies, last["uploads"] = last_uploads; // the sums (older scripts read these)
        work["bytes_by_kind"] = bytes;
        all["total"] = work_submits ? static_cast<double>(work_total_ns) / 1e6 / static_cast<double>(work_submits) : 0.0;
        last["total"] = static_cast<double>(work_last_window_total_ns) / 1e6 / static_cast<double>(WorkWindow);
        last["worst_submission"] = static_cast<double>(work_last_window_max_ns) / 1e6;
        last["gpu_busy_pct_of_the_window"] = work_last_window_span_ns ? 100.0 * static_cast<double>(work_last_window_total_ns) / static_cast<double>(work_last_window_span_ns) : 0.0;
        last["window_ms"] = static_cast<double>(work_last_window_span_ns) / 1e6;
        work["note"] = "GPU ms per timed submission of the frame stream, by kind of work (timestamps where the kind changes); last_window: the newest 500 finished submissions";
        work["stamps"] = StampsForcedFull() ? "full (TLG_VKB_STAMPS=1)" : Core::FrameWalk::DebuggerMode() ? "full (debugger mode)" : "lean: the total and busy share are right; the whole submission counts as its first kind (TLG_VKB_STAMPS=1 or debugger mode for the split by kind)";
        work["timed_submissions"] = work_submits, work["whole_run"] = all, work["last_window"] = last;
    }
    nlohmann::json pass_trace = PassTraceOn() ? TraceReport() : nlohmann::json{};
    return {{"pass_trace", std::move(pass_trace)}, {"occlusion", {{"begun", c_q_begun.load()}, {"ended", c_q_ended.load()}, {"seen", c_q_seen.load()}, {"hidden", c_q_hidden.load()},
                           {"first_answers_visible", c_q_first.load()}, {"nested_ignored", c_q_nested.load()}, {"dropped_unanswered", c_q_dropped.load()},
                           {"ended_by_a_submit", c_q_cut_by_submit.load()}, {"end_without_begin", c_q_unmatched_end.load()},
                           {"carried_across_a_submit", c_q_carried.load()}, {"chained_answers", c_q_chained_answers.load()},
                           {"carry_by_submit", {{"other", c_q_carried_by[0].load()}, {"graphics", c_q_carried_by[1].load()}, {"async_compute", c_q_carried_by[2].load()}}}}},
            {"copies_in_front_of_a_job", {{"copies", c_copies_first.load()}, {"mb", c_copies_first_mb.load() >> 20}, {"recorded_in_a_run", c_copies_first_in_run.load()}, {"as_a_job_of_their_own", c_copies_first_own_job.load()}}},
            {"staging", {{"on", StageOn()}, {"copies", c_staged.load()}, {"mb_copied", c_staged_bytes.load() >> 20}, {"reused_in_a_submission", c_stage_reused.load()}, {"merge", StageMergeOn()}, {"reads_inside_a_staged_region", c_stage_covered.load()},
                          {"copies_that_took_in_overlapping_regions", c_stage_merged.load()}, {"unions_over_the_size_limit", c_stage_merge_too_big.load()}, {"copies_from_the_frame_ring", c_stage_ring.load()},
                         {"mb_from_the_frame_ring", c_stage_ring_bytes.load() >> 20},
                         {"left_in_place_gpu_written", c_stage_written.load()}, {"left_in_place_too_big", c_stage_too_big.load()}, {"waits_for_the_ring", c_stage_waits.load()}}},
            {"recorder", {{"on", RecorderOn()}, {"jobs", c_jobs.load()},
                          {"time_ms_total", [] {
                               static constexpr const char* names[] = {"draw", "dispatch", "copy", "clear", "other", "upload", "copy_buffer", "copy_gds", "fill", "upload_initial", "upload_cpu_written", "submit"};
                               nlohmann::json t = nlohmann::json::object();
                               for (u32 i = 0; i <= static_cast<u32>(Work::Count); ++i) {
                                   t[names[i]] = {c_rec_run_ns[i].load() / 1000000, c_rec_run_n[i].load()};
                               }
                               t["asleep"] = {c_rec_sleep_ns.load() / 1000000, c_rec_sleeps.load()};
                               t["spin_hits"] = c_rec_spin_hits.load();
                               t["enqueue_on_producers"] = c_enqueue_ns.load() / 1000000;
                               return t;
                           }()}, {"most_queued", c_jobs_most.load()}, {"producer_waits_queue_full", c_job_waits_full.load()},
                          {"overlap_census", OverlapCensus::On() ? OverlapCensus::Report() : nlohmann::json{}}, {"hoisted_uploads", {{"on", HoistOn()}, {"hoisted", c_hoisted.load()}, {"mb", c_hoisted_bytes.load() >> 20}, {"in_place", c_hoist_in_place.load()}}}, {"drains", c_drains.load()}, {"splices", c_splices.load()}, {"splice_jobs", c_splice_jobs.load()}, {"splice_waits", c_splice_waits.load()}, {"splice_wait_us", c_splice_wait_us.load()}, {"ahead", {{"on", Core::TestDelay::SpliceAhead()}, {"splices", c_ahead_splices.load()}, {"no_runner", c_ahead_no_runner.load()}, {"query_open", c_ahead_query_open.load()}, {"held_work", c_ahead_held_work.load()}, {"held_jobs", c_ahead_held_jobs.load()}, {"held_us", c_ahead_held_us.load()}, {"runner_wait_us", c_ahead_runner_wait_us.load()}, {"jobs", c_ahead_jobs.load()}, {"unlocked", c_ahead_unlocked.load()}}}, {"splice_wait_us_by_label", [] { nlohmann::json j = nlohmann::json::array(); for (u32 i = 0; i < 16; ++i) { j.push_back({c_splice_by[i].load(), c_splice_wait_us_by[i].load()}); } return j; }()}, {"split_submits", c_splits.load()}, {"record_ahead", {{"level", Core::TestDelay::RecordAhead()}, {"command_buffers", c_ahead_units.load()}, {"recorded_at_the_release", c_ahead_later.load()}}}, {"release_cuts", {{"first", Core::TestDelay::ReleaseCut()}, {"cuts", c_release_cuts.load()}}},
                          {"release_at_submit", ReleaseReport()},
                          {"query_lane", LaneReport()},
                          {"in_turn", {{"asked", c_turns_asked.load()}, {"done", c_turns_done.load()}, {"at_once", c_turns_at_once.load()}, {"us", c_turns_us.load()},
                                       {"readers_that_waited", c_turns_waited.load()}, {"waited_us", c_turns_waited_us.load()}}},
                          {"r4a_recorders_submissions_jobs_transition_jobs_worker_waits_batches", {Recorders(), c_r4a_submissions.load(), c_r4a_jobs.load(), c_r4a_transition_jobs.load(), c_r4a_worker_waits.load(), c_r4a_batches.load()}},
                          {"stage_own_overlap", c_stage_own_overlap.load()},
                          {"drain_wait_ms_mean", c_drains.load() ? static_cast<double>(c_drain_us.load()) / 1e3 / static_cast<double>(c_drains.load()) : 0.0}}},
            {"gpu_ms_by_work", work},
            {"gpu_by_pass", [] {
                 std::scoped_lock lock{mutex};
                 nlohmann::json out = nlohmann::json::array();
                 for (const auto& [k, t] : pass_totals) {
                     out.push_back({{"kind", k.kind == 0 ? "depth" : k.kind == 1 ? "color" : "gbuffer"}, {"width", k.width}, {"height", k.height}, {"ms_total", static_cast<double>(t.ns) / 1e6},
                                    {"passes", t.passes}, {"draws", t.draws}, {"counted", t.counted}, {"vs", t.vs}, {"prims", t.prims}, {"fs", t.fs}});
                 }
                 return out;
             }()},
            {"staging_gpu", {{"note", "the staging command buffer's GPU time (after its barrier): not part of gpu_ms_by_work"},
                             {"ms_total", static_cast<double>(stage_gpu_ns_total) / 1e6}, {"timed_submissions", stage_gpu_timed}}},
            {"test_tick_copies", c_tick_copies.load()},
            {"barrier_causes", [] {
                 nlohmann::json j = nlohmann::json::object();
                 const char* kinds[6] = {"draw", "dispatch", "copy", "clear", "other", "none"};
                 const char* hows[3] = {"read_after_write", "write_after_write", "write_after_read"};
                 const char* whats[4] = {"gds", "null_buffer", "buffer", "image"};
                 for (u32 k = 0; k < 6; ++k)
                     for (u32 h = 0; h < 3; ++h)
                         for (u32 w = 0; w < 4; ++w)
                             if (const u64 n = c_hazard_cause[k][h][w].load(); n != 0) {
                                 j[std::string(kinds[k]) + "." + hows[h] + "." + whats[w]] = n;
                             }
                 return j;
             }()},
            {"barriers_by_shader", [] {
                 nlohmann::json j = nlohmann::json::array();
                 if (!BarrierByShaderOn()) {
                     return j;
                 }
                 std::scoped_lock lock{bbs_mutex};
                 for (const auto& [tag, s] : bbs) {
                     j.push_back({{"shader", fmt::format("{:#x}", tag)}, {"checked", s.checked}, {"barriers", s.barriers}, {"raw", s.how[0]}, {"waw", s.how[1]}, {"war", s.how[2]}});
                 }
                 return j;
             }()},
            {"barriers_by_what_they_waited_for", [] {
                 nlohmann::json j = nlohmann::json::object();
                 for (u32 k = 1; k < 8; ++k) {
                     j[std::string((k & 1) ? "graphics" : "") + ((k & 2) ? "+compute" : "") + ((k & 4) ? "+transfer" : "")] = c_barrier_src[k].load();
                 }
                 return j;
             }()},
            {"barriers", {{"legacy_rule", LegacyBarriers()}, {"full_barriers", FullBarriers()}, {"commands_checked", c_hazard_checks.load()}, {"barriers_for_a_hazard", c_hazard_barriers.load()}, {"of_them_for_compute_only", c_narrow_barriers.load()}, {"lantern_waits_skipped_overlap_unknown", {c_quiet_skipped.load(), c_quiet_overlap.load(), c_quiet_unknown.load()}},
                          {"barriers_at_command_buffer_begin", c_begin_barriers.load()}}},
            {"submits", c_submits.load()},
            {"submits_with_nothing_recorded", c_empty_submits.load()},
            {"render_passes", c_passes.load()},
            {"pass_ends", [] {
                 static const char* names[] = {"break", "barrier", "other_depth", "other_size", "other_colors", "submit", "transition", "job_draw", "job_dispatch", "job_copy",
                                               "job_clear", "job_other", "job_upload", "job_copy_buffer", "job_copy_gds", "job_fill", "job_upload_initial", "job_upload_unmap", "job_none"};
                 nlohmann::json j, shadow;
                 for (u32 k = 0; k < EndWhy::Count; ++k) {
                     if (const u64 v = c_pass_ends[k][0].load()) {
                         j[names[k]] = v;
                     }
                     if (const u64 v = c_pass_ends[k][1].load()) {
                         shadow[names[k]] = v;
                     }
                 }
                 return nlohmann::json{{"all", j}, {"shadow_2048_depth_only", shadow}};
             }()},
            {"waits", c_waits.load()},
            {"longest_wait_ms", c_wait_ms_max.load()},
            {"wait_ms_mean", c_waits.load() ? static_cast<double>(c_wait_us_total.load()) / 1e3 / static_cast<double>(c_waits.load()) : 0.0},
            {"host_ring_mb_used", c_ring_bytes.load() >> 20},
            {"host_ring_wraps", c_ring_wraps.load()},
            {"host_ring_overruns", c_ring_overrun.load()},
            {"sched_cost_d25", {{"publish_n", c_publish_n.load()}, {"publish_mean_ns", c_publish_n.load() != 0 ? c_publish_ns.load() / c_publish_n.load() : 0}, {"fp_calls_est", c_fp_calls.load()}, {"fp_uses_est", c_fp_uses.load()},
                                {"fp_call_mean_ns", c_fp_sampled.load() != 0 ? c_fp_sampled_ns.load() / c_fp_sampled.load() : 0}, {"steps", c_sched_step_n.load()}, {"step_mean_ns", c_sched_step_n.load() != 0 ? c_sched_step_ns.load() / c_sched_step_n.load() : 0},
                                {"declares", c_declare_n.load()}, {"declare_mean_ns", c_declare_n.load() != 0 ? c_declare_ns.load() / c_declare_n.load() : 0}}},
            {"host_ring_d24", {{"sections_skipped_still_needed", c_ring_skips.load()}, {"waits_for_a_queued_value", c_ring_value_waits.load()},
                               {"ring_held_whole_waits", c_ring_full_waits.load()}, {"forced_overwrites_must_be_0", c_ring_forced.load()},
                               {"owners_dropped_unrecorded", c_ring_pins_released.load()}, {"chunk_pins_retaken", c_ring_pins_retaken.load()},
                               {"sections_pinned_now", [] {
                                    u32 n = 0;
                                    for (const auto& u : ring_unsub) {
                                        n += u.load(std::memory_order_relaxed) != 0;
                                    }
                                    return n;
                                }()}}}};
}

std::vector<Use> DeclareIf(std::initializer_list<Use> uses) {
    return Core::Vkb::Coord::DeclareOn() ? std::vector<Use>(uses) : std::vector<Use>{};
}
bool Job::Publish(UseSink& sink) const {
    if (declared == nullptr) {
        return false;
    }
    for (size_t i = 0; i < declared->size(); ++i) {
        Use u = (*declared)[i];
        u.image = u.image || (declared_image != nullptr && i < declared_image->size() && (*declared_image)[i]);
        sink.Add(u);
    }
    return true;
}
nlohmann::json PublicationReport() {
    nlohmann::json by = nlohmann::json::object();
    static constexpr const char* names[] = {"draw", "dispatch", "copy", "clear", "other", "upload", "copy_buffer", "copy_gds", "fill", "upload_initial",
                                            "upload_cpu_written"};
    for (size_t i = 0; i < c_unpublished_jobs.size() && i < std::size(names); ++i) {
        if (const u64 n = c_unpublished_jobs[i].load(); n != 0) {
            by[names[i]] = n;
        }
    }
    return {{"published_jobs", c_published_jobs.load()}, {"unpublished_by_kind", by}};
}
// ---------------------------------------------------------------------------------------------------- COORD-1212-bazzite: interface self-test (/coord_selftest)
// Synthetic jobs through the real path (held on unused game queues 57..60, recorded by the lanes, released by a game-style submit on the resolver, sent by
// the owner), each doing real GPU work into a buffer of its own whose bytes the CPU checks afterwards:
//   partial  C4: 48 slow jobs released while the lane still records them (needs prerecord=1, split_submit=1): values split, bytes right
//   ahead    C5a: a slow predecessor and an independent successor with published footprints (needs sched=2): the successor goes ahead; bytes right
//   conflict C5a control: the same with overlapping writes: must be held; the later write must win (stream order kept)
//   compute  C5b: a game compute queue's fill routed to the compute queue, then a graphics copy of its result (needs compute_route=1 and the queue): routed,
//            joined, bytes right
namespace {
bool MakeTestBuffer(u64 size, bool host, OwnedBuffer& out) {
    return MakeBuffer(size, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, host, out);
}
void DropTestBuffer(OwnedBuffer& b) {
    if (b.buffer) {
        Core::Vkb::Coord::Retire(reinterpret_cast<u64>(b.buffer));
        vmaDestroyBuffer(instance->GetAllocator(), b.buffer, b.allocation);
        b = {};
    }
}
template <class F>
void TestJob(Work work, u32 weight, std::vector<Use> declared, F&& f) {
    auto job = std::make_unique<FnJob<std::decay_t<F>>>(std::decay_t<F>(std::forward<F>(f)));
    job->work = work;
    job->weight = weight;
    if (!declared.empty()) {
        job->declared = std::make_unique<std::vector<Use>>(std::move(declared));
    }
    Enqueue(std::move(job));
}
/// The game-style submits of `queues` (in order) on the resolver, as the engine makes them; their done values (0: timed out)
std::vector<u64> TestSubmit(std::vector<u32> queues) {
    auto values = std::make_shared<std::vector<std::atomic<u64>>>(queues.size());
    DeferUnlocked([values, queues](vk::CommandBuffer) {
        for (size_t i = 0; i < queues.size(); ++i) {
            SubmitQueue(queues[i], [values, i](u64 v) { (*values)[i].store(std::max<u64>(v, 1), std::memory_order_release); });
        }
    });
    std::vector<u64> out(queues.size(), 0);
    const auto t0 = std::chrono::steady_clock::now();
    for (size_t i = 0; i < queues.size(); ++i) {
        while ((out[i] = (*values)[i].load(std::memory_order_acquire)) == 0 && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(5)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
    return out;
}
std::vector<u32> ReadBack(OwnedBuffer& b, u64 bytes) {
    vmaInvalidateAllocation(instance->GetAllocator(), b.allocation, 0, bytes);
    std::vector<u32> w(bytes / 4);
    std::memcpy(w.data(), b.mapped, bytes);
    return w;
}
u64 Counter(const nlohmann::json& r, const char* a, const char* b, const char* c = nullptr) {
    const nlohmann::json& x = c != nullptr ? r[a][b][c] : r[a][b];
    return x.is_number() ? x.get<u64>() : 0;
}
nlohmann::json SelfTest(const Core::DebugServer::Params& params) {
    nlohmann::json out = {{"config", Core::Vkb::Coord::Config()}, {"prerecord", PrerecordOn()}};
    if (!PrerecordOn() || Recorders() <= 1) {
        out["error"] = "needs /test_delay?prerecord=1 and the recording threads (TLG_VKB_RECORDERS >= 2), in a running scene";
        return out;
    }
    // ---- partial (C4)
    {
        nlohmann::json t;
        OwnedBuffer b;
        constexpr u32 N = 48;
        if (!Core::Vkb::Coord::SplitSubmit()) {
            t["skipped"] = "split_submit=0";
        } else if (MakeTestBuffer(N * 256, true, b)) {
            const nlohmann::json r0 = Core::Vkb::Coord::Report();
            {
                Core::Vkb::QueueScope scope(60);
                for (u32 i = 0; i < N; ++i) {
                    TestJob(Work::Other, 4, {}, [buf = b.buffer, i](vk::CommandBuffer cmd) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(2)); // (a slow producer: the release comes while the lane records)
                        (void)Hazard(cmd, {BufferUse(vk::Buffer{buf}, i * 256ull, 256, true)}, Agent::Transfer);
                        cmd.fillBuffer(vk::Buffer{buf}, i * 256ull, 256, 0x60000000u | i);
                    });
                }
            }
            const u64 v = TestSubmit({60})[0];
            Wait(v);
            const std::vector<u32> w = ReadBack(b, N * 256);
            u32 bad = 0;
            for (u32 i = 0; i < N * 64; ++i) {
                bad += w[i] != (0x60000000u | (i / 64));
            }
            const nlohmann::json r1 = Core::Vkb::Coord::Report();
            t = {{"value", v}, {"bad_words", bad}, {"values_split", Counter(r1, "c4", "values_split") - Counter(r0, "c4", "values_split")},
                 {"parts", Counter(r1, "c4", "chunks_submitted") - Counter(r0, "c4", "chunks_submitted")}};
            t["pass"] = v != 0 && bad == 0 && t["parts"].get<u64>() != 0;
        }
        out["partial"] = t;
        Wait(LastValue());
        DropTestBuffer(b);
    }
    // ---- ahead / conflict (C5a)
    for (const bool overlap : {false, true}) {
        nlohmann::json t;
        OwnedBuffer b;
        if (Core::Vkb::Coord::Sched() != 2) {
            t["skipped"] = "sched!=2";
        } else if (MakeTestBuffer(4096, true, b)) {
            u32 attempts = 0;
            bool decided = false, bytes_ok = true, issued = false, conflict = false;
            u64 last_v = 0;
            for (; attempts < 8 && !decided; ++attempts) {
                const u32 tag = attempts;
                const u64 off_b = overlap ? 0 : 1024;
                {
                    Core::Vkb::QueueScope scope(59);
                    TestJob(Work::Other, 1, {BufferUse(vk::Buffer{b.buffer}, 0, 256, true)}, [buf = b.buffer, tag](vk::CommandBuffer cmd) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(40)); // (the predecessor is not ready when its successor is)
                        (void)Hazard(cmd, {BufferUse(vk::Buffer{buf}, 0, 256, true)}, Agent::Transfer);
                        cmd.fillBuffer(vk::Buffer{buf}, 0, 256, 0x59000000u | tag);
                    });
                }
                {
                    Core::Vkb::QueueScope scope(58);
                    TestJob(Work::Other, 1, {BufferUse(vk::Buffer{b.buffer}, off_b, 256, true)}, [buf = b.buffer, tag, off_b](vk::CommandBuffer cmd) {
                        (void)Hazard(cmd, {BufferUse(vk::Buffer{buf}, off_b, 256, true)}, Agent::Transfer);
                        cmd.fillBuffer(vk::Buffer{buf}, off_b, 256, 0x58000000u | tag);
                    });
                }
                const std::vector<u64> v = TestSubmit({59, 58});
                Wait(std::max(v[0], v[1]));
                const std::vector<u32> w = ReadBack(b, 4096);
                if (overlap) {
                    bytes_ok &= w[0] == (0x58000000u | tag); // (the later write in stream order wins)
                } else {
                    bytes_ok &= w[0] == (0x59000000u | tag) && w[256] == (0x58000000u | tag);
                }
                const Core::Vkb::Coord::ValueDecisions d = Core::Vkb::Coord::DecisionsFor(v[1]); // (the successor's own decisions)
                issued |= d.issued, conflict |= d.conflict;
                last_v = v[1];
                decided = overlap ? conflict : issued;
            }
            t = {{"attempts", attempts}, {"successor_value", last_v}, {"issued_ahead", issued}, {"held_conflict", conflict}, {"bytes_ok", bytes_ok}};
            t["pass"] = bytes_ok && (overlap ? !issued && conflict : issued);
            // C6a: no attempt decided (every one blocked by unknown game units ahead) is not a wrong order: inconclusive, not failed (wrong bytes, or an
            // overlapping successor issued ahead, are failures)
            t["inconclusive"] = !decided && bytes_ok && !(overlap && issued);
            t["note"] = "an attempt can be blocked by game units ahead of it whose footprints are unknown (held_unknown): retried up to 8 times";
        }
        out[overlap ? "conflict" : "ahead"] = t;
        Wait(LastValue());
        DropTestBuffer(b);
    }
    // ---- compute (C5b)
    {
        nlohmann::json t;
        OwnedBuffer dev, host;
        if (dedicated_lane || !Core::Vkb::Coord::ComputeRoute() || !route_ready) {
            t["skipped"] = !route_ready ? "no compute queue (TLG_COORD_COMPUTE_QUEUE=1 at start)" : "compute_route=0";
        } else if (MakeTestBuffer(4096, false, dev) && MakeTestBuffer(4096, true, host)) {
            const nlohmann::json r0 = Core::Vkb::Coord::Report();
            {
                Core::Vkb::QueueScope scope(57);
                TestJob(Work::Fill, 1, {}, [buf = dev.buffer](vk::CommandBuffer cmd) {
                    (void)Hazard(cmd, {BufferUse(vk::Buffer{buf}, 0, 4096, true)}, Agent::Transfer);
                    cmd.fillBuffer(vk::Buffer{buf}, 0, 4096, 0x57C0FFEEu);
                });
            }
            const u64 v = TestSubmit({57})[0];
            auto copy_value = std::make_shared<std::atomic<u64>>(0);
            TestJob(Work::CopyBuffer, 1, {}, [src = dev.buffer, dst = host.buffer, copy_value](vk::CommandBuffer cmd) { // (no game queue: graphics, at the next cut)
                (void)Hazard(cmd, {BufferUse(vk::Buffer{src}, 0, 4096, false), BufferUse(vk::Buffer{dst}, 0, 4096, true)}, Agent::Transfer);
                cmd.copyBuffer(vk::Buffer{src}, vk::Buffer{dst}, vk::BufferCopy{0, 0, 4096});
                copy_value->store(RecordingValue(), std::memory_order_release);
            });
            const auto t0 = std::chrono::steady_clock::now();
            while (copy_value->load(std::memory_order_acquire) == 0 && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(5)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            const u64 cv = copy_value->load();
            Wait(std::max(v, cv));
            const std::vector<u32> w = ReadBack(host, 4096);
            u32 bad = 0;
            for (const u32 x : w) {
                bad += x != 0x57C0FFEEu;
            }
            const nlohmann::json r1 = Core::Vkb::Coord::Report();
            t = {{"fill_value", v}, {"copy_value", cv}, {"bad_words", bad}, {"routed", Counter(r1, "c5b", "routed_units") - Counter(r0, "c5b", "routed_units")},
                 {"joins", Counter(r1, "c5b", "joins") - Counter(r0, "c5b", "joins")},
                 {"transfers", Counter(r1, "c5b", "ownership_transfers") - Counter(r0, "c5b", "ownership_transfers")}, {"same_family", route_same_family}};
            t["pass"] = v != 0 && cv != 0 && bad == 0 && t["routed"].get<u64>() != 0 && t["joins"].get<u64>() != 0;
        }
        out["compute"] = t;
        Wait(LastValue());
        const auto t0 = std::chrono::steady_clock::now(); // (no join may still name the buffers when they go)
        while (route_active.load(std::memory_order_acquire) && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(3)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        Wait(LastValue());
        DropTestBuffer(dev);
        DropTestBuffer(host);
    }
    out["late_write"] = Core::Vkb::Coord::LateWrite::Probe(); // ---- C6a: the late-write audit's own controls
    // ---- C6a (D24): the host ring never overwrites data an owner still needs. A slice is held by an owner that is never submitted (a job not recorded yet,
    // as issue 74 holds them) while more than the whole ring is handed out after it: its bytes must be intact and its section skipped. Control: the same
    // without the owner: its bytes must be overwritten (the check sees an overwrite). Uses the ring for real (game data in it is pinned by its own owners).
    if (params.contains("ring")) {
        const auto release_pending = [] {
            ForEachPin(t_pending_pins.mask, [](u32 sec) { ring_unsub[sec].fetch_sub(1, std::memory_order_seq_cst); });
            t_pending_pins.mask = 0;
        };
        const auto run = [&](bool hold) {
            release_pending();
            RingPins holder;
            const Slice kept = HostRing(4096, 256);
            if (hold) {
                MergePins(holder, t_pending_pins);
            } else {
                release_pending();
            }
            std::memset(kept.data, 0x5a, 4096);
            const u64 skips0 = c_ring_skips.load();
            const u8* b = static_cast<const u8*>(kept.data);
            const auto intact_now = [&] { return std::all_of(b, b + 4096, [](u8 x) { return x == 0x5a; }); };
            // spread over time (the game's own units must reach the queue for their sections to be entered again): held, four rings; the control, until its
            // section is entered again (at most eight rings)
            u64 handed = 0;
            for (; handed < (hold ? 4 : 8) * RingBytes; handed += 256 * 1024) {
                const Slice x = HostRing(256 * 1024, 256);
                std::memset(x.data, 0xa5, 256 * 1024);
                release_pending(); // (each of these owners goes away at once)
                if (handed % (4ull << 20) == 0) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
                if (!hold && !intact_now()) {
                    break;
                }
            }
            const bool intact = intact_now();
            nlohmann::json r = {{"section", kept.offset / RingSection}, {"intact", intact}, {"skips", c_ring_skips.load() - skips0}, {"rings_handed", handed / static_cast<double>(RingBytes)}};
            if (hold) {
                ForEachPin(holder.mask, [](u32 sec) { ring_unsub[sec].fetch_sub(1, std::memory_order_seq_cst); });
                holder.mask = 0;
            }
            return r;
        };
        nlohmann::json held_r = run(true), control = run(false);
        out["ring"] = {{"held", held_r}, {"control_unheld", control},
                       {"pass", held_r["intact"].get<bool>() && held_r["skips"].get<u64>() > 0 && !control["intact"].get<bool>()}};
    }
    // ---- C6a (D14): the synchronization validation's positive control, on request only (it makes one validation error on purpose): two fills of the same
    // range in one command buffer with no barrier between them. Run with TLG_VK_VALIDATION_SYNC=1: the log must show one SYNC-HAZARD-WRITE-AFTER-WRITE for it.
    if (params.contains("sync_control")) {
        nlohmann::json t;
        OwnedBuffer b;
        if (MakeTestBuffer(4096, true, b)) {
            LOG_WARNING(Render_Vulkan, "C6a sync control: the next WRITE_AFTER_WRITE hazard on buffer {:#x} is made on purpose", reinterpret_cast<u64>(b.buffer));
            {
                Core::Vkb::QueueScope scope(56);
                TestJob(Work::Other, 1, {}, [buf = b.buffer](vk::CommandBuffer cmd) {
                    (void)Hazard(cmd, {BufferUse(vk::Buffer{buf}, 0, 4096, true)}, Agent::Transfer);
                    cmd.fillBuffer(vk::Buffer{buf}, 0, 4096, 0x11111111u);
                    cmd.fillBuffer(vk::Buffer{buf}, 0, 4096, 0x22222222u); // (no barrier: the hazard)
                });
            }
            const u64 v = TestSubmit({56})[0];
            Wait(v);
            Wait(LastValue());
            const u64 handle = reinterpret_cast<u64>(b.buffer);
            DropTestBuffer(b);
            t = {{"value", v}, {"buffer", handle}, {"check", "the log: SYNC-HAZARD-WRITE-AFTER-WRITE naming this buffer"}};
        }
        out["sync_control"] = t;
    }
    return out;
}
} // namespace
/// exp-shadow-scene, /query_lane: the report; ?selftest=1: the one self-test of the run, which opens the gate (synthetic work only; the game's queries go the old way
/// meanwhile); ?control=1: a race made on purpose (the frame writes memory and declares other memory): the test must see wrong words, and validation must report it
nlohmann::json LaneEndpoint(const Core::DebugServer::Params& params) {
    const bool control = params.contains("control"), test = params.contains("selftest");
    nlohmann::json out = {{"lane", LaneReport()}};
    if (params.contains("windows")) { // (which buffers show which memory: the offline barrier check compares places, not buffers)
        auto& list = out["windows"] = nlohmann::json::array();
        lane_watch.Windows([&](u64 buffer, u64 memory, u64 base, u64 bytes) { list.push_back({buffer, memory, base, bytes}); });
    }
    if (!control && !test) {
        return out;
    }
    if (!lane_started || !Ready()) {
        out["error"] = !lane_started ? "TLG_QUERY_LANE=1 at the start is needed (and a compute queue)" : "the stream is not ready yet";
        return out;
    }
    if (!lane_gate.Begin()) {
        out["error"] = "the self-test or a control ran already, or there was a fault";
        return out;
    }
    constexpr u64 Bytes = 4096, BigBytes = 32ull << 20;
    const u32 ordered = control ? 4 : 24, independent = control ? 0 : 8;
    OwnedBuffer a, b, big, host;
    const auto sent = [] { return c_lane_waits[0].load() + c_lane_waits[1].load() + c_lane_waits[2].load(); };
    const u64 units0 = c_lane_units.load(), sent0 = sent(), conflicts0 = c_lane_waits[1].load(), joins0 = c_lane_joins.load() + c_lane_joins_free.load();
    u32 bad = 0, rounds = 0, free_rounds = 0, on_lane = 0, before_graphics = 0, timeouts = 0;
    const bool made = MakeTestBuffer(Bytes, false, a) && MakeTestBuffer(Bytes, false, b) && MakeTestBuffer(BigBytes, false, big) && MakeTestBuffer(Bytes, true, host);
    if (made) {
        const auto fill = [&](const OwnedBuffer& to, u32 word, const OwnedBuffer& says) {
            TestJob(Work::Fill, 1, {}, [buf = to.buffer, said = says.buffer, word](vk::CommandBuffer cmd) {
                (void)Hazard(cmd, {BufferUse(vk::Buffer{said}, 0, Bytes, true)}, Agent::Transfer);
                cmd.fillBuffer(vk::Buffer{buf}, 0, Bytes, word);
            });
        };
        const auto copy = [](const OwnedBuffer& from, const OwnedBuffer& to) {
            TestJob(Work::CopyBuffer, 1, {}, [src = from.buffer, dst = to.buffer](vk::CommandBuffer cmd) {
                (void)Hazard(cmd, {BufferUse(vk::Buffer{src}, 0, Bytes, false), BufferUse(vk::Buffer{dst}, 0, Bytes, true)}, Agent::Transfer);
                cmd.copyBuffer(vk::Buffer{src}, vk::Buffer{dst}, vk::BufferCopy{0, 0, Bytes});
            });
        };
        const auto load = [&big] { // (some ms on the graphics queue, with memory of its own)
            TestJob(Work::Fill, 1, {}, [buf = big.buffer](vk::CommandBuffer cmd) {
                for (u32 i = 0; i < 6; ++i) {
                    (void)Hazard(cmd, {BufferUse(vk::Buffer{buf}, 0, BigBytes, true)}, Agent::Transfer);
                    cmd.fillBuffer(vk::Buffer{buf}, 0, BigBytes, i);
                }
            });
        };
        const auto submit = [&timeouts](u32 queue) {
            const u64 v = TestSubmit({queue})[0];
            timeouts += v == 0;
            return v;
        };
        const auto check = [&](u32 word) {
            copy(b, host);
            Wait(submit(59)); // (the next cut)
            for (const u32 x : ReadBack(host, Bytes)) {
                bad += x != word;
            }
        };
        // in order: the frame writes a, the lane copies it to b, the frame changes a and copies b out. Every word must be this round's
        for (; rounds < ordered && timeouts == 0; ++rounds) {
            const u32 word = (control ? 0xC0170000u : 0x1A4E0000u) | rounds;
            load();
            fill(a, word, control ? big : a);
            {
                Core::Vkb::QueueScope scope(LaneTestQueue);
                copy(a, b);
            }
            on_lane += OnLane(submit(LaneTestQueue));
            fill(a, ~word, control ? big : a);
            check(word);
        }
        // independent: the lane's unit is done while the graphics queue still runs what came before it
        for (; free_rounds < independent && timeouts == 0; ++free_rounds) {
            const u32 word = 0xF4EE0000u | free_rounds;
            load();
            {
                Core::Vkb::QueueScope scope(LaneTestQueue);
                fill(b, word, b);
            }
            const u64 v = submit(LaneTestQueue);
            if (WaitLane(v)) {
                ++on_lane;
                before_graphics += instance->GetDevice().getSemaphoreCounterValue(timeline).value < v - 1;
            }
            check(word);
        }
    }
    const u64 expected = ordered + independent, units = c_lane_units.load() - units0, went = sent() - sent0;
    const bool ran = made && timeouts == 0 && rounds + free_rounds == expected && on_lane == expected && units == expected && went == expected;
    const bool right = ran && bad == 0 && before_graphics != 0;
    lane_gate.End(ran && !control, right && !control); // (a control opens nothing)
    out["test"] = {{"ran", ran}, {"right", right}, {"control", control}, {"expected_units", expected}, {"units_released_to_the_lane", units}, {"units_put_on_the_compute_queue", went},
                   {"found_on_the_lane", on_lane}, {"waited_for_a_conflict", c_lane_waits[1].load() - conflicts0}, {"frame_joined", c_lane_joins.load() + c_lane_joins_free.load() - joins0},
                   {"wrong_words", bad}, {"done_before_the_graphics_queue", before_graphics}, {"independent_units", independent}, {"timeouts", timeouts},
                   {"raced_buffer", control ? reinterpret_cast<u64>(a.buffer) : 0}};
    out["lane"] = LaneReport();
    Wait(LastValue());
    const auto t0 = std::chrono::steady_clock::now(); // (no wait may still name the buffers when they go)
    while (route_active.load(std::memory_order_acquire) && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(3)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    Wait(LastValue());
    if (timeouts == 0) { // (otherwise jobs may still name them)
        for (OwnedBuffer* x : {&a, &b, &big, &host}) {
            DropTestBuffer(*x);
        }
    }
    return out;
}
void RegisterCoordSelfTest() {
    Core::DebugServer::Register("/query_lane", "the physics queries' own GPU queue: report; ?selftest=1 opens it (bytes checked); ?control=1 a race on purpose", LaneEndpoint);
    Core::DebugServer::Register("/coord_selftest", "COORD-1212-bazzite: synthetic jobs through C4 parts, C5a issue-ahead / conflict, C5b compute route (bytes checked)", SelfTest);
}

// ---------------------------------------------------------------------------------------------------------------------------------------------------------
// C8b output proof (TLG_C8_MODE=outcheck): the target copies of a checked pass instance and the deferred compare (native_vkb_stream.h: Outcheck).
// Memory: shadow images (S0) are kept in a pool of at most 16, one per engine view at a time, replaced when the view's identity, format or extent changes; a
// readback buffer (R and N) is made per check and freed after its compare. Both count against TLG_C8_OUTCHECK_MB (default 256); the high-water mark is reported.
// A shadow image stays with its check until that check was compared (the GPU passed every copy that reads or writes it), so no two checks share one in flight.
namespace Outcheck {
std::atomic<u64> c_volume_targets{0}; ///< r3g9: 3D targets described (all slices compared as layers)
namespace {
constexpr u32 PoolMax = 16;
constexpr u32 PendingMax = 4; ///< checks between Begin and their compare
constexpr u32 FirstDiffs = 96; // (each one is evidence: launch two3 had 22 and kept 8)

u64 BudgetBytes() {
    static const u64 bytes = [] {
        const char* e = std::getenv("TLG_C8_OUTCHECK_MB");
        const u64 mb = e != nullptr && e[0] != 0 ? std::strtoull(e, nullptr, 10) : 256ull;
        return std::clamp<u64>(mb, 16, 4096) << 20;
    }();
    return bytes;
}

/// The bytes per texel of a colour format a copy takes as is (0: not one; compressed and planar formats are not render targets)
u32 ColorTexel(vk::Format f) {
    using F = vk::Format;
    switch (f) {
    case F::eR8Unorm: case F::eR8Snorm: case F::eR8Uint: case F::eR8Sint: case F::eR8Srgb: return 1;
    case F::eR8G8Unorm: case F::eR8G8Snorm: case F::eR8G8Uint: case F::eR8G8Sint: case F::eR16Unorm: case F::eR16Snorm: case F::eR16Uint: case F::eR16Sint:
    case F::eR16Sfloat: case F::eB5G6R5UnormPack16: case F::eR5G6B5UnormPack16: case F::eA1R5G5B5UnormPack16: case F::eB5G5R5A1UnormPack16: case F::eR4G4B4A4UnormPack16:
    case F::eB4G4R4A4UnormPack16: return 2;
    case F::eR8G8B8A8Unorm: case F::eR8G8B8A8Snorm: case F::eR8G8B8A8Uint: case F::eR8G8B8A8Sint: case F::eR8G8B8A8Srgb: case F::eB8G8R8A8Unorm: case F::eB8G8R8A8Srgb:
    case F::eA2B10G10R10UnormPack32: case F::eA2R10G10B10UnormPack32: case F::eA2B10G10R10UintPack32: case F::eB10G11R11UfloatPack32: case F::eE5B9G9R9UfloatPack32:
    case F::eR16G16Unorm: case F::eR16G16Snorm: case F::eR16G16Uint: case F::eR16G16Sint: case F::eR16G16Sfloat: case F::eR32Uint: case F::eR32Sint: case F::eR32Sfloat:
    case F::eA8B8G8R8UnormPack32: case F::eA8B8G8R8SrgbPack32: return 4;
    case F::eR16G16B16A16Unorm: case F::eR16G16B16A16Snorm: case F::eR16G16B16A16Uint: case F::eR16G16B16A16Sint: case F::eR16G16B16A16Sfloat: case F::eR32G32Uint:
    case F::eR32G32Sint: case F::eR32G32Sfloat: return 8;
    case F::eR32G32B32A32Uint: case F::eR32G32B32A32Sint: case F::eR32G32B32A32Sfloat: return 16;
    default: return 0;
    }
}

/// One aspect of a target in the readback buffer: R at `offset`, N at `offset` + the check's `half`
struct Plane {
    vk::ImageAspectFlagBits aspect{};
    u32 texel{};
    u64 offset{};
    u64 bytes{};
};
struct Saved {
    u64 view_id{};
    // C8f (F6): a buffer target (no image, no shadow image: its S1 copy is in the check's readback buffer at + 3 x half + the plane's offset)
    bool is_buffer{};
    u32 multiset{}; ///< C8f: Target::multiset_dwords
    u32 ms_first{}, ms_count{}; ///< C8f: Target::multiset_first / multiset_count
    u32 poison_first{}, poison_count{}, label{}; ///< C8f: Target::poison_first / poison_count (dwords, clamped to the target), label
    vk::Buffer buf{};
    u64 buf_offset{};
    vk::Image image{}; ///< the engine's
    vk::Format format{};
    vk::ImageAspectFlags aspect{};
    u32 mip{}, layer{}, layers{}, width{}, height{};
    bool volume{}; ///< r3g9: the engine image is 3D: its `layers` depth slices (all of them) are the shadow's array layers (a 3D <-> 2D array copy)
    u32 shadow{}; ///< its pool entry
    vk::Image shadow_image{}; ///< (the entry's image: it stays while the entry is busy)
    bool fresh{};             ///< the shadow image's layout is still undefined: the save moves it to the general layout first
    std::array<Plane, 2> planes{};
    u32 plane_count{};
};
struct Shadow {
    vk::Image image{};
    VmaAllocation allocation{};
    u64 view_id{};
    vk::Format format{};
    u32 width{}, height{}, layers{};
    u64 bytes{};
    u64 last_use{};
    bool busy{};
    bool fresh{true}; ///< no save moved it to the general layout yet
};
struct Diff {
    Meta meta;
    u64 texels{}; ///< of the whole check
    u64 view_id{};
    vk::Format format{};
    bool stencil{};
    u32 width{}, height{}, layer{}, x{}, y{};
    u32 texel{};
    std::array<u8, 16> ref{}, native{};
    // C8f: a buffer target's difference: dwords differing, the first and last of them, and the smallest aligned power-of-two segment (in dwords) at which
    // every segment holds the same multiset on both sides (0: none, not even the whole range: values differ, not only their order)
    bool buffer{};
    u64 differing_dwords{}, first_dword{}, last_dword{};
    u32 multiset_segment{};
};
/// C8f: one differing buffer plane of a check: the target's label and the dword ranges that differ (runs closer than 16 dwords joined; at most 8)
struct BufferDiff {
    Meta meta;
    u32 label{}, target{};
    u64 view_id{};
    u64 differing{};
    std::vector<std::pair<u64, u64>> ranges; ///< [first, last]
};
enum class Step : u8 { Save, Reference, Finish, Abort };

/// C8f: true when every aligned segment of `seg` dwords of `a` and `b` (`count` dwords) holds the same values in any order
bool SegmentsSameMultiset(const u32* a, const u32* b, u64 count, u64 seg) {
    std::vector<u32> x, y;
    for (u64 at = 0; at < count; at += seg) {
        const u64 n = std::min<u64>(seg, count - at);
        if (std::memcmp(a + at, b + at, n * 4) == 0) {
            continue;
        }
        x.assign(a + at, a + at + n);
        y.assign(b + at, b + at + n);
        std::sort(x.begin(), x.end());
        std::sort(y.begin(), y.end());
        if (x != y) {
            return false;
        }
    }
    return true;
}
} // namespace

struct Check {
    Meta meta;
    std::vector<Saved> targets;
    VkBuffer buffer{};
    VmaAllocation allocation{};
    void* mapped{};
    u64 half{};        ///< N at + half, S0 (the targets before the original pass) at + 2 x half; C8f: buffer targets' saved copy (S1) at + 3 x half
    u64 bytes{};       ///< the readback buffer's size
    u64 value{};       ///< the timeline value of its last copy (set where that copy is recorded)
    bool aborted{};
    const char* why{}; ///< aborted: the reason
    // main r3.1: reserved snapshots this check's own copy jobs fill (0: the Reference step, after R; 1: the Finish step, after N), target 0 only
    std::array<u64, 2> attach_handle{};
    std::array<vk::Image, 2> attach_image{};
    std::array<bool, 2> attach_fresh{};
    std::array<bool, 2> attach_done{}; ///< its copy was recorded (an aborted check never fills the Finish one) (Reference: O().mutex)
    // main r3.1 (r31h: 24 Reference attaches "unfilled" in early frames): the Reference copy job is prerecordable and the Finish one is not, so the Finish job
    // can be recorded on the CPU before the Reference job (GPU order is unchanged). The L release then waits for the Reference recording. (O().mutex)
    bool reference_put{};    ///< its Reference step was enqueued (Put)
    bool release_deferred{}; ///< Finish / Abort recorded first: L is released when the Reference job records
    u64 release_value{};
};
void ReleaseAttached(Check& c, u64 value); // (defined with the snapshots)
void ReferenceAttachRecorded(Check& c);    // (defined with the snapshots)

namespace {
struct State {
    std::mutex mutex; ///< everything below but the atomics
    std::vector<Shadow> pool;
    u64 shadow_bytes{}, readback_bytes{}, high_water{};
    u32 in_flight{};
    u64 use_clock{};
    std::map<std::string, u64> skipped, dropped, diff_texels;
    std::vector<Diff> first;
    std::deque<Check*> queue; ///< handed to the compare thread (their last copy recorded)
    std::condition_variable cv;
    bool worker{};
    std::atomic<u64> begun{0}, checked{0}, equal{0}, different{0}, control_run{0}, control_caught{0}, control_missed{0};
    std::atomic<u64> equal_changed{0}, equal_unchanged{0}, changed_texels{0}, s0_bytes{0}; ///< equal checks by whether the original pass changed a texel (R != S0)
    /// C8d: controls by whether the original pass changed a texel: a missed control on a check whose original changed texels is a real miss (the copies or
    /// the native draws misordered); on one that changed nothing the drop-all control cannot be caught (not applicable)
    std::atomic<u64> control_missed_changed{0}, control_missed_unchanged{0};
    /// C8d: the results by Meta::view (the G-buffer's diagnostic key, C8GbufOutcheckKey; other families their view): equal_changed, equal_unchanged,
    /// different, control_caught, control_missed_changed, control_missed_unchanged (mutex)
    std::map<u64, std::array<u64, 6>> by_view;
    /// C8f: buffer planes that differed, by the smallest multiset segment (dwords; 0: values differ) (mutex); planes a multiset compare found equal
    std::map<u32, u64> buffer_segments;
    std::deque<BufferDiff> buffer_diffs; ///< C8f: the last 32 differing buffer planes (mutex)
    std::map<u32, u64> buffer_diffs_by_label; ///< C8f: differing buffer planes by target label (mutex)
    std::atomic<u64> multiset_equal_planes{0};
    std::atomic<u64> bytes_copied{0}, bytes_compared{0}, shadows_made{0}, shadows_retired{0}, compare_us{0};
};
State& O() {
    static State s;
    return s;
}
void NoteHighWater(State& s) { // (s.mutex held)
    s.high_water = std::max(s.high_water, s.shadow_bytes + s.readback_bytes);
}

std::vector<Use> UsesOf(const Check& c, Step step) {
    std::vector<Use> uses;
    const auto buffer = [&](const Plane& p, u32 region, bool write) { uses.push_back(BufferUse(vk::Buffer{c.buffer}, p.offset + region * c.half, p.bytes, write)); };
    for (const Saved& t : c.targets) {
        if (t.is_buffer) { // C8f (F6)
            const Plane& p = t.planes[0];
            const auto target = [&](bool write) { uses.push_back(BufferUse(t.buf, t.buf_offset, p.bytes, write)); };
            switch (step) {
            case Step::Save: target(c.meta.poison && t.poison_count != 0), buffer(p, 3, true), buffer(p, 2, true); break;
            case Step::Reference: target(true), buffer(p, 0, true), buffer(p, 3, false); break;
            case Step::Finish:
                target(c.meta.poison || c.meta.keep_reference);
                buffer(p, 1, true);
                buffer(p, 3, false);
                if (c.meta.keep_reference && !c.meta.poison) buffer(p, 0, false);
                break;
            case Step::Abort: target(true), buffer(p, 0, false), buffer(p, 3, false); break;
            }
            continue;
        }
        const vk::Image shadow = t.shadow_image;
        switch (step) {
        case Step::Save:
            uses.push_back(ImageUse(t.image, false));
            uses.push_back(ImageUse(shadow, true));
            for (u32 i = 0; i < t.plane_count; ++i) {
                buffer(t.planes[i], 2, true);
            }
            break;
        case Step::Reference:
            uses.push_back(ImageUse(t.image, true)); // (read into R, then written from S0)
            uses.push_back(ImageUse(shadow, false));
            for (u32 i = 0; i < t.plane_count; ++i) {
                buffer(t.planes[i], 0, true);
            }
            break;
        case Step::Finish:
            uses.push_back(ImageUse(t.image, c.meta.restore_after || c.meta.keep_reference));
            for (u32 i = 0; i < t.plane_count; ++i) {
                buffer(t.planes[i], 1, true);
                if (c.meta.keep_reference && !c.meta.restore_after) {
                    buffer(t.planes[i], 0, false);
                }
            }
            if (c.meta.restore_after) {
                uses.push_back(ImageUse(shadow, false));
            }
            break;
        case Step::Abort:
            uses.push_back(ImageUse(t.image, true));
            for (u32 i = 0; i < t.plane_count; ++i) {
                buffer(t.planes[i], 0, false);
                if (c.meta.verify_restored) buffer(t.planes[i], 1, true);
            }
            break;
        }
    }
    return uses;
}

/// r3g9: the engine side of a copy: the view's layers, or for a 3D image its one layer with `layers` depth slices (extent depth)
vk::ImageSubresourceLayers EngineLayers(const Saved& t, vk::ImageAspectFlags aspect) {
    return t.volume ? vk::ImageSubresourceLayers{aspect, t.mip, 0, 1} : vk::ImageSubresourceLayers{aspect, t.mip, t.layer, t.layers};
}
u32 EngineDepth(const Saved& t) {
    return t.volume ? t.layers : 1u;
}
vk::ImageCopy WholeCopy(const Saved& t, bool to_shadow) {
    const vk::ImageSubresourceLayers engine = EngineLayers(t, t.aspect), ours{t.aspect, 0, 0, t.layers};
    return {.srcSubresource = to_shadow ? engine : ours, .srcOffset = {0, 0, 0}, .dstSubresource = to_shadow ? ours : engine, .dstOffset = {0, 0, 0},
            .extent = {t.width, t.height, EngineDepth(t)}}; // (3D <-> 2D array: the depth equals the array side's layer count)
}
vk::BufferImageCopy PlaneCopy(const Saved& t, const Plane& p, u64 base) { // (a 3D image reads back slice after slice: the same layout as its layers)
    return {.bufferOffset = base + p.offset, .bufferRowLength = 0, .bufferImageHeight = 0, .imageSubresource = EngineLayers(t, p.aspect),
            .imageOffset = {0, 0, 0}, .imageExtent = {t.width, t.height, EngineDepth(t)}};
}
void HostBarrier(vk::CommandBuffer cmd) { // the copies into the readback buffer, for the host's read after the timeline wait
    const vk::MemoryBarrier2 barrier{.srcStageMask = vk::PipelineStageFlagBits2::eTransfer, .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
                                     .dstStageMask = vk::PipelineStageFlagBits2::eHost, .dstAccessMask = vk::AccessFlagBits2::eHostRead};
    cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &barrier});
}
void Handoff(Check* c);

/// The recording of one step (recording thread, the stream's lock held, outside a pass). Hazard before each group of commands: the barriers the stream needs.
void RecordStep(vk::CommandBuffer cmd, Check& c, Step step) {
    State& s = O();
    const vk::Buffer buffer{c.buffer};
    u64 bytes = 0;
    const auto attached = [&](u32 which, const Saved& t, size_t i) { // main r3.1: the slot into an attached snapshot, inside this verified copy job
        if (i != 0 || !c.attach_image[which]) {
            return;
        }
        const vk::Image to = c.attach_image[which];
        Hazard(cmd, {ImageUse(t.image, false), ImageUse(to, true)});
        if (c.attach_fresh[which]) {
            const vk::ImageMemoryBarrier2 to_general{.srcStageMask = vk::PipelineStageFlagBits2::eNone, .srcAccessMask = vk::AccessFlagBits2::eNone,
                                                     .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
                                                     .dstAccessMask = vk::AccessFlagBits2::eTransferWrite | vk::AccessFlagBits2::eTransferRead,
                                                     .oldLayout = vk::ImageLayout::eUndefined, .newLayout = vk::ImageLayout::eGeneral, .image = to,
                                                     .subresourceRange = {t.aspect, 0, 1, 0, t.layers}};
            cmd.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &to_general});
            c.attach_fresh[which] = false;
        }
        cmd.copyImage(t.image, vk::ImageLayout::eGeneral, to, vk::ImageLayout::eGeneral, WholeCopy(t, true));
        if (which == 0) {
            ReferenceAttachRecorded(c); // (under the outcheck mutex: the Finish job may record on another thread)
        } else {
            c.attach_done[1] = true;
        }
    };

    for (size_t i = 0; i < c.targets.size(); ++i) {
        const Saved& t = c.targets[i];
        u64 target_bytes = 0;
        for (u32 k = 0; k < t.plane_count; ++k) {
            target_bytes += t.planes[k].bytes;
        }
        if (t.is_buffer) { // C8f (F6): buffer copies; the target's range, the check's regions R (0), N (1), S0 (2), S1 (3)
            const Plane& p = t.planes[0];
            const auto region = [&](u32 r) { return r * c.half + p.offset; };
            const auto copy = [&](vk::Buffer src, u64 src_offset, vk::Buffer dst, u64 dst_offset) {
                cmd.copyBuffer(src, dst, vk::BufferCopy{.srcOffset = src_offset, .dstOffset = dst_offset, .size = p.bytes});
            };
            switch (step) {
            case Step::Save:
                Hazard(cmd, {BufferUse(t.buf, t.buf_offset, p.bytes, false), BufferUse(buffer, region(3), p.bytes, true), BufferUse(buffer, region(2), p.bytes, true)});
                copy(t.buf, t.buf_offset, buffer, region(3));
                copy(t.buf, t.buf_offset, buffer, region(2));
                if (c.meta.poison && t.poison_count != 0) { // C8f: the poison range, in S0 (the classification's baseline) and in the target
                    const u64 at = u64{t.poison_first} * 4, n = u64{t.poison_count} * 4;
                    Hazard(cmd, {BufferUse(buffer, region(2) + at, n, true), BufferUse(t.buf, t.buf_offset + at, n, true)});
                    cmd.fillBuffer(buffer, region(2) + at, n, c.meta.poison_value);
                    cmd.fillBuffer(t.buf, t.buf_offset + at, n, c.meta.poison_value);
                }
                s.s0_bytes.fetch_add(p.bytes, std::memory_order_relaxed);
                bytes += 2 * p.bytes;
                break;
            case Step::Reference:
                Hazard(cmd, {BufferUse(t.buf, t.buf_offset, p.bytes, false), BufferUse(buffer, region(0), p.bytes, true)});
                copy(t.buf, t.buf_offset, buffer, region(0));
                Hazard(cmd, {BufferUse(buffer, region(3), p.bytes, false), BufferUse(t.buf, t.buf_offset, p.bytes, true)});
                copy(buffer, region(3), t.buf, t.buf_offset);
                if (c.meta.poison && t.poison_count != 0) { // (C8f: the native pass starts from the same state: S1, the poison range)
                    const u64 at = u64{t.poison_first} * 4, n = u64{t.poison_count} * 4;
                    Hazard(cmd, {BufferUse(t.buf, t.buf_offset + at, n, true)});
                    cmd.fillBuffer(t.buf, t.buf_offset + at, n, c.meta.poison_value);
                }
                bytes += 2 * p.bytes;
                break;
            case Step::Finish:
                Hazard(cmd, {BufferUse(t.buf, t.buf_offset, p.bytes, false), BufferUse(buffer, region(1), p.bytes, true)});
                copy(t.buf, t.buf_offset, buffer, region(1));
                bytes += p.bytes;
                if (c.meta.poison || c.meta.keep_reference) {
                    const auto saved = region(c.meta.poison ? 3 : 0); // pre-poison or reference result
                    Hazard(cmd, {BufferUse(buffer, saved, p.bytes, false), BufferUse(t.buf, t.buf_offset, p.bytes, true)});
                    copy(buffer, saved, t.buf, t.buf_offset);
                    bytes += p.bytes;
                }
                break;
            case Step::Abort:
                Hazard(cmd, {BufferUse(buffer, region(c.meta.poison ? 3 : 0), p.bytes, false), BufferUse(t.buf, t.buf_offset, p.bytes, true)});
                copy(buffer, region(c.meta.poison ? 3 : 0), t.buf, t.buf_offset); // (C8f poison: R is the poisoned run's: the pre-state back instead)
                bytes += p.bytes;
                break;
            }
            continue;
        }
        switch (step) {
        case Step::Save:
            Hazard(cmd, {ImageUse(t.image, false), ImageUse(t.shadow_image, true)});
            if (t.fresh) {
                const vk::ImageMemoryBarrier2 to_general{.srcStageMask = vk::PipelineStageFlagBits2::eNone,
                                                         .srcAccessMask = vk::AccessFlagBits2::eNone,
                                                         .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
                                                         .dstAccessMask = vk::AccessFlagBits2::eTransferWrite | vk::AccessFlagBits2::eTransferRead,
                                                         .oldLayout = vk::ImageLayout::eUndefined,
                                                         .newLayout = vk::ImageLayout::eGeneral,
                                                         .image = t.shadow_image,
                                                         .subresourceRange = {t.aspect, 0, 1, 0, t.layers}};
                cmd.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &to_general});
            }
            cmd.copyImage(t.image, vk::ImageLayout::eGeneral, t.shadow_image, vk::ImageLayout::eGeneral, WholeCopy(t, true));
            { // S0 for the compare's classification: the same targets, read back as they are before the original pass
                std::array<Use, 3> to_s0{ImageUse(t.image, false)};
                u32 n = 1;
                for (u32 k = 0; k < t.plane_count; ++k) {
                    to_s0[n++] = BufferUse(buffer, 2 * c.half + t.planes[k].offset, t.planes[k].bytes, true);
                }
                Hazard(cmd, std::span<const Use>{to_s0.data(), n});
                for (u32 k = 0; k < t.plane_count; ++k) {
                    cmd.copyImageToBuffer(t.image, vk::ImageLayout::eGeneral, buffer, PlaneCopy(t, t.planes[k], 2 * c.half));
                }
            }
            s.s0_bytes.fetch_add(target_bytes, std::memory_order_relaxed);
            bytes += 2 * target_bytes;
            break;
        case Step::Reference: {
            std::array<Use, 3> to_r{ImageUse(t.image, false)};
            u32 n = 1;
            for (u32 k = 0; k < t.plane_count; ++k) {
                to_r[n++] = BufferUse(buffer, t.planes[k].offset, t.planes[k].bytes, true);
            }
            Hazard(cmd, std::span<const Use>{to_r.data(), n});
            for (u32 k = 0; k < t.plane_count; ++k) {
                cmd.copyImageToBuffer(t.image, vk::ImageLayout::eGeneral, buffer, PlaneCopy(t, t.planes[k], 0));
            }
            attached(0, t, i); // (R, before S0 goes back)
            Hazard(cmd, {ImageUse(t.shadow_image, false), ImageUse(t.image, true)});
            cmd.copyImage(t.shadow_image, vk::ImageLayout::eGeneral, t.image, vk::ImageLayout::eGeneral, WholeCopy(t, false));
            bytes += 2 * target_bytes;
            break;
        }
        case Step::Finish: {
            std::array<Use, 3> to_n{ImageUse(t.image, false)};
            u32 n = 1;
            for (u32 k = 0; k < t.plane_count; ++k) {
                to_n[n++] = BufferUse(buffer, c.half + t.planes[k].offset, t.planes[k].bytes, true);
            }
            Hazard(cmd, std::span<const Use>{to_n.data(), n});
            for (u32 k = 0; k < t.plane_count; ++k) {
                cmd.copyImageToBuffer(t.image, vk::ImageLayout::eGeneral, buffer, PlaneCopy(t, t.planes[k], c.half));
            }
            attached(1, t, i); // (N, before any restore)
            bytes += target_bytes;
            if (c.meta.restore_after) { // C8 rev. 3: a pure side run: S0 back (the real pass runs after it)
                Hazard(cmd, {ImageUse(t.shadow_image, false), ImageUse(t.image, true)});
                cmd.copyImage(t.shadow_image, vk::ImageLayout::eGeneral, t.image, vk::ImageLayout::eGeneral, WholeCopy(t, false));
                bytes += target_bytes;
            } else if (c.meta.keep_reference) { // C8 rev. 3: the frame keeps the reference run's output (R)
                std::array<Use, 3> from_r{ImageUse(t.image, true)};
                u32 m = 1;
                for (u32 k = 0; k < t.plane_count; ++k) {
                    from_r[m++] = BufferUse(buffer, t.planes[k].offset, t.planes[k].bytes, false);
                }
                Hazard(cmd, std::span<const Use>{from_r.data(), m});
                for (u32 k = 0; k < t.plane_count; ++k) {
                    cmd.copyBufferToImage(buffer, t.image, vk::ImageLayout::eGeneral, PlaneCopy(t, t.planes[k], 0));
                }
                bytes += target_bytes;
            }
            break;
        }
        case Step::Abort: {
            std::array<Use, 3> from_r{ImageUse(t.image, true)};
            u32 n = 1;
            for (u32 k = 0; k < t.plane_count; ++k) {
                from_r[n++] = BufferUse(buffer, t.planes[k].offset, t.planes[k].bytes, false);
            }
            Hazard(cmd, std::span<const Use>{from_r.data(), n});
            for (u32 k = 0; k < t.plane_count; ++k) {
                cmd.copyBufferToImage(buffer, t.image, vk::ImageLayout::eGeneral, PlaneCopy(t, t.planes[k], 0));
            }
            bytes += target_bytes;
            if (c.meta.verify_restored) {
                std::array<Use, 3> read{ImageUse(t.image,false)};
                for (u32 k=0;k<t.plane_count;++k)
                    read[k+1]=BufferUse(buffer,c.half+t.planes[k].offset,t.planes[k].bytes,true);
                Hazard(cmd,std::span<const Use>{read.data(),1u+t.plane_count});
                for (u32 k=0;k<t.plane_count;++k)
                    cmd.copyImageToBuffer(t.image,vk::ImageLayout::eGeneral,buffer,PlaneCopy(t,t.planes[k],c.half));
                bytes+=target_bytes;
            }
            break;
        }
        }
    }
    if (step == Step::Save || step == Step::Reference || step == Step::Finish || c.meta.verify_restored) {
        HostBarrier(cmd);
    }
    s.bytes_copied.fetch_add(bytes, std::memory_order_relaxed);
    if (step == Step::Finish || step == Step::Abort) {
        c.value = RecordingValue(); // (the job is never recorded ahead: the exact value)
        ReleaseAttached(c, c.value); // main r3.1 (before the handoff: the compare thread may free the check)
        Handoff(&c);
    }
}

struct CopyJob final : Job {
    CopyJob(Check* c, Step s) : check(c), step(s) {}
    void Run(vk::CommandBuffer cmd) override {
        ran = true;
        RecordStep(cmd, *check, step);
    }
    ~CopyJob() override {
        if (!ran && (step == Step::Finish || step == Step::Abort)) {
            // never recorded (the stream went away): the check's memory is left as it is (its earlier copies may still be in flight); counted
            State& s = O();
            std::scoped_lock lock{s.mutex};
            ++s.dropped["last_copy_not_recorded"];
        }
    }
    Check* check;
    Step step;
    bool ran{false};
};

void Put(Check& c, Step step) {
    if (step == Step::Reference) {
        State& s0 = O();
        std::scoped_lock lock{s0.mutex};
        c.reference_put = true; // main r3.1
    }
    const Core::Vkb::QueueScope queue{c.meta.queue}; // issue 74: the pass's queue (the job takes it where it is made): the device context's, or an async family's
    auto job = std::make_unique<CopyJob>(&c, step);
    job->work = Work::Other;
    job->no_prerecord = step == Step::Finish || step == Step::Abort; // C3: its recording reads the exact timeline value
    if (Core::Vkb::Coord::DeclareOn()) { // C5c: everything its recording touches
        job->declared = std::make_unique<std::vector<Use>>(UsesOf(c, step));
    }
    Enqueue(std::move(job));
}

/// The end of a check (compare thread, or Begin on a failure before any copy): its readback buffer goes, its shadow images are free again
void Release(Check* c) {
    State& s = O();
    if (c->buffer != VK_NULL_HANDLE) {
        vmaDestroyBuffer(instance->GetAllocator(), c->buffer, c->allocation);
    }
    std::scoped_lock lock{s.mutex};
    s.readback_bytes -= c->bytes;
    for (const Saved& t : c->targets) {
        if (!t.is_buffer) {
            s.pool[t.shadow].busy = false;
        }
    }
    --s.in_flight;
    delete c;
}

std::string HexBytes(const u8* p, u32 n) {
    std::string out;
    for (u32 i = 0; i < n; ++i) {
        out += fmt::format("{:02x}", p[i]);
    }
    return out;
}

/// R against N, exact (no tolerance): per plane the texels that differ and the first of them (layer, row, column order). An equal check is then
/// equal_changed (R != S0: the original pass changed texels, the native pass made the same ones) or equal_unchanged (N == R == S0: nothing to prove).
} // namespace
// main r3.1: content hashes of each check's first image plane (R, N) by (view, seq), for the capture acceptance join with snapshot diffs
std::mutex g_rn_mutex;
std::map<std::pair<u32, u64>, std::pair<u64, u64>> g_rn_hash; ///< (g_rn_mutex) bounded
std::map<std::pair<u32, u64>, u64> g_s0_hash; ///< r3m3: S0 (the slot before the pass: after its clear) by (view, seq) (g_rn_mutex) bounded
u64 Hash64(const u8* p, u64 bytes) {
    u64 h = 1469598103934665603ull;
    const u64 words = bytes / 8;
    for (u64 i = 0; i < words; ++i) {
        u64 w;
        std::memcpy(&w, p + i * 8, 8);
        h = (h ^ w) * 1099511628211ull;
    }
    for (u64 i = words * 8; i < bytes; ++i) {
        h = (h ^ p[i]) * 1099511628211ull;
    }
    return h;
}
bool OutcheckS0Hash(u32 view, u64 seq, u64& s0) {
    std::scoped_lock lock{g_rn_mutex};
    const auto it = g_s0_hash.find({view, seq});
    if (it == g_s0_hash.end()) {
        return false;
    }
    s0 = it->second;
    return true;
}
bool OutcheckPlaneHashes(u32 view, u64 seq, u64& r, u64& n) {
    std::scoped_lock lock{g_rn_mutex};
    const auto it = g_rn_hash.find({view, seq});
    if (it == g_rn_hash.end()) {
        return false;
    }
    r = it->second.first, n = it->second.second;
    return true;
}
namespace {
void Compare(Check& c) {
    State& s = O();
    const auto t0 = std::chrono::steady_clock::now();
    vmaInvalidateAllocation(instance->GetAllocator(), c.allocation, 0, VK_WHOLE_SIZE);
    const u8* base = static_cast<const u8*>(c.mapped);
    bool same = true;
    std::vector<std::pair<std::string, u64>> texels;
    Diff first{};
    bool have_first = false;
    u64 compared = 0;
    if (!c.targets.empty() && !c.targets[0].is_buffer && c.targets[0].plane_count != 0 && (c.meta.view & 0x20000u) != 0) { // main r3.1 (the S1 slot checks)
        const Plane& p = c.targets[0].planes[0];
        const u64 hr = Hash64(base + p.offset, p.bytes), hn = Hash64(base + c.half + p.offset, p.bytes);
        std::scoped_lock lock{g_rn_mutex};
        g_rn_hash[{c.meta.view, c.meta.seq}] = {hr, hn};
        while (g_rn_hash.size() > 512) {
            g_rn_hash.erase(g_rn_hash.begin());
        }
        g_s0_hash[{c.meta.view, c.meta.seq}] = Hash64(base + 2 * c.half + p.offset, p.bytes);
        while (g_s0_hash.size() > 512) {
            g_s0_hash.erase(g_s0_hash.begin());
        }
    }
    for (const Saved& t : c.targets) {
        for (u32 k = 0; k < t.plane_count; ++k) {
            const Plane& p = t.planes[k];
            const u8* r = base + p.offset;
            const u8* n = base + c.half + p.offset;
            compared += p.bytes;
            if (std::memcmp(r, n, p.bytes) == 0) {
                continue;
            }
            if (t.is_buffer) { // C8f: what kind of difference (values, or their order only), and the multiset compare when the target asks for it
                const auto* rw = reinterpret_cast<const u32*>(r);
                const auto* nw = reinterpret_cast<const u32*>(n);
                const u64 count = p.bytes / 4;
                u32 segment = 0;
                for (u64 seg = 1; segment == 0; seg *= 2) {
                    if (SegmentsSameMultiset(rw, nw, count, seg)) {
                        segment = static_cast<u32>(std::min<u64>(seg, count));
                    }
                    if (seg >= count) {
                        break;
                    }
                }
                {
                    std::scoped_lock lock{s.mutex};
                    ++s.buffer_segments[segment];
                }
                if (t.ms_count != 0) { // C8f: exact outside the list range, one multiset inside it
                    const u64 a = std::min<u64>(t.ms_first, count), b = std::min<u64>(u64{t.ms_first} + t.ms_count, count);
                    if (std::memcmp(rw, nw, a * 4) == 0 && std::memcmp(rw + b, nw + b, (count - b) * 4) == 0) {
                        std::vector<u32> x(rw + a, rw + b), y(nw + a, nw + b);
                        std::sort(x.begin(), x.end());
                        std::sort(y.begin(), y.end());
                        if (x == y) {
                            s.multiset_equal_planes.fetch_add(1, std::memory_order_relaxed);
                            continue; // (equal under the target's compare)
                        }
                    }
                } else if (t.multiset != 0 && SegmentsSameMultiset(rw, nw, count, t.multiset)) {
                    s.multiset_equal_planes.fetch_add(1, std::memory_order_relaxed);
                    continue; // (equal under the target's compare)
                }
                { // C8f: the differing ranges of this plane, by the target's label
                    BufferDiff bd{.meta = c.meta, .label = t.label, .target = static_cast<u32>(&t - c.targets.data()), .view_id = t.view_id};
                    for (u64 i = 0; i < count; ++i) {
                        if (rw[i] == nw[i]) {
                            continue;
                        }
                        ++bd.differing;
                        if (!bd.ranges.empty() && i <= bd.ranges.back().second + 16) {
                            bd.ranges.back().second = i;
                        } else if (bd.ranges.size() < 8) {
                            bd.ranges.push_back({i, i});
                        } else {
                            bd.ranges.back().second = i; // (the eighth range runs to the end)
                        }
                    }
                    std::scoped_lock lock{s.mutex};
                    ++s.buffer_diffs_by_label[t.label];
                    s.buffer_diffs.push_back(std::move(bd));
                    while (s.buffer_diffs.size() > 32) {
                        s.buffer_diffs.pop_front();
                    }
                }
                if (!have_first) {
                    u64 differing = 0, first_at = 0, last_at = 0;
                    for (u64 i = 0; i < count; ++i) {
                        if (rw[i] != nw[i]) {
                            first_at = differing++ == 0 ? i : first_at;
                            last_at = i;
                        }
                    }
                    first.buffer = true, first.differing_dwords = differing, first.first_dword = first_at, first.last_dword = last_at;
                    first.multiset_segment = segment;
                }
            }
            same = false;
            u64 differing = 0;
            const u64 count = p.bytes / p.texel;
            for (u64 i = 0; i < count; ++i) {
                if (std::memcmp(r + i * p.texel, n + i * p.texel, p.texel) == 0) {
                    continue;
                }
                if (differing++ == 0 && !have_first) {
                    const u64 per_layer = u64{t.width} * t.height;
                    Diff d{.meta = c.meta, .view_id = t.view_id, .format = t.format, .stencil = p.aspect == vk::ImageAspectFlagBits::eStencil, .width = t.width,
                           .height = t.height, .layer = static_cast<u32>(i / per_layer), .x = static_cast<u32>(i % per_layer % t.width),
                           .y = static_cast<u32>(i % per_layer / t.width), .texel = std::min<u32>(p.texel, 16)};
                    d.buffer = first.buffer, d.differing_dwords = first.differing_dwords, d.first_dword = first.first_dword, d.last_dword = first.last_dword;
                    d.multiset_segment = first.multiset_segment; // (C8f: set just above for a buffer target)
                    std::memcpy(d.ref.data(), r + i * p.texel, d.texel);
                    std::memcpy(d.native.data(), n + i * p.texel, d.texel);
                    first = d;
                    have_first = true;
                }
            }
            texels.emplace_back(t.is_buffer ? std::string{"buffer"} : vk::to_string(t.format) + (p.aspect == vk::ImageAspectFlagBits::eStencil ? ".stencil" : ""), differing);
        }
    }
    // An equal check proves something only where the original pass changed its targets: the texels where R differs from S0 (the targets before it)
    u64 changed = 0;
    if (same || c.meta.control) { // (C8d: a control too: a miss proves something only where the original changed texels)
        for (const Saved& t : c.targets) {
            for (u32 k = 0; k < t.plane_count; ++k) {
                const Plane& p = t.planes[k];
                const u8* r = base + p.offset;
                const u8* s0 = base + 2 * c.half + p.offset;
                compared += p.bytes;
                if (std::memcmp(r, s0, p.bytes) == 0) {
                    continue;
                }
                const u64 count = p.bytes / p.texel;
                for (u64 i = 0; i < count; ++i) {
                    changed += std::memcmp(r + i * p.texel, s0 + i * p.texel, p.texel) != 0 ? 1 : 0;
                }
            }
        }
    }
    if (c.meta.tolerant != nullptr) { // C8 rev. 3 verification: every image plane, after the exact verdict (which stays as it is)
        for (const Saved& t : c.targets) {
            if (t.is_buffer) {
                continue;
            }
            for (u32 k = 0; k < t.plane_count; ++k) {
                const Plane& p = t.planes[k];
                const PlaneView v{.meta = &c.meta, .view_id = t.view_id, .format = static_cast<u32>(t.format), .stencil = p.aspect == vk::ImageAspectFlagBits::eStencil,
                                  .width = t.width, .height = t.height, .layers = t.layers, .texel = p.texel, .ref = base + p.offset,
                                  .native = base + c.half + p.offset, .before = base + 2 * c.half + p.offset,
                                  .exact_equal = std::memcmp(base + p.offset, base + c.half + p.offset, p.bytes) == 0};
                c.meta.tolerant(v);
            }
        }
    }
    s.bytes_compared.fetch_add(compared, std::memory_order_relaxed);
    s.checked.fetch_add(1, std::memory_order_relaxed);
    {
        const u32 slot = c.meta.control ? (!same ? 3u : changed != 0 ? 4u : 5u) : (!same ? 2u : changed != 0 ? 0u : 1u);
        std::scoped_lock lock{s.mutex};
        ++s.by_view[c.meta.view][slot];
    }
    if (c.meta.control) { // a positive control: never a real difference (caught iff N != R)
        (same ? s.control_missed : s.control_caught).fetch_add(1, std::memory_order_relaxed);
        if (same) {
            (changed != 0 ? s.control_missed_changed : s.control_missed_unchanged).fetch_add(1, std::memory_order_relaxed);
        }
    } else {
        (same ? s.equal : s.different).fetch_add(1, std::memory_order_relaxed);
        if (same) {
            (changed != 0 ? s.equal_changed : s.equal_unchanged).fetch_add(1, std::memory_order_relaxed);
            s.changed_texels.fetch_add(changed, std::memory_order_relaxed);
        }
        if (!same) {
            std::scoped_lock lock{s.mutex};
            for (const auto& [format, n] : texels) {
                s.diff_texels[format] += n;
            }
            if (have_first && s.first.size() < FirstDiffs) {
                for (const auto& [format, n] : texels) first.texels += n;
                s.first.push_back(first);
            }
        }
    }
    s.compare_us.fetch_add(static_cast<u64>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count()),
                           std::memory_order_relaxed);
}

/// The compare thread: waits for each check's last copy on the GPU (in hand-over order), then compares (or, aborted, only frees)
void CompareLoop() {
    Common::SetCurrentThreadName("vkb:Outcheck");
    State& s = O();
    for (;;) {
        Check* c = nullptr;
        {
            std::unique_lock lock{s.mutex};
            s.cv.wait(lock, [&] { return !s.queue.empty(); });
            c = s.queue.front();
            s.queue.pop_front();
        }
        Wait(c->value);
        if (c->aborted) {
            if (c->meta.verify_restored && c->meta.tolerant && c->value) {
                vmaInvalidateAllocation(instance->GetAllocator(),c->allocation,0,VK_WHOLE_SIZE);
                const auto* base=static_cast<const u8*>(c->mapped);
                for (const Saved& t:c->targets) if (!t.is_buffer) for (u32 k=0;k<t.plane_count;++k) {
                    const auto& p=t.planes[k];
                    const auto* r=base+p.offset;
                    c->meta.tolerant(PlaneView{.meta=&c->meta,.view_id=t.view_id,.format=static_cast<u32>(t.format),
                        .stencil=p.aspect==vk::ImageAspectFlagBits::eStencil,.width=t.width,.height=t.height,
                        .layers=t.layers,.texel=p.texel,.ref=r,.native=r+c->half,.before=r+2*c->half,
                        .exact_equal=std::memcmp(r,r+c->half,p.bytes)==0});
                }
            }
            std::scoped_lock lock{s.mutex};
            ++s.dropped[c->why != nullptr ? c->why : "aborted"];
        } else {
            Compare(*c);
        }
        Release(c);
    }
}
void Handoff(Check* c) {
    State& s = O();
    {
        std::scoped_lock lock{s.mutex};
        if (!s.worker) {
            s.worker = true;
            std::thread(CompareLoop).detach();
        }
        s.queue.push_back(c);
    }
    s.cv.notify_one();
}

/// A shadow image for `t` (s.mutex held): the free entry of the same view, format and extent; else a new one (a free entry of the same view that no longer
/// fits goes first, then, at the pool's size, the least recently used free entry). Over the budget (with `readback_more` the check's readback buffer), the least
/// recently used free entries go. `fresh`: its layout is still undefined (a new image, or one whose first save was never made). ~0u: none (`why`).
u32 ShadowFor(State& s, const Saved& t, u64 readback_more, bool& fresh, const char*& why) {
    u64 shadow_bytes = 0;
    for (u32 k = 0; k < t.plane_count; ++k) {
        shadow_bytes += t.planes[k].bytes;
    }
    u32 same_view = ~0u, oldest = ~0u;
    for (u32 i = 0; i < s.pool.size(); ++i) {
        Shadow& e = s.pool[i];
        if (e.busy || !e.image) {
            continue;
        }
        if (e.view_id == t.view_id && e.format == t.format && e.width == t.width && e.height == t.height && e.layers == t.layers) {
            e.busy = true;
            e.last_use = ++s.use_clock;
            fresh = e.fresh;
            return i;
        }
        if (e.view_id == t.view_id) {
            same_view = i;
        }
        if (oldest == ~0u || e.last_use < s.pool[oldest].last_use) {
            oldest = i;
        }
    }
    const auto retire = [&](u32 i) {
        Shadow& e = s.pool[i];
        Core::Vkb::RetireImage(e.image, e.allocation); // (free: its last check was compared, so the GPU is done with it)
        s.shadow_bytes -= e.bytes;
        e = Shadow{};
        s.shadows_retired.fetch_add(1, std::memory_order_relaxed);
    };
    if (same_view != ~0u) { // the view's identity or extent changed
        retire(same_view);
    }
    u32 slot = ~0u;
    for (u32 i = 0; i < s.pool.size() && slot == ~0u; ++i) {
        slot = !s.pool[i].image && !s.pool[i].busy ? i : ~0u;
    }
    if (slot == ~0u && s.pool.size() < PoolMax) {
        slot = static_cast<u32>(s.pool.size());
        s.pool.emplace_back();
    }
    if (slot == ~0u && oldest != ~0u && oldest != same_view) {
        retire(oldest);
        slot = oldest;
    }
    if (slot == ~0u) {
        why = "shadow_pool_full";
        return ~0u;
    }
    while (s.shadow_bytes + shadow_bytes + s.readback_bytes + readback_more > BudgetBytes()) { // the budget: the least recently used free entries go
        u32 victim = ~0u;
        for (u32 i = 0; i < s.pool.size(); ++i) {
            const Shadow& e = s.pool[i];
            if (e.image && !e.busy && (victim == ~0u || e.last_use < s.pool[victim].last_use)) {
                victim = i;
            }
        }
        if (victim == ~0u) {
            why = "memory_budget";
            return ~0u;
        }
        retire(victim);
    }
    const vk::ImageCreateInfo ci{.imageType = vk::ImageType::e2D,
                                 .format = t.format,
                                 .extent = {t.width, t.height, 1},
                                 .mipLevels = 1,
                                 .arrayLayers = t.layers,
                                 .samples = vk::SampleCountFlagBits::e1,
                                 .tiling = vk::ImageTiling::eOptimal,
                                 .usage = vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eTransferDst,
                                 .sharingMode = vk::SharingMode::eExclusive,
                                 .initialLayout = vk::ImageLayout::eUndefined};
    const VkImageCreateInfo ci_raw = static_cast<VkImageCreateInfo>(ci);
    const VmaAllocationCreateInfo alloc{.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    VkImage raw{};
    VmaAllocation allocation{};
    VmaAllocationInfo info{};
    if (vmaCreateImage(instance->GetAllocator(), &ci_raw, &alloc, &raw, &allocation, &info) != VK_SUCCESS) {
        why = "shadow_image_failed";
        return ~0u;
    }
    Shadow& e = s.pool[slot];
    e = {.image = vk::Image{raw}, .allocation = allocation, .view_id = t.view_id, .format = t.format, .width = t.width, .height = t.height, .layers = t.layers,
         .bytes = info.size, .last_use = ++s.use_clock, .busy = true, .fresh = true};
    s.shadow_bytes += info.size;
    s.shadows_made.fetch_add(1, std::memory_order_relaxed);
    // to the general layout in the save's own recording (its declared write), not as a pending transition: that would go with whichever job this thread
    // enqueues next (an open draw batch is flushed in front of the save). The notes PendTransition makes are made here.
    Core::Vkb::Coord::NoteImage(reinterpret_cast<u64>(static_cast<VkImage>(e.image)), static_cast<u32>(t.aspect));
    Core::Vkb::Coord::NoteImageLayout(reinterpret_cast<u64>(static_cast<VkImage>(e.image)), static_cast<u32>(vk::ImageLayout::eGeneral));
    fresh = true;
    return slot;
}

/// The copy description of one target (no side effects). False: `why`.
bool Describe(const Target& in, Saved& t, const char*& why) {
    if (in.gds) { // C8f: a range of the GDS stand-in
        if (in.size == 0 || (in.size & 3) != 0 || in.offset + in.size > (64u << 10) || (in.offset & 3) != 0) {
            why = "gds_range";
            return false;
        }
        t.is_buffer = true;
        t.multiset = 0;
        t.view_id = 0x6d5; // ("GDS")
        t.buf = GdsBuffer();
        t.buf_offset = in.offset;
        t.format = vk::Format::eR32Uint;
        t.width = static_cast<u32>(in.size / 4), t.height = 1, t.layers = 1;
        t.plane_count = 1;
        t.planes[0] = {.aspect = vk::ImageAspectFlagBits::eColor, .texel = 4};
        return true;
    }
    if (in.buffer != 0) { // C8f (F6): a buffer range, compared as dwords (texel 4, one row)
        Core::Vkb::BufferWindow w;
        if (in.size == 0 || (in.size & 3) != 0 || !Core::Vkb::BufferOfObject(in.buffer, in.offset, in.size, w)) {
            why = "buffer_unknown";
            return false;
        }
        if (!w.device) {
            why = "buffer_in_place"; // (the CPU may read it: a restore would race the engine)
            return false;
        }
        t.is_buffer = true;
        t.multiset = in.multiset_dwords;
        t.ms_first = in.multiset_first, t.ms_count = in.multiset_count;
        t.label = in.label;
        {
            const u64 dwords = in.size / 4;
            const u64 first = std::min<u64>(in.poison_first, dwords);
            t.poison_first = static_cast<u32>(first);
            t.poison_count = static_cast<u32>(std::min<u64>(in.poison_count, dwords - first));
        }
        t.view_id = in.buffer;
        t.buf = w.buffer;
        t.buf_offset = w.offset;
        t.format = vk::Format::eR32Uint;
        t.width = static_cast<u32>(in.size / 4), t.height = 1, t.layers = 1;
        t.plane_count = 1;
        t.planes[0] = {.aspect = vk::ImageAspectFlagBits::eColor, .texel = 4};
        return true;
    }
    Core::Vkb::ViewImage vi;
    if (!Core::Vkb::ViewImageFor(in.view_id, vi)) {
        why = "view_unknown";
        return false;
    }
    if (vi.samples != 1) {
        why = "target_msaa";
        return false;
    }
    const bool volume = vi.type == vk::ImageType::e3D; // r3g9: a 3D target (the AO history): all its depth slices, compared as layers
    if (vi.type != vk::ImageType::e2D && !volume) {
        why = "target_not_2d";
        return false;
    }
    if (vi.range.levelCount != 1 || vi.range.layerCount == 0) {
        why = "view_range";
        return false;
    }
    if (volume && (vi.is_depth || in.depth)) {
        why = "view_kind";
        return false;
    }
    if (vi.is_depth != in.depth) {
        why = "view_kind";
        return false;
    }
    t.view_id = in.view_id;
    t.image = vi.image;
    t.format = vi.format;
    t.mip = vi.range.baseMipLevel, t.layer = vi.range.baseArrayLayer, t.layers = vi.range.layerCount;
    t.width = vi.width, t.height = vi.height;
    t.volume = volume;
    if (volume) {
        t.layer = 0, t.layers = std::max(1u, vi.depth); // (ViewImageFor gives the depth at the view's mip)
        c_volume_targets.fetch_add(1, std::memory_order_relaxed);
    }
    t.plane_count = 0;
    if (!vi.is_depth) {
        const u32 texel = ColorTexel(vi.format);
        if (texel == 0) {
            why = "format_uncopyable";
            return false;
        }
        t.aspect = vk::ImageAspectFlagBits::eColor;
        t.planes[t.plane_count++] = {.aspect = vk::ImageAspectFlagBits::eColor, .texel = texel};
        return true;
    }
    u32 depth = 0;
    switch (vi.format) {
    case vk::Format::eD16Unorm: depth = 2; break;
    case vk::Format::eD32Sfloat: case vk::Format::eD32SfloatS8Uint: depth = 4; break;
    default: why = "format_uncopyable"; return false;
    }
    t.aspect = vk::ImageAspectFlagBits::eDepth;
    t.planes[t.plane_count++] = {.aspect = vk::ImageAspectFlagBits::eDepth, .texel = depth};
    if (vi.has_stencil) {
        t.aspect |= vk::ImageAspectFlagBits::eStencil;
        t.planes[t.plane_count++] = {.aspect = vk::ImageAspectFlagBits::eStencil, .texel = 1};
    }
    return true;
}
} // namespace

Check* Begin(std::span<const Target> targets, const Meta& meta, const char*& why) {
    State& s = O();
    const auto skip = [&](const char* reason) -> Check* {
        why = reason;
        Skip(reason);
        return nullptr;
    };
    if (instance == nullptr || !Ready()) {
        return skip("stream_not_ready");
    }
    if (targets.empty()) {
        return skip("no_targets");
    }
    if (meta.poison && std::any_of(targets.begin(), targets.end(), [](const Target& t) { return t.buffer == 0 || t.gds; })) {
        return skip("poison_target_kind"); // (C8f: poison is defined for engine buffer targets only: never an image, never a GDS counter range)
    }
    auto c = std::make_unique<Check>();
    c->meta = meta;
    u64 at = 0;
    for (const Target& in : targets) {
        Saved t;
        const char* reason = nullptr;
        if (!Describe(in, t, reason)) {
            return skip(reason);
        }
        for (u32 k = 0; k < t.plane_count; ++k) {
            Plane& p = t.planes[k];
            p.bytes = u64{t.width} * t.height * t.layers * p.texel;
            p.offset = at;
            at += (p.bytes + 255) & ~255ull; // (buffer offsets of depth / stencil copies: a multiple of 4; of colour: of the texel size)
        }
        c->targets.push_back(t);
    }
    c->half = at;
    const bool any_buffer = std::any_of(c->targets.begin(), c->targets.end(), [](const Saved& t) { return t.is_buffer; });
    c->bytes = (any_buffer ? 4 : 3) * at; // R, N, S0 (C8f: S1, the buffer targets' saved copy)
    VkBufferCreateInfo bci{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = c->bytes,
                                 .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT, .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    instance->ShareBuffer(bci);
    std::unique_lock lock{s.mutex};
    // Two additional standalone omission images for the distinct 48/1527
    // draws or the worker omissions from two simultaneous light views.
    // PoolMax and the byte budget still guard every allocation below.
    static const bool worker_omissions = [] {
        const char* mode = std::getenv("TLG_SHADOW_PACKED_PROBE");
        return mode && (std::strcmp(mode, "unlearned") == 0 || std::strcmp(mode, "versions") == 0);
    }();
    const bool section = c->meta.control && (c->meta.view==0x6f003u || c->meta.view==0x6f004u ||
        (worker_omissions && (c->meta.view==0x6f001u || c->meta.view==0x6f002u)));
    // Bound first-use comparisons separately. PoolMax and the byte limit
    // still apply to every image, including concurrent light views.
    const bool serial = meta.verify_restored && meta.keep_reference &&
                        (meta.view==0x6d000u || meta.view==0x6d001u);
    const bool materials = meta.control && meta.keep_reference &&
                           (meta.view==0x6e000u || meta.view==0x6e001u);
    // Two lights can each contribute an ordinary and a material check
    // while prior copies retire. Leave four more slots for startup.
    const u32 limit = serial ? (meta.tag ? PoolMax : 12u) :
                      materials ? 10u : PendingMax + (section ? 2u : 0u);
    if (s.in_flight >= limit) {
        lock.unlock();
        return skip("checks_in_flight");
    }
    u32 taken = 0;
    for (; taken < c->targets.size(); ++taken) {
        if (c->targets[taken].is_buffer) {
            continue; // (C8f: no shadow image)
        }
        const char* reason = nullptr;
        bool fresh = false;
        const u32 slot = ShadowFor(s, c->targets[taken], c->bytes, fresh, reason);
        if (slot == ~0u) {
            for (u32 i = 0; i < taken; ++i) {
                if (!c->targets[i].is_buffer) {
                    s.pool[c->targets[i].shadow].busy = false;
                }
            }
            lock.unlock();
            return skip(reason);
        }
        c->targets[taken].shadow = slot;
        c->targets[taken].shadow_image = s.pool[slot].image;
        c->targets[taken].fresh = fresh;
    }
    s.readback_bytes += c->bytes;
    ++s.in_flight;
    NoteHighWater(s);
    lock.unlock();
    VmaAllocationCreateInfo alloc{};
    alloc.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
    alloc.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
    VmaAllocationInfo info{};
    if (vmaCreateBuffer(instance->GetAllocator(), &bci, &alloc, &c->buffer, &c->allocation, &info) != VK_SUCCESS || info.pMappedData == nullptr) {
        if (c->buffer != VK_NULL_HANDLE) {
            vmaDestroyBuffer(instance->GetAllocator(), c->buffer, c->allocation);
        }
        c->buffer = VK_NULL_HANDLE;
        Release(c.release()); // (no copy was made: nothing is in flight)
        return skip("readback_buffer_failed");
    }
    c->mapped = info.pMappedData;
    {
        std::scoped_lock relock{s.mutex};
        for (const Saved& t : c->targets) {
            if (!t.is_buffer) {
                s.pool[t.shadow].fresh = false; // (the save below moves a fresh one to the general layout first)
            }
        }
    }
    s.begun.fetch_add(1, std::memory_order_relaxed);
    if (meta.control) {
        s.control_run.fetch_add(1, std::memory_order_relaxed);
    }
    Check* out = c.release();
    if (static std::atomic<u32> logged{0}; (out->meta.view & 0x60000u) == 0x60000u && logged.fetch_add(1) < 6) { // main r3m1 diagnosis
        for (const Saved& t : out->targets) {
            LOG_WARNING(Render_Vulkan, "c8diag outcheck begin view {:#x} image {:#x} layer {} layers {} {}x{} fmt {} queue {}", t.view_id,
                     reinterpret_cast<u64>(static_cast<VkImage>(t.image)), t.layer, t.layers, t.width, t.height, vk::to_string(t.format), out->meta.queue);
        }
    }
    Put(*out, Step::Save);
    return out;
}

void Reference(Check* check) {
    Put(*check, Step::Reference);
}

void Finish(Check* check) {
    Put(*check, Step::Finish);
}

void Abort(Check* check, const char* why) {
    check->aborted = true;
    check->why = why;
    Put(*check, Step::Abort);
}

void Skip(const char* why) {
    State& s = O();
    std::scoped_lock lock{s.mutex};
    ++s.skipped[why != nullptr ? why : "unknown"];
}

nlohmann::json Report() {
    State& s = O();
    const auto v = [](const std::atomic<u64>& a) { return a.load(std::memory_order_relaxed); };
    std::scoped_lock lock{s.mutex};
    nlohmann::json first = nlohmann::json::array();
    for (const Diff& d : s.first) {
        first.push_back({{"frame", d.meta.frame},
                         {"view", d.meta.view},
                         {"instance", d.meta.seq},
                         {"target_view_id", d.view_id},
                         {"format", vk::to_string(d.format) + (d.stencil ? ".stencil" : "")},
                         {"extent", fmt::format("{}x{}", d.width, d.height)},
                         {"layer", d.layer},
                         {"texels", d.texels},
                         {"x", d.x},
                         {"y", d.y},
                         {"ref", HexBytes(d.ref.data(), d.texel)},
                         {"native", HexBytes(d.native.data(), d.texel)}});
        if (d.buffer) {
            first.back()["buffer"] = {{"differing_dwords", d.differing_dwords}, {"first_dword", d.first_dword}, {"last_dword", d.last_dword},
                                      {"multiset_segment_dwords", d.multiset_segment}};
        }
    }
    u32 shadows = 0;
    for (const Shadow& e : s.pool) {
        shadows += e.image ? 1 : 0;
    }
    const u64 dropped_total = [&] {
        u64 n = 0;
        for (const auto& [why, count] : s.dropped) {
            n += count;
        }
        return n;
    }();
    return {{"volume_targets", v(c_volume_targets)}, {"instances", {{"begun", v(s.begun)}, {"checked", v(s.checked)}, {"pending", s.in_flight}, {"dropped", dropped_total}}},
            {"equal", v(s.equal)},
            {"equal_changed", v(s.equal_changed)},
            {"equal_unchanged", v(s.equal_unchanged)},
            {"changed_texels", v(s.changed_texels)},
            {"different", v(s.different)},
            {"different_texels_by_format", s.diff_texels},
            {"first_differences", first},
            {"controls", {{"run", v(s.control_run)}, {"caught", v(s.control_caught)}, {"missed", v(s.control_missed)},
                          {"missed_original_changed", v(s.control_missed_changed)}, {"missed_original_unchanged", v(s.control_missed_unchanged)}}},
            {"by_view", [&] {
                 nlohmann::json j = nlohmann::json::object();
                 for (const auto& [view, n] : s.by_view) {
                     j[std::to_string(view)] = {{"equal_changed", n[0]}, {"equal_unchanged", n[1]}, {"different", n[2]}, {"control_caught", n[3]},
                                                {"control_missed_original_changed", n[4]}, {"control_missed_original_unchanged", n[5]}};
                 }
                 return j;
             }()},
            {"buffer_differences_by_multiset_segment", [&] {
                 nlohmann::json j = nlohmann::json::object();
                 for (const auto& [seg, n] : s.buffer_segments) {
                     j[std::to_string(seg)] = n;
                 }
                 return j;
             }()},
            {"buffer_planes_equal_as_multiset", v(s.multiset_equal_planes)},
            {"buffer_differences_by_label", [&] {
                 nlohmann::json j = nlohmann::json::object();
                 for (const auto& [label, n] : s.buffer_diffs_by_label) {
                     j[std::to_string(label)] = n;
                 }
                 return j;
             }()},
            {"buffer_differences_last", [&] {
                 nlohmann::json j = nlohmann::json::array();
                 for (const BufferDiff& d : s.buffer_diffs) {
                     nlohmann::json ranges = nlohmann::json::array();
                     for (const auto& [a, b] : d.ranges) {
                         ranges.push_back({a, b});
                     }
                     j.push_back({{"frame", d.meta.frame}, {"view", d.meta.view}, {"instance", d.meta.seq}, {"control", d.meta.control}, {"label", d.label},
                                  {"target", d.target}, {"view_id", d.view_id}, {"differing_dwords", d.differing}, {"ranges", ranges}});
                 }
                 return j;
             }()},
            {"skipped_by_reason", s.skipped},
            {"dropped_by_reason", s.dropped},
            {"bytes_copied", v(s.bytes_copied)},
            {"bytes_copied_s0_readback", v(s.s0_bytes)},
            {"bytes_compared", v(s.bytes_compared)},
            {"compare_us", v(s.compare_us)},
            {"memory", {{"shadow_images", shadows}, {"shadow_bytes", s.shadow_bytes}, {"readback_bytes", s.readback_bytes}, {"high_water_bytes", s.high_water},
                        {"budget_bytes", BudgetBytes()}, {"shadows_made", v(s.shadows_made)}, {"shadows_retired", v(s.shadows_retired)}}}};
}
// ------------------------------------------------------------------------------------------------ C8 rev. 3 verification: snapshots
namespace {
struct Snap {
    Saved t;               ///< the source as resolved at Take; t.shadow / t.shadow_image: the pool entry holding the copy
    u64 last_value{};      ///< the timeline value of the last job that used it (recorded where the job is recorded)
    u32 pending{};         ///< its jobs made and not recorded yet
    bool dropped{};
    bool taken{true};      ///< its Take job was made (a reservation: false until SnapshotTakeInto); a Put from an untaken snapshot copies nothing
    bool fresh{};          ///< a reservation: the pool image's layout is still undefined (the Take moves it)
};
std::map<u64, Snap> snaps;  ///< (O().mutex)
u64 next_snap = 1;          ///< (O().mutex)
} // namespace
std::atomic<u64> c_attach_unfilled{0};
std::array<std::atomic<u64>, 2> c_attach_unfilled_by{}; ///< 0: Reference (L), 1: Finish (native end)
std::atomic<u64> c_attach_ref_before{0};
std::atomic<u64> c_attach_deferred{0}, c_attach_late_recorded{0}; ///< main r3.1: L releases deferred to a Reference job recorded after Finish; done ///< a Reference step recorded while its check had no L attached yet
void ReleaseAttached(Check& c, u64 value) {
    State& s = O();
    std::scoped_lock lock{s.mutex};
    for (u32 w = 0; w < 2; ++w) {
        if (c.attach_handle[w] == 0) {
            continue;
        }
        if (w == 0 && !c.attach_done[0] && c.reference_put) { // main r3.1: the Reference job is still to be recorded (prerecordable): release it then
            c.release_deferred = true, c.release_value = value;
            c_attach_deferred.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        if (auto it = snaps.find(c.attach_handle[w]); it != snaps.end()) {
            it->second.last_value = std::max(it->second.last_value, value);
            --it->second.pending;
            if (!c.attach_done[w]) {
                it->second.taken = false; // (never filled: an aborted check; a diff or put of it reports untaken)
                c_attach_unfilled.fetch_add(1, std::memory_order_relaxed);
                c_attach_unfilled_by[w].fetch_add(1, std::memory_order_relaxed);
            }
        }
        c.attach_handle[w] = 0, c.attach_image[w] = vk::Image{};
    }
}
void ReferenceAttachRecorded(Check& c) {
    State& s = O();
    std::scoped_lock lock{s.mutex};
    c.attach_done[0] = true;
    if (!c.release_deferred) {
        return;
    }
    if (auto it = snaps.find(c.attach_handle[0]); it != snaps.end()) { // (the Finish value bounds it: the Reference copy runs before Finish on the GPU)
        it->second.last_value = std::max(it->second.last_value, c.release_value);
        --it->second.pending;
    }
    c.release_deferred = false;
    c.attach_handle[0] = 0, c.attach_image[0] = vk::Image{};
    c_attach_late_recorded.fetch_add(1, std::memory_order_relaxed);
}
bool AttachSnapshot(Check* c, bool at_finish, u64 handle, const char*& why) {
    State& s = O();
    if (c == nullptr || c->targets.empty() || c->targets[0].is_buffer) {
        why = "attach_no_image_target";
        return false;
    }
    const u32 w = at_finish ? 1u : 0u;
    std::scoped_lock lock{s.mutex};
    const auto it = snaps.find(handle);
    if (it == snaps.end() || it->second.taken || c->attach_handle[w] != 0) {
        why = it == snaps.end() ? "attach_unknown" : it->second.taken ? "attach_taken_twice" : "attach_slot_busy";
        return false;
    }
    const Saved& t = c->targets[0];
    const Saved& e = it->second.t;
    if (e.image != t.image || e.format != t.format || e.width != t.width || e.height != t.height || e.layers != t.layers) {
        why = "attach_shape_differs";
        return false;
    }
    it->second.taken = true;
    ++it->second.pending;
    c->attach_handle[w] = handle, c->attach_image[w] = e.shadow_image, c->attach_fresh[w] = it->second.fresh;
    it->second.fresh = false;
    return true;
}
namespace {
/// r3g9: reservations freed before their Take was made (the consumer used and dropped them first: its Put copied nothing), so a late Take can say so
std::deque<u64> freed_untaken; ///< (O().mutex) bounded
std::deque<u64> put_untaken;   ///< r3g10 (O().mutex) bounded: snapshots a Put ran from before their Take
std::atomic<u64> c_snap_taken{0}, c_snap_put{0}, c_snap_refused{0}, c_snap_freed{0}, c_snap_unrecorded{0}, c_snap_reserved{0}, c_snap_put_untaken{0},
    c_snap_cleared{0};
/// Frees dropped snapshots whose GPU work is done (O().mutex held)
void FreeSnaps(State& s) {
    const u64 done = CompletedValue();
    for (auto it = snaps.begin(); it != snaps.end();) {
        if (it->second.dropped && it->second.pending == 0 && it->second.last_value <= done) {
            if (!it->second.taken) {
                freed_untaken.push_back(it->first);
                if (freed_untaken.size() > 256) {
                    freed_untaken.pop_front();
                }
            }
            s.pool[it->second.t.shadow].busy = false;
            c_snap_freed.fetch_add(1, std::memory_order_relaxed);
            it = snaps.erase(it);
        } else {
            ++it;
        }
    }
}
struct SnapJob final : Job {
    u64 handle{};
    bool take{};            ///< take: engine image -> snapshot; else snapshot -> `dst`
    Saved src, dst;         ///< take: src = the engine's, dst = the snapshot's entry; put: src = the snapshot's, dst = the engine's target
    bool fresh{};
    s32 dx{}, dy{};
    u32 rx{}, ry{}, rw{}, rh{}; ///< r3g13: a put limited to this rectangle of the destination (rw 0: the whole image, shifted by dx / dy as before)
    bool ran{};
    void Run(vk::CommandBuffer cmd) override {
        ran = true;
        if (!take) { // a Put from a reserved snapshot whose Take was never made (the legacy run did not happen): nothing to copy
            State& s = O();
            std::scoped_lock lock{s.mutex};
            const auto it = snaps.find(handle);
            if (it == snaps.end() || !it->second.taken) {
                c_snap_put_untaken.fetch_add(1, std::memory_order_relaxed);
                put_untaken.push_back(handle); // r3g10: this Put ran before its Take in stream order (the consumer saw no legacy contents)
                if (put_untaken.size() > 256) {
                    put_untaken.pop_front();
                }
                if (it != snaps.end()) {
                    --it->second.pending;
                }
                return;
            }
        }
        const vk::Image from = take ? src.image : src.shadow_image, to = take ? dst.shadow_image : dst.image;
        Hazard(cmd, {ImageUse(from, false), ImageUse(to, true)});
        if (fresh) {
            const vk::ImageMemoryBarrier2 to_general{.srcStageMask = vk::PipelineStageFlagBits2::eNone, .srcAccessMask = vk::AccessFlagBits2::eNone,
                                                     .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
                                                     .dstAccessMask = vk::AccessFlagBits2::eTransferWrite | vk::AccessFlagBits2::eTransferRead,
                                                     .oldLayout = vk::ImageLayout::eUndefined, .newLayout = vk::ImageLayout::eGeneral, .image = to,
                                                     .subresourceRange = {src.aspect, 0, 1, 0, src.layers}};
            cmd.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &to_general});
        }
        const u32 ax = static_cast<u32>(std::abs(dx)), ay = static_cast<u32>(std::abs(dy));
        if (!take && rw != 0) { // r3g13: only the rectangle (its source shifted by dx / dy, clipped to the image); the rest of the target is left as it is
            const s64 W = src.width, H = src.height;
            const s64 x0 = std::max<s64>({rx, dx, 0}), x1 = std::min<s64>({s64{rx} + rw, W, W + dx});
            const s64 y0 = std::max<s64>({ry, dy, 0}), y1 = std::min<s64>({s64{ry} + rh, H, H + dy});
            if (x1 > x0 && y1 > y0) {
                const vk::ImageCopy region{.srcSubresource = {src.aspect, 0, 0, src.layers},
                                           .srcOffset = {static_cast<s32>(x0 - dx), static_cast<s32>(y0 - dy), 0},
                                           .dstSubresource = EngineLayers(dst, dst.aspect),
                                           .dstOffset = {static_cast<s32>(x0), static_cast<s32>(y0), 0},
                                           .extent = {static_cast<u32>(x1 - x0), static_cast<u32>(y1 - y0), EngineDepth(src)}};
                cmd.copyImage(from, vk::ImageLayout::eGeneral, to, vk::ImageLayout::eGeneral, region);
            }
        } else if (ax < src.width && ay < src.height) {
            const vk::ImageSubresourceLayers engine_take = EngineLayers(src, src.aspect), ours{src.aspect, 0, 0, src.layers},
                engine_put = EngineLayers(dst, dst.aspect);
            const vk::ImageCopy region{.srcSubresource = take ? engine_take : ours,
                                       .srcOffset = {dx < 0 ? static_cast<s32>(ax) : 0, dy < 0 ? static_cast<s32>(ay) : 0, 0},
                                       .dstSubresource = take ? ours : engine_put,
                                       .dstOffset = {dx > 0 ? dx : 0, dy > 0 ? dy : 0, 0},
                                       .extent = {src.width - ax, src.height - ay, EngineDepth(src)}};
            cmd.copyImage(from, vk::ImageLayout::eGeneral, to, vk::ImageLayout::eGeneral, region);
        }
        const u64 value = RecordingValue(); // (never recorded ahead: the exact value)
        State& s = O();
        std::scoped_lock lock{s.mutex};
        if (auto it = snaps.find(handle); it != snaps.end()) {
            it->second.last_value = std::max(it->second.last_value, value);
            --it->second.pending;
        }
    }
    ~SnapJob() override {
        if (!ran) { // (the stream went away: the entry stays busy; counted)
            c_snap_unrecorded.fetch_add(1, std::memory_order_relaxed);
        }
    }
};
// Job::queue is captured at construction. Each caller must already be
// in the requested queue scope when it creates the job, even for a
// standalone take on the scene thread. TagQueue keeps that original tag.
void PutSnapJob(std::unique_ptr<SnapJob> job) {
    job->work = Work::Other;
    static const bool prerec = [] { const char* e = std::getenv("TLG_C8_SNAP_PRERECORD"); return e != nullptr && e[0] == '1'; }();
    job->no_prerecord = !(prerec && job->take); // main r3m1 diagnosis: a take prerecordable like the outcheck's Save / Reference copies
    if (Core::Vkb::Coord::DeclareOn()) { // main r3m1: what it touches, as the outcheck's copies declare theirs (pending work on these images goes first)
        const vk::Image from = job->take ? job->src.image : job->src.shadow_image, to = job->take ? job->dst.shadow_image : job->dst.image;
        job->declared = std::make_unique<std::vector<Use>>(std::vector<Use>{ImageUse(from, false), ImageUse(to, true)});
    }
    Enqueue(std::move(job));
}
} // namespace

u64 SnapshotTake(u64 view_id, bool depth, u32 queue, const char*& why) {
    State& s = O();
    if (instance == nullptr || !Ready()) {
        why = "stream_not_ready";
        c_snap_refused.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    Saved t;
    if (!Describe(Target{.view_id = view_id, .depth = depth}, t, why) || t.is_buffer) {
        c_snap_refused.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    if (static std::atomic<u32> logged{0}; t.view_id != 0 && logged.fetch_add(1) < 6) { // main r3m1 diagnosis
        LOG_WARNING(Render_Vulkan, "c8diag snapshot take view {:#x} image {:#x} layer {} layers {} {}x{} fmt {} queue {}", t.view_id,
                 reinterpret_cast<u64>(static_cast<VkImage>(t.image)), t.layer, t.layers, t.width, t.height, vk::to_string(t.format), queue);
    }
    const Core::Vkb::QueueScope scope{queue};
    auto job = std::make_unique<SnapJob>();
    u64 handle = 0;
    {
        std::scoped_lock lock{s.mutex};
        FreeSnaps(s);
        bool fresh = false;
        const u32 slot = ShadowFor(s, t, 0, fresh, why);
        if (slot == ~0u) {
            c_snap_refused.fetch_add(1, std::memory_order_relaxed);
            return 0;
        }
        Snap e;
        e.t = t;
        e.t.shadow = slot, e.t.shadow_image = s.pool[slot].image;
        e.pending = 1;
        s.pool[slot].fresh = false;
        handle = next_snap++;
        job->src = t, job->dst = e.t, job->fresh = fresh;
        snaps.emplace(handle, std::move(e));
        NoteHighWater(s);
    }
    job->handle = handle, job->take = true;
    PutSnapJob(std::move(job));
    c_snap_taken.fetch_add(1, std::memory_order_relaxed);
    return handle;
}
u64 SnapshotReserve(u64 view_id, bool depth, const char*& why) {
    State& s = O();
    if (instance == nullptr || !Ready()) {
        why = "stream_not_ready";
        c_snap_refused.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    Saved t;
    if (!Describe(Target{.view_id = view_id, .depth = depth}, t, why) || t.is_buffer) {
        c_snap_refused.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    std::scoped_lock lock{s.mutex};
    FreeSnaps(s);
    bool fresh = false;
    const u32 slot = ShadowFor(s, t, 0, fresh, why);
    if (slot == ~0u) {
        c_snap_refused.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    Snap e;
    e.t = t;
    e.t.shadow = slot, e.t.shadow_image = s.pool[slot].image;
    e.taken = false, e.fresh = fresh;
    s.pool[slot].fresh = false;
    const u64 handle = next_snap++;
    snaps.emplace(handle, std::move(e));
    NoteHighWater(s);
    c_snap_reserved.fetch_add(1, std::memory_order_relaxed);
    return handle;
}
bool SnapshotPutRanUntaken(u64 handle) {
    State& s = O();
    std::scoped_lock lock{s.mutex};
    return std::find(put_untaken.begin(), put_untaken.end(), handle) != put_untaken.end();
}
bool SnapshotTakeInto(u64 handle, u64 view_id, bool depth, u32 queue, const char*& why) {
    State& s = O();
    Saved t;
    if (!Describe(Target{.view_id = view_id, .depth = depth}, t, why) || t.is_buffer) {
        c_snap_refused.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    const Core::Vkb::QueueScope scope{queue};
    auto job = std::make_unique<SnapJob>();
    {
        std::scoped_lock lock{s.mutex};
        const auto it = snaps.find(handle);
        // (P, r3p8) a reservation the consumer already used and dropped is still filled while its entry lives: the light mask runs on the render thread
        // and can reach its Put and drop on the CPU before the worker reaches this (sv7ds: reservation_unknown 62, legacy_not_taken 186); the Put job sits
        // later in stream order than this Take, so filling it now still serves that Put. Only a freed entry (gone from `snaps`) or a second fill is refused.
        if (it == snaps.end() || it->second.taken) {
            // r3g9: a reservation freed untaken: the consumer reached its Put (and dropped it) before the legacy run's Take was made, so the consumer's
            // dual run is earlier in stream order than the S1 unit that fills the slot (an ordering fact about the consumer, not a lifetime bug)
            const bool consumer_first = it == snaps.end() && std::find(freed_untaken.begin(), freed_untaken.end(), handle) != freed_untaken.end();
            why = it != snaps.end() ? "reservation_taken_twice" : consumer_first ? "reservation_freed_consumer_first" : "reservation_freed";
            c_snap_refused.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        const Saved& e = it->second.t;
        if (e.image != t.image || e.format != t.format || e.width != t.width || e.height != t.height || e.layers != t.layers) {
            why = "reservation_shape_differs";
            c_snap_refused.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        it->second.taken = true;
        ++it->second.pending;
        job->src = t, job->dst = e, job->fresh = it->second.fresh;
    }
    job->handle = handle, job->take = true;
    PutSnapJob(std::move(job));
    c_snap_taken.fetch_add(1, std::memory_order_relaxed);
    return true;
}
namespace {
struct ClearJob final : Job {
    Saved t;
    float depth{};
    void Run(vk::CommandBuffer cmd) override {
        Hazard(cmd, {ImageUse(t.image, true)});
        const vk::ImageSubresourceRange range{vk::ImageAspectFlagBits::eDepth, t.mip, 1, t.layer, t.layers};
        cmd.clearDepthStencilImage(t.image, vk::ImageLayout::eGeneral, vk::ClearDepthStencilValue{depth, 0}, range);
    }
};
} // namespace
bool ImageClearDepth(u64 view_id, float depth, u32 queue, const char*& why) {
    Saved t;
    if (!Describe(Target{.view_id = view_id, .depth = true}, t, why) || t.is_buffer) {
        c_snap_refused.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    const Core::Vkb::QueueScope scope{queue};
    auto job = std::make_unique<ClearJob>();
    job->t = t, job->depth = depth;
    job->work = Work::Other;
    Enqueue(std::move(job));
    c_snap_cleared.fetch_add(1, std::memory_order_relaxed);
    return true;
}
bool SnapshotPut(u64 handle, u64 view_id, bool depth, s32 dx, s32 dy, u32 queue, const char*& why) {
    return SnapshotPutRect(handle, view_id, depth, dx, dy, 0, 0, 0, 0, queue, why);
}
bool SnapshotPutRect(u64 handle, u64 view_id, bool depth, s32 dx, s32 dy, u32 rx, u32 ry, u32 rw, u32 rh, u32 queue, const char*& why) {
    State& s = O();
    Saved t;
    if (!Describe(Target{.view_id = view_id, .depth = depth}, t, why) || t.is_buffer) {
        c_snap_refused.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    const Core::Vkb::QueueScope scope{queue};
    auto job = std::make_unique<SnapJob>();
    {
        std::scoped_lock lock{s.mutex};
        const auto it = snaps.find(handle);
        if (it == snaps.end() || it->second.dropped) {
            why = "snapshot_unknown";
            c_snap_refused.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        const Saved& src = it->second.t;
        if (src.format != t.format || src.width != t.width || src.height != t.height || src.layers != t.layers || src.aspect != t.aspect) {
            why = "snapshot_shape_differs";
            c_snap_refused.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        ++it->second.pending;
        job->src = src, job->dst = t;
    }
    job->handle = handle, job->take = false, job->dx = dx, job->dy = dy;
    job->rx = rx, job->ry = ry, job->rw = rh != 0 ? rw : 0, job->rh = rh;
    PutSnapJob(std::move(job));
    c_snap_put.fetch_add(1, std::memory_order_relaxed);
    return true;
}
// r3g13: a depth rectangle filled with one value (the slot-only clear controls): a staging buffer of the value copied into the rectangle
namespace {
struct FillBuffer {
    VkBuffer buffer{VK_NULL_HANDLE};
    VmaAllocation allocation{};
    u64 value{}; ///< the timeline value of the copy that read it (0: not recorded yet)
};
std::vector<FillBuffer> fill_buffers; ///< (O().mutex) freed once the GPU passed them
struct FillJob final : Job {
    Saved t;
    VkBuffer buffer{};
    u32 rx{}, ry{}, rw{}, rh{};
    u64 index{};
    void Run(vk::CommandBuffer cmd) override {
        Hazard(cmd, {ImageUse(t.image, true)});
        const vk::BufferImageCopy region{.bufferOffset = 0, .bufferRowLength = 0, .bufferImageHeight = 0, .imageSubresource = EngineLayers(t, vk::ImageAspectFlagBits::eDepth),
                                         .imageOffset = {static_cast<s32>(rx), static_cast<s32>(ry), 0}, .imageExtent = {rw, rh, EngineDepth(t)}};
        cmd.copyBufferToImage(vk::Buffer{buffer}, t.image, vk::ImageLayout::eGeneral, region);
        const u64 value = RecordingValue();
        State& s = O();
        std::scoped_lock lock{s.mutex};
        for (FillBuffer& f : fill_buffers) {
            if (f.buffer == buffer) {
                f.value = value;
            }
        }
    }
};
} // namespace
bool ImageFillDepthRect(u64 view_id, float depth, u32 rx, u32 ry, u32 rw, u32 rh, u32 queue, const char*& why) {
    State& s = O();
    if (instance == nullptr || !Ready()) {
        why = "stream_not_ready";
        return false;
    }
    Saved t;
    if (!Describe(Target{.view_id = view_id, .depth = true}, t, why) || t.is_buffer) {
        return false;
    }
    rw = rx < t.width ? std::min(rw, t.width - rx) : 0, rh = ry < t.height ? std::min(rh, t.height - ry) : 0;
    if (rw == 0 || rh == 0) {
        why = "fill_rect_empty";
        return false;
    }
    const bool d16 = t.format == vk::Format::eD16Unorm;
    const u64 texel = d16 ? 2 : 4, bytes = u64{rw} * rh * t.layers * texel;
    const Core::Vkb::QueueScope scope{queue};
    auto job = std::make_unique<FillJob>();
    {
        std::scoped_lock lock{s.mutex};
        const u64 done = CompletedValue();
        for (auto it = fill_buffers.begin(); it != fill_buffers.end();) { // (the ones the GPU passed)
            if (it->value != 0 && it->value <= done) {
                vmaDestroyBuffer(instance->GetAllocator(), it->buffer, it->allocation);
                it = fill_buffers.erase(it);
            } else {
                ++it;
            }
        }
        VkBufferCreateInfo bci{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = bytes, .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT};
        instance->ShareBuffer(bci);
        VmaAllocationCreateInfo alloc{};
        alloc.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
        alloc.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
        VmaAllocationInfo info{};
        FillBuffer f;
        if (vmaCreateBuffer(instance->GetAllocator(), &bci, &alloc, &f.buffer, &f.allocation, &info) != VK_SUCCESS || info.pMappedData == nullptr) {
            why = "fill_buffer_failed";
            return false;
        }
        u8* p = static_cast<u8*>(info.pMappedData);
        if (d16) {
            const u16 v = static_cast<u16>(std::clamp(depth, 0.0f, 1.0f) * 65535.0f + 0.5f);
            for (u64 i = 0; i < bytes / 2; ++i) {
                std::memcpy(p + i * 2, &v, 2);
            }
        } else {
            for (u64 i = 0; i < bytes / 4; ++i) {
                std::memcpy(p + i * 4, &depth, 4);
            }
        }
        vmaFlushAllocation(instance->GetAllocator(), f.allocation, 0, VK_WHOLE_SIZE);
        fill_buffers.push_back(f);
        job->t = t, job->buffer = f.buffer, job->rx = rx, job->ry = ry, job->rw = rw, job->rh = rh;
    }
    job->work = Work::Other;
    job->no_prerecord = true;
    Enqueue(std::move(job));
    c_snap_cleared.fetch_add(1, std::memory_order_relaxed);
    return true;
}
bool SnapshotSameImage(u64 handle, u64 view_id, bool depth) {
    State& s = O();
    Saved t;
    const char* why = nullptr;
    if (!Describe(Target{.view_id = view_id, .depth = depth}, t, why) || t.is_buffer) {
        return false;
    }
    std::scoped_lock lock{s.mutex};
    const auto it = snaps.find(handle);
    return it != snaps.end() && it->second.t.image == t.image && it->second.t.mip == t.mip && it->second.t.layer == t.layer;
}
void SnapshotDrop(u64 handle) {
    State& s = O();
    std::scoped_lock lock{s.mutex};
    if (const auto it = snaps.find(handle); it != snaps.end()) {
        it->second.dropped = true;
    }
    FreeSnaps(s);
}
// ------------------------------------------------------------------------------------------------ (P, r3p8) one-texel probes of an engine image
namespace {
constexpr u32 ProbeSlots = 256;
struct ProbeRing {
    VkBuffer buffer{VK_NULL_HANDLE};
    VmaAllocation allocation{};
    const u8* mapped{};
    std::array<u64, ProbeSlots> value{};  ///< the timeline value of the slot's copy (0: not recorded yet)
    std::array<u64, ProbeSlots> handle{}; ///< the probe handle that owns the slot
    u64 next{1};
} probes; ///< (O().mutex)
std::atomic<u64> c_probe_made{0}, c_probe_refused{0};
struct ProbeJob final : Job {
    Saved t;
    u32 x{}, y{}, slot{};
    u64 handle{};
    void Run(vk::CommandBuffer cmd) override {
        Hazard(cmd, {ImageUse(t.image, false)});
        const vk::BufferImageCopy region{.bufferOffset = u64{slot} * 16, .bufferRowLength = 0, .bufferImageHeight = 0,
                                         .imageSubresource = {vk::ImageAspectFlagBits::eDepth, t.mip, t.layer, 1},
                                         .imageOffset = {static_cast<s32>(x), static_cast<s32>(y), 0}, .imageExtent = {1, 1, 1}};
        cmd.copyImageToBuffer(t.image, vk::ImageLayout::eGeneral, vk::Buffer{probes.buffer}, region);
        HostBarrier(cmd);
        const u64 value = RecordingValue();
        State& s = O();
        std::scoped_lock lock{s.mutex};
        if (probes.handle[slot] == handle) {
            probes.value[slot] = value;
        }
    }
};
} // namespace
u64 ProbeTexelImpl(u64 view_id, u32 fx, u32 fy, bool absolute, u32 queue, const char*& why);
u64 ImageProbeTexel(u64 view_id, u32 fx, u32 fy, u32 queue, const char*& why) {
    return ProbeTexelImpl(view_id, fx, fy, false, queue, why);
}
u64 ImageProbeTexelXY(u64 view_id, u32 x, u32 y, u32 queue, const char*& why) {
    return ProbeTexelImpl(view_id, x, y, true, queue, why);
}
u64 ProbeTexelImpl(u64 view_id, u32 fx, u32 fy, bool absolute, u32 queue, const char*& why) {
    State& s = O();
    if (instance == nullptr || !Ready()) {
        why = "stream_not_ready";
        c_probe_refused.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    Saved t;
    if (!Describe(Target{.view_id = view_id, .depth = true}, t, why) || t.is_buffer) {
        c_probe_refused.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    const Core::Vkb::QueueScope scope{queue};
    auto job = std::make_unique<ProbeJob>();
    {
        std::scoped_lock lock{s.mutex};
        if (probes.buffer == VK_NULL_HANDLE) {
            VkBufferCreateInfo bci{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = ProbeSlots * 16, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
            instance->ShareBuffer(bci);
            VmaAllocationCreateInfo alloc{};
            alloc.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
            alloc.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
            VmaAllocationInfo info{};
            if (vmaCreateBuffer(instance->GetAllocator(), &bci, &alloc, &probes.buffer, &probes.allocation, &info) != VK_SUCCESS || info.pMappedData == nullptr) {
                probes.buffer = VK_NULL_HANDLE;
                why = "probe_buffer_failed";
                c_probe_refused.fetch_add(1, std::memory_order_relaxed);
                return 0;
            }
            probes.mapped = static_cast<const u8*>(info.pMappedData);
        }
        const u64 handle = probes.next++;
        const u32 slot = static_cast<u32>(handle % ProbeSlots);
        probes.handle[slot] = handle, probes.value[slot] = 0;
        const u32 x = absolute ? fx : static_cast<u32>((u64{std::min<u32>(fx, 0xffff)} * t.width) >> 16),
                  y = absolute ? fy : static_cast<u32>((u64{std::min<u32>(fy, 0xffff)} * t.height) >> 16);
        job->t = t, job->x = std::min(x, t.width - 1), job->y = std::min(y, t.height - 1), job->slot = slot, job->handle = handle;
    }
    const u64 handle = job->handle;
    job->work = Work::Other;
    job->no_prerecord = true;
    Enqueue(std::move(job));
    c_probe_made.fetch_add(1, std::memory_order_relaxed);
    return handle;
}
ProbeState ImageProbeResult(u64 handle, u32& bits) {
    State& s = O();
    std::scoped_lock lock{s.mutex};
    const u32 slot = static_cast<u32>(handle % ProbeSlots);
    if (handle == 0 || probes.handle[slot] != handle) {
        return ProbeState::Lost;
    }
    if (probes.value[slot] == 0 || CompletedValue() < probes.value[slot]) {
        return ProbeState::Pending;
    }
    std::memcpy(&bits, probes.mapped + u64{slot} * 16, 4);
    return ProbeState::Ready;
}
// ------------------------------------------------------------------------------------------------ r3g12: snapshot against snapshot, on the host
namespace {
struct DiffEntry {
    VkBuffer buffer{VK_NULL_HANDLE};
    VmaAllocation allocation{};
    const u8* mapped{};
    u64 bytes{}; ///< one image's bytes (b at + bytes)
    u64 value{}; ///< the copy's timeline value (0: not recorded yet)
    u32 width{}, height{}, layers{}, texel{};
    vk::Format format{};
    bool a_untaken{};
    u32 rx{}, ry{}, rw{}, rh{}; ///< r3g13: the slot's rectangle (rw 0: the whole image is "inside")
};
std::map<u64, DiffEntry> diffs; ///< (O().mutex)
u64 next_diff = 1;
struct DiffJob final : Job {
    u64 id{}, a{}, b{};
    void Run(vk::CommandBuffer cmd) override {
        State& s = O();
        std::scoped_lock lock{s.mutex};
        const auto d = diffs.find(id);
        const auto sa = snaps.find(a), sb = snaps.find(b);
        if (sa != snaps.end()) {
            --sa->second.pending;
        }
        if (sb != snaps.end()) {
            --sb->second.pending;
        }
        if (d == diffs.end() || sa == snaps.end() || sb == snaps.end()) {
            return;
        }
        d->second.a_untaken = !sa->second.taken;
        const Saved& ta = sa->second.t;
        const Saved& tb = sb->second.t;
        Hazard(cmd, {ImageUse(ta.shadow_image, false), ImageUse(tb.shadow_image, false)});
        const auto region = [&](const Saved& t, u64 offset) {
            return vk::BufferImageCopy{.bufferOffset = offset, .bufferRowLength = 0, .bufferImageHeight = 0,
                                       .imageSubresource = {vk::ImageAspectFlagBits::eDepth, 0, 0, t.layers}, .imageOffset = {0, 0, 0},
                                       .imageExtent = {t.width, t.height, 1}};
        };
        cmd.copyImageToBuffer(ta.shadow_image, vk::ImageLayout::eGeneral, vk::Buffer{d->second.buffer}, region(ta, 0));
        cmd.copyImageToBuffer(tb.shadow_image, vk::ImageLayout::eGeneral, vk::Buffer{d->second.buffer}, region(tb, d->second.bytes));
        HostBarrier(cmd);
        const u64 value = RecordingValue();
        d->second.value = value;
        sa->second.last_value = std::max(sa->second.last_value, value), sb->second.last_value = std::max(sb->second.last_value, value);
    }
};
float DepthAt(vk::Format f, const u8* p) {
    if (f == vk::Format::eD16Unorm) {
        u16 v;
        std::memcpy(&v, p, 2);
        return static_cast<float>(v) / 65535.0f;
    }
    float v;
    std::memcpy(&v, p, 4);
    return v;
}
} // namespace
u64 SnapshotDiff(u64 a, u64 b, u32 queue, const char*& why) {
    return SnapshotDiffRect(a, b, 0, 0, 0, 0, queue, why);
}
u64 SnapshotDiffRect(u64 a, u64 b, u32 rx, u32 ry, u32 rw, u32 rh, u32 queue, const char*& why) {
    State& s = O();
    if (instance == nullptr || !Ready()) {
        why = "stream_not_ready";
        return 0;
    }
    const Core::Vkb::QueueScope scope{queue};
    auto job = std::make_unique<DiffJob>();
    {
        std::scoped_lock lock{s.mutex};
        const auto sa = snaps.find(a), sb = snaps.find(b);
        if (sa == snaps.end() || sb == snaps.end()) {
            why = "diff_snapshot_unknown";
            return 0;
        }
        const Saved& ta = sa->second.t;
        const Saved& tb = sb->second.t;
        if (ta.width != tb.width || ta.height != tb.height || ta.layers != tb.layers || ta.format != tb.format || ta.plane_count == 0 ||
            ta.planes[0].aspect != vk::ImageAspectFlagBits::eDepth) {
            why = "diff_shapes_differ";
            return 0;
        }
        if (diffs.size() >= 8) {
            why = "diff_too_many";
            return 0;
        }
        DiffEntry e;
        e.width = ta.width, e.height = ta.height, e.layers = ta.layers, e.texel = ta.planes[0].texel, e.format = ta.format;
        if (e.format == vk::Format::eD32SfloatS8Uint) {
            e.texel = 4; // (the depth aspect alone reads back as 4 bytes a texel)
        }
        e.bytes = u64{e.width} * e.height * e.layers * e.texel;
        VkBufferCreateInfo bci{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = e.bytes * 2, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        instance->ShareBuffer(bci);
        VmaAllocationCreateInfo alloc{};
        alloc.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
        alloc.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
        VmaAllocationInfo info{};
        if (vmaCreateBuffer(instance->GetAllocator(), &bci, &alloc, &e.buffer, &e.allocation, &info) != VK_SUCCESS || info.pMappedData == nullptr) {
            why = "diff_buffer_failed";
            return 0;
        }
        e.mapped = static_cast<const u8*>(info.pMappedData);
        ++sa->second.pending, ++sb->second.pending; // (kept until the copy is recorded)
        job->id = next_diff++, job->a = a, job->b = b;
        e.rx = rx, e.ry = ry, e.rw = rh != 0 ? rw : 0, e.rh = rh;
        diffs.emplace(job->id, e);
    }
    const u64 id = job->id;
    job->work = Work::Other;
    job->no_prerecord = true;
    Enqueue(std::move(job));
    return id;
}
ProbeState SnapshotDiffResult(u64 id, SnapDiff& out) {
    State& s = O();
    DiffEntry e;
    {
        std::scoped_lock lock{s.mutex};
        const auto it = diffs.find(id);
        if (it == diffs.end()) {
            return ProbeState::Lost;
        }
        if (it->second.value == 0 || CompletedValue() < it->second.value) {
            return ProbeState::Pending;
        }
        e = it->second;
        diffs.erase(it);
    }
    out = SnapDiff{.a_untaken = e.a_untaken, .width = e.width, .height = e.height, .layers = e.layers, .texels = u64{e.width} * e.height * e.layers};
    out.hash_a = Hash64(e.mapped, e.bytes), out.hash_b = Hash64(e.mapped + e.bytes, e.bytes); // main r3.1
    if (e.rw != 0) {
        out.texels = u64{e.rw} * e.rh * e.layers;
    }
    u32 x0 = ~0u, y0 = ~0u, x1 = 0, y1 = 0;
    const u64 plane = u64{e.width} * e.height;
    for (u64 i = 0; i < out.texels; ++i) {
        const u8* pa = e.mapped + i * e.texel;
        const u8* pb = e.mapped + e.bytes + i * e.texel;
        if (std::memcmp(pa, pb, e.texel) == 0) {
            continue;
        }
        if (e.rw != 0) { // r3g13: differences outside the slot's rectangle counted apart (other lights' regions: not this slot's contents)
            const u32 x = static_cast<u32>(i % e.width), y = static_cast<u32>((i % plane) / e.width);
            if (x < e.rx || y < e.ry || x >= e.rx + e.rw || y >= e.ry + e.rh) {
                ++out.outside;
                out.ox0 = std::min(out.ox0, x), out.oy0 = std::min(out.oy0, y), out.ox1 = std::max(out.ox1, x), out.oy1 = std::max(out.oy1, y);
                continue;
            }
        }
        ++out.differing;
        const float da = DepthAt(e.format, pa), db = DepthAt(e.format, pb);
        const bool ca = da == 0.0f || da == 1.0f, cb = db == 0.0f || db == 1.0f;
        out.a_clear_b_drawn += ca && !cb ? 1 : 0, out.b_clear_a_drawn += cb && !ca ? 1 : 0, out.both_drawn += !ca && !cb ? 1 : 0;
        out.max_abs = std::max(out.max_abs, std::fabs(da - db));
        const u32 x = static_cast<u32>(i % e.width), y = static_cast<u32>((i % plane) / e.width);
        x0 = std::min(x0, x), y0 = std::min(y0, y), x1 = std::max(x1, x), y1 = std::max(y1, y);
    }
    if (out.differing != 0) {
        out.x0 = x0, out.y0 = y0, out.x1 = x1, out.y1 = y1;
    }
    vmaDestroyBuffer(instance->GetAllocator(), e.buffer, e.allocation);
    return ProbeState::Ready;
}
nlohmann::json SnapshotReport() {
    State& s = O();
    std::scoped_lock lock{s.mutex};
    FreeSnaps(s);
    return {{"taken", c_snap_taken.load()}, {"put", c_snap_put.load()}, {"refused", c_snap_refused.load()}, {"freed", c_snap_freed.load()},
            {"reserved", c_snap_reserved.load()}, {"put_untaken", c_snap_put_untaken.load()}, {"depth_clears", c_snap_cleared.load()},
            {"live", snaps.size()}, {"jobs_not_recorded", c_snap_unrecorded.load()}, {"probes", c_probe_made.load()}, {"probes_refused", c_probe_refused.load()}, {"attach_unfilled", c_attach_unfilled.load()}, {"attach_unfilled_reference", c_attach_unfilled_by[0].load()}, {"attach_unfilled_finish", c_attach_unfilled_by[1].load()}, {"attach_release_deferred", c_attach_deferred.load()}, {"attach_reference_recorded_after_finish", c_attach_late_recorded.load()}};
}

} // namespace Outcheck

} // namespace Core::Vkb::Stream

namespace Core::Vkb {
namespace {
thread_local u8 t_queue = NoQueue; ///< issue 74: the queue of the jobs this thread makes now
} // namespace
QueueScope::QueueScope(u32 queue) : saved(t_queue) {
    t_queue = queue <= 64 || queue == UnknownQueue ? static_cast<u8>(queue) : NoQueue;
}
QueueScope::~QueueScope() {
    t_queue = saved;
}
u8 CurrentQueue() {
    return t_queue;
}
bool ReleaseAtSubmit() {
    return Stream::ReleaseAtSubmitOn();
}
} // namespace Core::Vkb
