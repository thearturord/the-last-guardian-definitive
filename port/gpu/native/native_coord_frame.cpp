// COORD-1212-bazzite C5d / C5e: stable frame data and the early frame dependency graph (see the header)
#include "native/native_coord_frame.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <fmt/format.h>
#include "common/thread.h"
#include <nlohmann/json.hpp>

namespace Core::Vkb::Coord::Graph {
namespace {

u32 Env(const char* name, u32 fallback) {
    const char* e = std::getenv(name);
    return e != nullptr && e[0] != 0 ? static_cast<u32>(std::strtoul(e, nullptr, 10)) : fallback;
}
const bool env_default = Env("TLG_COORD_GRAPH", 0) != 0;
std::atomic<bool> on{env_default};
const u32 pass_cut = Env("TLG_COORD_PASS_CUT", 16);

struct Task {
    u64 id{};
    u64 value{};
    u32 frame{};
    u8 game_queue{};
    bool held{};
    bool published{true}; ///< every job published its uses
    bool boundary{};      ///< closed unpublished: an ordering boundary
    State state{State::Open};
    std::array<u32, static_cast<size_t>(Pass::Count)> weight{};
    u32 jobs{};
    Footprint fp;
    std::vector<u64> producers; ///< task ids (unretired when added)

    u8 boundary_why{};          ///< C6b (D18): the Boundary bits of its unpublished jobs
    bool built{true};           ///< C6b: its edges are made (false from its close until the builder thread has made them)
    // C6b: when (steady ns) it was opened, closed, dispatched to the pool, recorded (start / end), given its value, submitted
    u64 t_open{}, t_close{}, t_dispatch{}, t_rec_start{}, t_rec_end{}, t_value{}, t_submit{};
};
/// C6b: the frame data of a frame not retired: its tasks, when its first task opened and its last recording ended, its recording time in all
struct FrameData {
    u32 tasks{};
    u64 first_open{~0ull}, last_rec_end{}, record_ns{};
};
/// A version of a range of one allocation: who wrote it, who read it since
struct Version {
    u32 generation{};
    u64 begin{}, end{};
    u64 writer{};             ///< task id (0: before any tracked task)
    std::vector<u64> readers; ///< task ids
};

std::mutex m;
std::unordered_map<u64, std::unique_ptr<Task>> tasks; ///< (m) live tasks by id
std::unordered_map<u64, u64> by_value;                ///< (m) value -> task id
/// One allocation's versions: written ranges by start (overlaps found from start - max_span), and per generation the reads of ranges no live task wrote
struct HandleVersions {
    std::multimap<u64, Version> written;
    u64 max_span{};
    std::vector<Version> unwritten;
};
/// C6b: two locks. `m` (the task lock): the task table, by_value, frames_live and each task's state, held briefly by every thread, the resolver included.
/// `gm` (the graph lock): the version table, the boundaries and the edges, held by the builder thread only, which decides liveness from a snapshot of the
/// live tasks taken under `m` at the start of each batch (a stale snapshot only adds edges to just retired tasks; the scheduler drops submitted producers).
/// A task's producers are written by the builder before it is marked built (under `m`) and never after: readers read them under `m` once built.
std::mutex gm;
std::unordered_map<u64, u32> live_snapshot; ///< (gm) the live tasks at the start of the builder's batch, and their frames
std::map<u64, HandleVersions> versions; ///< (gm) per handle (ordered: the sweep walks it from a cursor)
u64 sweep_cursor = 0; ///< (m) the next handle the sweep visits
std::mutex build_m;
std::condition_variable build_cv;
std::vector<std::pair<u64, u64>> build_queue; ///< (build_m) closed tasks waiting for their edges, in close order, and the value to declare them as (0: none)
std::once_flag builder_once;
std::atomic<u64> c_build_ns{0}, c_build_tasks{0}, c_not_built_asked{0}, c_declared_by_builder{0};
std::atomic<u64> c_swept_handles{0}, c_swept_versions{0};
std::map<u32, FrameData> frames_live;                 ///< (m) frame -> its frame data (frames not retired)
std::vector<u64> since_boundary;                      ///< (gm) tasks closed since the last boundary
u64 last_boundary = 0;
u64 next_id = 0;
u64 submitted_up_to = 0;

std::atomic<u64> c_open{0}, c_closed{0}, c_retired{0}, c_held{0}, c_boundaries{0}, c_edges_raw{0}, c_edges_war{0}, c_edges_waw{0}, c_edges_boundary{0},
    c_versions{0}, c_frames_retired{0}, c_jobs{0}, c_jobs_unpublished{0};
std::array<std::atomic<u64>, static_cast<size_t>(Pass::Count)> c_tasks_by_pass{}, c_jobs_by_pass{}, c_pool_takes{};
std::atomic<u64> c_pool_steals{0}, c_pool_preferred{0}, c_pool_wait_us{0}, c_pool_most_recording{0};
// ---- C6b measurements
u64 NowNs() {
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}
/// A duration statistic: count, sum, maximum (ns); per-bucket counts by powers of two of microseconds (for percentiles)
struct Stat {
    std::atomic<u64> n{0}, sum{0}, max{0};
    std::array<std::atomic<u64>, 24> buckets{}; ///< [i]: < 2^i us
    void Add(u64 ns) {
        n.fetch_add(1, std::memory_order_relaxed);
        sum.fetch_add(ns, std::memory_order_relaxed);
        for (u64 x = max.load(std::memory_order_relaxed); ns > x && !max.compare_exchange_weak(x, ns, std::memory_order_relaxed);) {
        }
        const u64 us = ns / 1000;
        size_t b = 0;
        while (b + 1 < buckets.size() && (1ull << b) <= us) {
            ++b;
        }
        buckets[b].fetch_add(1, std::memory_order_relaxed);
    }
    /// An upper bound of the p-th percentile (us): the bucket's limit
    u64 PercentileUs(double p) const {
        const u64 total = n.load();
        if (total == 0) {
            return 0;
        }
        u64 seen = 0;
        for (size_t i = 0; i < buckets.size(); ++i) {
            seen += buckets[i].load();
            if (static_cast<double>(seen) >= p * static_cast<double>(total)) {
                return 1ull << i;
            }
        }
        return 1ull << (buckets.size() - 1);
    }
    void Reset() {
        n.store(0), sum.store(0), max.store(0);
        for (auto& b : buckets) {
            b.store(0);
        }
    }
    nlohmann::json Json() const {
        const u64 c = n.load();
        return {{"n", c}, {"mean_us", c != 0 ? sum.load() / c / 1000 : 0}, {"p50_us_below", PercentileUs(0.5)}, {"p95_us_below", PercentileUs(0.95)},
                {"p99_us_below", PercentileUs(0.99)}, {"max_us", max.load() / 1000}};
    }
};
Stat s_producer_span;     ///< open -> close: how long the game-side producer takes to fill a task
Stat s_ready_wait;        ///< dispatched -> recording starts (stream tasks: the ready queue)
Stat s_record;            ///< recording start -> end
Stat s_tail_after_close;  ///< close -> recording end (what recording adds after the producer is done: the critical part)
Stat s_submit_latency;    ///< recorded and authorized (value) -> submitted to the queue
Stat s_held_release;      ///< held segments: release (value) -> submitted (D21)
Stat s_frame_span;        ///< a frame: first task opened -> last recording ended
std::atomic<u64> c_frame_parallel_x100_sum{0}, c_frame_parallel_n{0}, c_frame_parallel_x100_max{0}; ///< recording time / span per frame (x100)
std::atomic<u64> c_edges_cross_frame{0};
std::atomic<u64> c_graph_ns{0}, c_graph_calls{0}; ///< time in the graph's own calls (construction overhead)
std::array<std::atomic<u64>, 3> c_graph_ns_by{}, c_graph_calls_by{}; ///< by call: 0 Open, 1 AddJob, 2 Close
std::array<std::atomic<u64>, 3> c_lock_wait_ns{}; ///< by call: time waiting for the graph's lock
std::atomic<u64> c_retire_scanned{0}, c_retire_dropped{0}, c_retire_drop_ns{0}, c_retire_free_ns{0};
/// The resolver's open tasks (a stream task and a held segment at most): a task cannot retire before it is closed and recorded, so the resolver may use them
/// between Open and Close without the lock (only the resolver writes their tallies; Close reads them on the same thread)
thread_local std::array<std::pair<u64, Task*>, 2> t_open_tasks{};
std::array<std::atomic<u64>, 8> c_boundary_why{}; ///< D18: boundaries by reason bit
std::array<std::atomic<u64>, 18> c_shape{};       ///< D19: draws by pass shape (colour targets 0..8, x2 depth)
std::atomic<u64> c_held_record_us{0}; ///< D23: held segments recorded by the unified workers
std::atomic<u64> c_pool_record_us{0}, c_pool_stall_us{0}, c_ready_depth_sum{0}, c_ready_depth_n{0}, c_ready_depth_max{0};
/// C6b: the graph's lock, timed: how long each site holds it (the overhead other threads see)
enum Site : u32 { SOpen, SClose, SSetValue, SNoteState, SDispatched, SProducers, SSubmitted, SRetire, SBuild, SBuildTasks, SiteCount };
std::array<std::atomic<u64>, SiteCount> c_hold_ns{}, c_hold_n{}, c_hold_max{};
struct GraphLock {
    Site site;
    std::unique_lock<std::mutex> lock;
    u64 t0;
    explicit GraphLock(Site s);
    GraphLock(Site s, std::mutex& mx);
    ~GraphLock();
};
struct GraphTimer {
    u32 kind;
    u64 t0 = NowNs();
    explicit GraphTimer(u32 k) : kind(k) {}
    ~GraphTimer() {
        const u64 ns = NowNs() - t0;
        c_graph_ns.fetch_add(ns, std::memory_order_relaxed);
        c_graph_calls.fetch_add(1, std::memory_order_relaxed);
        c_graph_ns_by[kind].fetch_add(ns, std::memory_order_relaxed);
        c_graph_calls_by[kind].fetch_add(1, std::memory_order_relaxed);
    }
};

/// The task lock: its holders are short (a few us), so a waiter spins briefly before it sleeps (a futex sleep and wake costs more than the wait)
std::unique_lock<std::mutex> SpinLock(std::mutex& mx) {
    for (u32 i = 0; i < 4096; ++i) {
        if (mx.try_lock()) {
            return std::unique_lock<std::mutex>{mx, std::adopt_lock};
        }
#if defined(__x86_64__) || defined(_M_X64)
        __builtin_ia32_pause();
#endif
    }
    return std::unique_lock<std::mutex>{mx};
}
GraphLock::GraphLock(Site s) : site(s), lock(SpinLock(m)), t0(NowNs()) {}
GraphLock::GraphLock(Site s, std::mutex& mx) : site(s), lock(mx), t0(NowNs()) {}
GraphLock::~GraphLock() {
    const u64 ns = NowNs() - t0;
    c_hold_ns[site].fetch_add(ns, std::memory_order_relaxed);
    c_hold_n[site].fetch_add(1, std::memory_order_relaxed);
    for (u64 x = c_hold_max[site].load(std::memory_order_relaxed); ns > x && !c_hold_max[site].compare_exchange_weak(x, ns, std::memory_order_relaxed);) {
    }
}
Task* Find(u64 id) {
    const auto it = tasks.find(id);
    return it != tasks.end() ? it->second.get() : nullptr;
}
bool Live(u64 id) { // (gm: the builder's snapshot)
    return live_snapshot.contains(id);
}
void AddProducer(Task& t, u64 p, std::atomic<u64>& counter) {
    if (p == 0 || p == t.id || !Live(p) || std::find(t.producers.begin(), t.producers.end(), p) != t.producers.end()) {
        return;
    }
    t.producers.push_back(p);
    counter.fetch_add(1, std::memory_order_relaxed);
    if (const auto pf = live_snapshot.find(p); pf != live_snapshot.end() && pf->second != t.frame) {
        c_edges_cross_frame.fetch_add(1, std::memory_order_relaxed);
    }
}
/// A reader joins a version (dead readers are pruned once the list is long: they never make edges, AddProducer skips them)
void AddReader(std::vector<u64>& readers, u64 id) {
    if (!readers.empty() && readers.back() == id) {
        return;
    }
    if (std::find(readers.begin(), readers.end(), id) != readers.end()) {
        return;
    }
    if (readers.size() >= 64) {
        std::erase_if(readers, [](u64 r) { return !Live(r); });
    }
    readers.push_back(id);
}
Pass Dominant(const Task& t) {
    size_t best = static_cast<size_t>(Pass::Other);
    for (size_t i = 0; i < t.weight.size(); ++i) {
        if (t.weight[i] > t.weight[best]) {
            best = i;
        }
    }
    return static_cast<Pass>(best);
}
void DropTask(Task& t) {
    // (its versions and reader entries are not touched here: a dead writer or reader makes no edge, and the sweep drops them a few handles at a time)
    if (const auto f = frames_live.find(t.frame); f != frames_live.end() && --f->second.tasks == 0) {
        const FrameData& fd = f->second;
        if (fd.last_rec_end > fd.first_open && fd.first_open != ~0ull) {
            const u64 span = fd.last_rec_end - fd.first_open;
            s_frame_span.Add(span);
            const u64 par = fd.record_ns * 100 / span;
            c_frame_parallel_x100_sum.fetch_add(par, std::memory_order_relaxed);
            c_frame_parallel_n.fetch_add(1, std::memory_order_relaxed);
            for (u64 x = c_frame_parallel_x100_max.load(); par > x && !c_frame_parallel_x100_max.compare_exchange_weak(x, par);) {
            }
        }
        frames_live.erase(f);
        c_frames_retired.fetch_add(1, std::memory_order_relaxed);
    }
    if (t.value != 0) {
        by_value.erase(t.value);
    }
    c_retired.fetch_add(1, std::memory_order_relaxed);
}

} // namespace

bool On() {
    return on.load(std::memory_order_relaxed);
}
bool EnvDefault() {
    return env_default;
}
void SetOn(bool v) {
    on.store(v, std::memory_order_relaxed);
}
u32 PoolSize() {
    static const u32 n = [] {
        const u32 hw = std::max(2u, std::thread::hardware_concurrency());
        return std::clamp(Env("TLG_COORD_POOL", hw / 2), 2u, 8u);
    }();
    return n;
}
u32 PassCut() {
    return pass_cut;
}
const char* PassName(Pass p) {
    static constexpr const char* names[] = {"shadow", "gbuffer", "compute", "other"};
    return names[static_cast<size_t>(p) % 4];
}

/// C5e, on the graph builder thread (C6b: off the resolver), in close order: the task's edges from the version table and the boundaries; its versions
void BuildEdges(Task* t) {
    // an earlier boundary orders everything after it
    AddProducer(*t, last_boundary, c_edges_boundary);
    if (!t->published || t->jobs == 0) {
        // a boundary: after every unretired task since the last one; every later task after it
        t->boundary = true;
        for (const u64 p : since_boundary) {
            AddProducer(*t, p, c_edges_boundary);
        }
        since_boundary.clear();
        last_boundary = t->id;
        c_boundaries.fetch_add(1, std::memory_order_relaxed);
        for (u32 b = 0; b < c_boundary_why.size(); ++b) {
            if (t->jobs == 0 ? b == 7 : (t->boundary_why >> b) & 1) {
                c_boundary_why[b].fetch_add(1, std::memory_order_relaxed);
            }
        }
        return;
    }
    since_boundary.push_back(t->id);
    // the resource version table: edges to the writers it reads or overwrites and the readers it overwrites; its writes become the new versions
    HandleVersions* hv_cached = nullptr;
    u64 hv_handle = 0;
    for (const Range& r : t->fp.ranges) {
        if (hv_cached == nullptr || hv_handle != r.handle) { // (sealed: sorted by handle; one lookup per allocation)
            hv_cached = &versions[r.handle];
            hv_handle = r.handle;
        }
        HandleVersions& hv = *hv_cached;
        bool covered = false; // (a read inside one written version)
        const u64 from = r.begin > hv.max_span ? r.begin - hv.max_span : 0;
        for (auto it = hv.written.lower_bound(from); it != hv.written.end() && it->first < r.end; ++it) {
            Version& v = it->second;
            if (v.generation != r.generation || v.end <= r.begin) {
                continue;
            }
            if (r.write) {
                AddProducer(*t, v.writer, c_edges_waw);
                for (const u64 reader : v.readers) {
                    AddProducer(*t, reader, c_edges_war);
                }
            } else {
                AddProducer(*t, v.writer, c_edges_raw);
                AddReader(v.readers, t->id);
                covered |= v.begin <= r.begin && r.end <= v.end;
            }
        }
        // reads of ranges no live task wrote: one entry per generation (its span grows to cover the reads; conservative for WAR) keeps their readers
        Version* unwritten = nullptr;
        for (Version& u : hv.unwritten) {
            if (u.generation == r.generation) {
                unwritten = &u;
            }
        }
        if (r.write) {
            if (unwritten != nullptr && unwritten->begin < r.end && r.begin < unwritten->end) {
                for (const u64 reader : unwritten->readers) {
                    AddProducer(*t, reader, c_edges_war);
                }
            }
            // the new version: older versions it covers whole are gone (their readers are ordered before it by the edges above)
            for (auto it = hv.written.lower_bound(r.begin); it != hv.written.end() && it->first < r.end;) {
                if (it->second.generation == r.generation && it->second.end <= r.end) {
                    it = hv.written.erase(it);
                } else {
                    ++it;
                }
            }
            hv.written.emplace(r.begin, Version{r.generation, r.begin, r.end, t->id, {}});
            hv.max_span = std::max(hv.max_span, r.end - r.begin);
            c_versions.fetch_add(1, std::memory_order_relaxed);
        } else if (!covered) {
            if (unwritten == nullptr) {
                hv.unwritten.push_back({r.generation, r.begin, r.end, 0, {}});
                unwritten = &hv.unwritten.back();
            }
            unwritten->begin = std::min(unwritten->begin, r.begin), unwritten->end = std::max(unwritten->end, r.end);
            AddReader(unwritten->readers, t->id);
        }
    }
}
/// (gm, builder) the sweep
void Sweep() {
    // the sweep: a bounded number of allocations per call lose their dead versions and readers (the table stays as large as the live tasks' footprints)
    auto it = versions.lower_bound(sweep_cursor);
    for (u32 n = 0; n < 32; ++n) {
        if (it == versions.end()) {
            it = versions.begin();
            if (it == versions.end()) {
                break;
            }
        }
        HandleVersions& hv = it->second;
        for (auto v = hv.written.begin(); v != hv.written.end();) {
            if (!Live(v->second.writer)) {
                std::erase_if(v->second.readers, [](u64 r) { return !Live(r); });
                if (v->second.readers.empty()) {
                    v = hv.written.erase(v);
                    c_swept_versions.fetch_add(1, std::memory_order_relaxed);
                    continue;
                }
            }
            ++v;
        }
        for (Version& u : hv.unwritten) {
            std::erase_if(u.readers, [](u64 r) { return !Live(r); });
        }
        std::erase_if(hv.unwritten, [](const Version& u) { return u.readers.empty(); });
        c_swept_handles.fetch_add(1, std::memory_order_relaxed);
        it = hv.written.empty() && hv.unwritten.empty() ? versions.erase(it) : std::next(it);
    }
    sweep_cursor = it != versions.end() ? it->first : 0;
}
void BuilderThread() {
    Common::SetCurrentThreadName("vkb:Graph");
    std::vector<std::pair<u64, u64>> mine;
    for (;;) {
        {
            std::unique_lock q{build_m};
            build_cv.wait(q, [] { return !build_queue.empty(); });
            mine.swap(build_queue);
        }
        const u64 t0 = NowNs();
        std::vector<std::pair<Task*, u64>> batch;
        std::unordered_map<u64, u32> live;
        {
            const GraphLock lock{SBuildTasks};
            live.reserve(tasks.size());
            for (const auto& [id, t] : tasks) {
                if (t->state != State::Retired) {
                    live.emplace(id, t->frame);
                }
            }
            for (const auto& [id, declare] : mine) {
                if (Task* t = Find(id); t != nullptr) {
                    batch.push_back({t, declare}); // (it cannot retire before it is built)
                }
            }
        }
        for (auto& [t, declare] : batch) { // sealed here, off the resolver (its footprint is complete and no other thread touches it until built)
            if (!t->fp.sealed) {
                t->fp.Seal();
            }
            if (declare != 0 && t->published && t->jobs != 0) { // C5a: its declared footprint for the submission scheduler
                Footprint copy = t->fp;
                copy.declared = true;
                Declare(declare, std::move(copy));
                c_declared_by_builder.fetch_add(1, std::memory_order_relaxed);
            }
        }
        {
            const GraphLock lock{SBuild, gm};
            live_snapshot.swap(live);
            std::erase_if(since_boundary, [](u64 id) { return !Live(id); });
            if (!Live(last_boundary)) {
                last_boundary = 0;
            }
            for (auto& [t, declare] : batch) {
                BuildEdges(t);
            }
            Sweep();
        }
        {
            const GraphLock lock{SBuildTasks};
            for (auto& [t, declare] : batch) {
                t->built = true;
            }
        }
        c_build_ns.fetch_add(NowNs() - t0, std::memory_order_relaxed);
        c_build_tasks.fetch_add(mine.size(), std::memory_order_relaxed);
        mine.clear();
    }
}
u64 Open(u64 value, u8 game_queue, bool held) {
    std::call_once(builder_once, [] { std::thread{BuilderThread}.detach(); });
    const GraphTimer timer{0};
    const GraphLock lock{SOpen};
    c_lock_wait_ns[0].fetch_add(NowNs() - timer.t0, std::memory_order_relaxed);
    auto t = std::make_unique<Task>();
    t->id = ++next_id;
    t->value = value;
    t->frame = CurrentFrame();
    t->game_queue = game_queue;
    t->held = held;
    const u64 id = t->id;
    if (value != 0) {
        by_value[value] = id;
    }
    t->t_open = timer.t0;
    if (value != 0) {
        t->t_value = timer.t0;
    }
    FrameData& fd = frames_live[t->frame];
    ++fd.tasks;
    fd.first_open = std::min(fd.first_open, timer.t0);
    t_open_tasks[held ? 1 : 0] = {id, t.get()};
    tasks.emplace(id, std::move(t));
    c_open.fetch_add(1, std::memory_order_relaxed);
    if (held) {
        c_held.fetch_add(1, std::memory_order_relaxed);
    }
    return id;
}
void AddJob(u64 task, Pass pass, u32 weight, bool published, u8 why, u16 shape) {
    const GraphTimer timer{1};
    if (shape != NoShape) {
        const u32 colours = std::min<u32>(shape >> 1, 8);
        c_shape[colours * 2 + (shape & 1)].fetch_add(1, std::memory_order_relaxed);
    }
    Task* t = nullptr;
    for (const auto& [id, p] : t_open_tasks) {
        if (id == task) {
            t = p;
        }
    }
    std::unique_lock lock{m, std::defer_lock};
    if (t == nullptr) { // (not one of this thread's open tasks: looked up under the lock)
        lock.lock();
        t = Find(task);
    }
    if (t == nullptr) {
        return;
    }
    if (!published) {
        t->boundary_why |= why == 0 ? Unpublished : why;
    }
    t->weight[static_cast<size_t>(pass)] += std::max(weight, 1u);
    ++t->jobs;
    t->published &= published;
    c_jobs.fetch_add(1, std::memory_order_relaxed);
    c_jobs_by_pass[static_cast<size_t>(pass)].fetch_add(1, std::memory_order_relaxed);
    if (!published) {
        c_jobs_unpublished.fetch_add(1, std::memory_order_relaxed);
    }
}
Footprint* TaskFootprint(u64 task) {
    for (const auto& [id, p] : t_open_tasks) {
        if (id == task) {
            return &p->fp; // (the resolver's own open task)
        }
    }
    std::scoped_lock lock{m};
    Task* t = Find(task);
    return t != nullptr ? &t->fp : nullptr; // (only the resolver adds to it, before Close)
}
Pass Close(u64 task, u64 declare_value) {
    const GraphTimer timer{2};
    for (auto& e : t_open_tasks) {
        if (e.first == task) {
            e = {};
        }
    }
    const GraphLock lock{SClose};
    c_lock_wait_ns[2].fetch_add(NowNs() - timer.t0, std::memory_order_relaxed);
    Task* t = Find(task);
    if (t == nullptr) {
        return Pass::Other;
    }
    t->t_close = timer.t0;
    s_producer_span.Add(timer.t0 - t->t_open);
    t->state = std::max(t->state, State::Closed);
    const Pass kind = Dominant(*t);
    c_tasks_by_pass[static_cast<size_t>(kind)].fetch_add(1, std::memory_order_relaxed);
    c_closed.fetch_add(1, std::memory_order_relaxed);
    t->built = false;
    {
        std::scoped_lock q{build_m};
        build_queue.push_back({t->id, declare_value});
    }
    build_cv.notify_one();
    return kind;
}
void SetValue(u64 task, u64 value) {
    const GraphLock lock{SSetValue};
    Task* t = Find(task);
    if (t == nullptr || value == 0) {
        return;
    }
    t->value = value;
    t->t_value = NowNs();
    by_value[value] = task;
    if (value <= submitted_up_to && t->state < State::Submitted) {
        t->state = std::max(t->state, State::Closed);
    }
}
void NoteState(u64 task, State s) {
    const u64 now = NowNs();
    const GraphLock lock{SNoteState};
    Task* t = Find(task);
    if (t == nullptr) {
        return;
    }
    if (s == State::Recording && t->t_rec_start == 0) {
        t->t_rec_start = now;
        if (t->t_dispatch != 0) {
            s_ready_wait.Add(now - t->t_dispatch);
        }
    }
    if (s == State::Recorded && t->t_rec_end == 0) {
        t->t_rec_end = now;
        if (t->t_rec_start != 0) {
            s_record.Add(now - t->t_rec_start);
        }
        if (t->t_close != 0 && now > t->t_close) {
            s_tail_after_close.Add(now - t->t_close);
        }
        if (const auto f = frames_live.find(t->frame); f != frames_live.end()) {
            f->second.last_rec_end = std::max(f->second.last_rec_end, now);
            f->second.record_ns += t->t_rec_start != 0 ? now - t->t_rec_start : 0;
        }
    }
    if (t->state < s) {
        t->state = s;
    }
}
void NoteDispatched(u64 task) {
    const GraphLock lock{SDispatched};
    if (Task* t = Find(task); t != nullptr) {
        t->t_dispatch = NowNs();
    }
}
bool ProducerValues(u64 value, std::vector<u64>& out) {
    const GraphLock lock{SProducers};
    const auto it = by_value.find(value);
    if (it == by_value.end()) {
        return true;
    }
    const Task* t = Find(it->second);
    if (t == nullptr) {
        return true;
    }
    if (!t->built) {
        c_not_built_asked.fetch_add(1, std::memory_order_relaxed);
        return false; // (its edges are not made yet: the caller orders it after everything before it)
    }
    for (const u64 p : t->producers) {
        const Task* pt = Find(p);
        if (pt != nullptr && pt->value != 0 && pt->value < value && pt->state < State::Submitted) {
            out.push_back(pt->value);
        }
    }
    return true;
}
void NoteSubmittedUpTo(u64 value) {
    const GraphLock lock{SSubmitted};
    for (u64 v = submitted_up_to + 1; v <= value; ++v) {
        if (const auto it = by_value.find(v); it != by_value.end()) {
            if (Task* t = Find(it->second); t != nullptr && t->state < State::Submitted) {
                t->state = State::Submitted;
                t->t_submit = NowNs();
                const u64 ready = std::max(t->t_rec_end, t->t_value);
                if (ready != 0 && t->t_submit > ready) {
                    s_submit_latency.Add(t->t_submit - ready);
                }
                if (t->held && t->t_value != 0 && t->t_submit > t->t_value) {
                    s_held_release.Add(t->t_submit - t->t_value);
                }
            }
        }
    }
    submitted_up_to = std::max(submitted_up_to, value);
}
void Retire(u64 done) {
    std::vector<std::unique_ptr<Task>> freed; // (freed after the lock: destroying their footprints is the larger part of a retire)
    const GraphLock lock{SRetire};
    std::vector<u64> gone;
    c_retire_scanned.fetch_add(tasks.size(), std::memory_order_relaxed);
    for (auto& [id, t] : tasks) {
        if (t->value != 0 && t->value <= done && t->state >= State::Recorded && t->built) {
            t->state = State::Retired;
            gone.push_back(id);
        }
    }
    const u64 d0 = NowNs();
    for (const u64 id : gone) {
        DropTask(*tasks[id]);
    }
    const u64 d1 = NowNs();
    freed.reserve(gone.size());
    for (const u64 id : gone) {
        auto node = tasks.extract(id);
        freed.push_back(std::move(node.mapped()));
    }
    c_retire_drop_ns.fetch_add(d1 - d0, std::memory_order_relaxed);
    c_retire_free_ns.fetch_add(NowNs() - d1, std::memory_order_relaxed);
    c_retire_dropped.fetch_add(gone.size(), std::memory_order_relaxed);
}
void NotePoolTake(Pass preferred, Pass taken, bool stole, u32 recording_now) {
    c_pool_takes[static_cast<size_t>(taken)].fetch_add(1, std::memory_order_relaxed);
    (stole ? c_pool_steals : c_pool_preferred).fetch_add(1, std::memory_order_relaxed);
    (void)preferred;
    for (u64 most = c_pool_most_recording.load(std::memory_order_relaxed); recording_now > most &&
                                                                          !c_pool_most_recording.compare_exchange_weak(most, recording_now, std::memory_order_relaxed);) {
    }
}
void NotePoolWait(u64 us) {
    c_pool_wait_us.fetch_add(us, std::memory_order_relaxed);
}
void ResetStats() {
    for (Stat* st : {&s_producer_span, &s_ready_wait, &s_record, &s_tail_after_close, &s_submit_latency, &s_held_release, &s_frame_span}) {
        st->Reset();
    }
    for (std::atomic<u64>* c : {&c_frame_parallel_x100_sum, &c_frame_parallel_n, &c_frame_parallel_x100_max, &c_pool_steals, &c_pool_preferred, &c_pool_wait_us,
                                &c_pool_most_recording, &c_pool_record_us, &c_pool_stall_us, &c_ready_depth_sum, &c_ready_depth_n, &c_ready_depth_max,
                                &c_held_record_us}) {
        c->store(0);
    }
}
void NoteHeldRecord(u64 us) {
    c_held_record_us.fetch_add(us, std::memory_order_relaxed);
}
void NotePoolRecord(u64 record_us, u64 stall_us) {
    c_pool_record_us.fetch_add(record_us, std::memory_order_relaxed);
    c_pool_stall_us.fetch_add(stall_us, std::memory_order_relaxed);
}
void NoteReadyDepth(u32 depth) {
    c_ready_depth_sum.fetch_add(depth, std::memory_order_relaxed);
    c_ready_depth_n.fetch_add(1, std::memory_order_relaxed);
    for (u64 x = c_ready_depth_max.load(); depth > x && !c_ready_depth_max.compare_exchange_weak(x, depth);) {
    }
}

nlohmann::json Report() {
    nlohmann::json by_pass = nlohmann::json::object();
    for (size_t i = 0; i < static_cast<size_t>(Pass::Count); ++i) {
        by_pass[PassName(static_cast<Pass>(i))] = {{"tasks", c_tasks_by_pass[i].load()}, {"jobs", c_jobs_by_pass[i].load()}, {"pool_takes", c_pool_takes[i].load()}};
    }
    u64 live = 0, live_versions = 0, frames = 0;
    {
        {
            std::scoped_lock lock{m};
            live = tasks.size(), frames = frames_live.size();
        }
        std::scoped_lock lock{gm};
        for (const auto& [h, hv] : versions) {
            live_versions += hv.written.size() + hv.unwritten.size();
        }
    }
    return {{"on", On()},
            {"pool_size", PoolSize()},
            {"pass_cut", PassCut()},
            {"tasks", {{"opened", c_open.load()}, {"closed", c_closed.load()}, {"retired", c_retired.load()}, {"held_segments", c_held.load()}, {"live", live},
                       {"boundaries", c_boundaries.load()}}},
            {"jobs", {{"total", c_jobs.load()}, {"unpublished", c_jobs_unpublished.load()}}},
            {"frames", {{"live", frames}, {"retired", c_frames_retired.load()}}},
            {"edges", {{"raw", c_edges_raw.load()}, {"war", c_edges_war.load()}, {"waw", c_edges_waw.load()}, {"boundary", c_edges_boundary.load()}}},
            {"versions", {{"made", c_versions.load()}, {"live", live_versions}}},
            {"by_pass", by_pass},
            {"pool", {{"preferred", c_pool_preferred.load()}, {"stolen", c_pool_steals.load()}, {"wait_us", c_pool_wait_us.load()},
                      {"most_recording_at_once", c_pool_most_recording.load()}, {"idle_no_task_us", c_pool_wait_us.load()},
                      {"recording_us", c_pool_record_us.load()}, {"held_recording_us", c_held_record_us.load()},
                      {"stalled_on_producer_us", c_pool_stall_us.load()},
                      {"utilization_pct", [] { // (recording, stream and D23 held, of the workers' recording + stalled + idle time)
                           const u64 r = c_pool_record_us.load() + c_held_record_us.load(), st = c_pool_stall_us.load(), w = c_pool_wait_us.load();
                           return r + st + w != 0 ? r * 100 / (r + st + w) : 0;
                       }()},
                      {"ready_depth", {{"mean_x100", c_ready_depth_n.load() != 0 ? c_ready_depth_sum.load() * 100 / c_ready_depth_n.load() : 0},
                                       {"max", c_ready_depth_max.load()}}}}},
            {"timing", {{"producer_span", s_producer_span.Json()}, {"ready_wait", s_ready_wait.Json()}, {"record", s_record.Json()},
                        {"tail_after_close", s_tail_after_close.Json()}, {"submit_latency", s_submit_latency.Json()},
                        {"held_release_to_submit", s_held_release.Json()}, {"frame_span", s_frame_span.Json()},
                        {"frame_parallelism_x100", {{"mean", c_frame_parallel_n.load() != 0 ? c_frame_parallel_x100_sum.load() / c_frame_parallel_n.load() : 0},
                                                    {"max", c_frame_parallel_x100_max.load()}}}}},
            {"cross_frame_edges", c_edges_cross_frame.load()},
            {"overhead", [] {
                 nlohmann::json j = {{"calls", c_graph_calls.load()}, {"ns", c_graph_ns.load()},
                                     {"ns_per_call", c_graph_calls.load() != 0 ? c_graph_ns.load() / c_graph_calls.load() : 0}};
                 static constexpr const char* sites[] = {"open", "close", "set_value", "note_state", "dispatched", "producers", "submitted", "retire", "build (graph lock)", "build (task lock)"};
                 nlohmann::json holds = nlohmann::json::object();
                 for (size_t i = 0; i < SiteCount; ++i) {
                     if (const u64 n = c_hold_n[i].load(); n != 0) {
                         holds[sites[i]] = {{"n", n}, {"mean_ns", c_hold_ns[i].load() / n}, {"max_us", c_hold_max[i].load() / 1000}};
                     }
                 }
                 j["lock_held"] = holds;
                 j["builder"] = {{"tasks", c_build_tasks.load()}, {"ns_per_task", c_build_tasks.load() != 0 ? c_build_ns.load() / c_build_tasks.load() : 0},
                                 {"asked_before_built", c_not_built_asked.load()}, {"declared", c_declared_by_builder.load()}};
                 j["retire"] = {{"scanned", c_retire_scanned.load()}, {"dropped", c_retire_dropped.load()}, {"drop_ns", c_retire_drop_ns.load()},
                                {"free_ns", c_retire_free_ns.load()}, {"swept_handles", c_swept_handles.load()}, {"swept_versions", c_swept_versions.load()}};
                 static constexpr const char* names[] = {"open", "add_job", "close"};
                 for (size_t i = 0; i < 3; ++i) {
                     const u64 n = c_graph_calls_by[i].load();
                     j[names[i]] = {{"calls", n}, {"ns_per_call", n != 0 ? c_graph_ns_by[i].load() / n : 0},
                                    {"lock_wait_ns_per_call", n != 0 ? c_lock_wait_ns[i].load() / n : 0}};
                 }
                 return j;
             }()},
            {"boundary_reasons", [] {
                 static constexpr const char* names[] = {"label", "splice", "token", "query", "inside_query", "cpu_consumer", "debugger", "unpublished_or_empty"};
                 nlohmann::json j = nlohmann::json::object();
                 for (size_t i = 0; i < 8; ++i) {
                     j[names[i]] = c_boundary_why[i].load();
                 }
                 return j;
             }()},
            {"pass_shapes", [] {
                 nlohmann::json j = nlohmann::json::object();
                 for (size_t i = 0; i < c_shape.size(); ++i) {
                     if (const u64 n = c_shape[i].load(); n != 0) {
                         j[fmt::format("{}c{}", i / 2, i % 2 ? "+d" : "")] = n;
                     }
                 }
                 return j;
             }()}};
}

} // namespace Core::Vkb::Coord::Graph
