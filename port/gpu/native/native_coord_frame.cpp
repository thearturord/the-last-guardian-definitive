// COORD-1212-bazzite C5d / C5e: stable frame data and the early frame dependency graph (see the header)
#include "native/native_coord_frame.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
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
    std::vector<u64> wrote;     ///< handles it wrote (its versions in the table)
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
std::unordered_map<u64, std::vector<Version>> versions; ///< (m) per handle
std::map<u32, u32> frames_live;                       ///< (m) frame -> live tasks (the frame data of frames not retired)
std::vector<u64> since_boundary;                      ///< (m) tasks closed since the last boundary
u64 last_boundary = 0;
u64 next_id = 0;
u64 submitted_up_to = 0;

std::atomic<u64> c_open{0}, c_closed{0}, c_retired{0}, c_held{0}, c_boundaries{0}, c_edges_raw{0}, c_edges_war{0}, c_edges_waw{0}, c_edges_boundary{0},
    c_versions{0}, c_frames_retired{0}, c_jobs{0}, c_jobs_unpublished{0};
std::array<std::atomic<u64>, static_cast<size_t>(Pass::Count)> c_tasks_by_pass{}, c_jobs_by_pass{}, c_pool_takes{};
std::atomic<u64> c_pool_steals{0}, c_pool_preferred{0}, c_pool_wait_us{0}, c_pool_most_recording{0};

Task* Find(u64 id) {
    const auto it = tasks.find(id);
    return it != tasks.end() ? it->second.get() : nullptr;
}
bool Live(u64 id) {
    const Task* t = Find(id);
    return t != nullptr && t->state != State::Retired;
}
void AddProducer(Task& t, u64 p, std::atomic<u64>& counter) {
    if (p == 0 || p == t.id || !Live(p) || std::find(t.producers.begin(), t.producers.end(), p) != t.producers.end()) {
        return;
    }
    t.producers.push_back(p);
    counter.fetch_add(1, std::memory_order_relaxed);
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
    for (const u64 h : t.wrote) {
        const auto it = versions.find(h);
        if (it == versions.end()) {
            continue;
        }
        for (Version& v : it->second) {
            std::erase(v.readers, t.id);
        }
        std::erase_if(it->second, [&](const Version& v) { return v.writer == t.id || (v.writer == 0 && v.readers.empty()); });
        if (it->second.empty()) {
            versions.erase(it);
        }
    }
    if (const auto f = frames_live.find(t.frame); f != frames_live.end() && --f->second == 0) {
        frames_live.erase(f);
        c_frames_retired.fetch_add(1, std::memory_order_relaxed);
    }
    if (t.value != 0) {
        by_value.erase(t.value);
    }
    std::erase(since_boundary, t.id);
    if (last_boundary == t.id) {
        last_boundary = 0;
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

u64 Open(u64 value, u8 game_queue, bool held) {
    std::scoped_lock lock{m};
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
    ++frames_live[t->frame];
    tasks.emplace(id, std::move(t));
    c_open.fetch_add(1, std::memory_order_relaxed);
    if (held) {
        c_held.fetch_add(1, std::memory_order_relaxed);
    }
    return id;
}
void AddJob(u64 task, Pass pass, u32 weight, bool published) {
    std::scoped_lock lock{m};
    Task* t = Find(task);
    if (t == nullptr) {
        return;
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
    std::scoped_lock lock{m};
    Task* t = Find(task);
    return t != nullptr ? &t->fp : nullptr; // (only the resolver adds to it, before Close)
}
Pass KindOf(u64 task) {
    std::scoped_lock lock{m};
    const Task* t = Find(task);
    return t != nullptr ? Dominant(*t) : Pass::Other;
}
Pass Close(u64 task) {
    std::scoped_lock lock{m};
    Task* t = Find(task);
    if (t == nullptr) {
        return Pass::Other;
    }
    t->state = std::max(t->state, State::Closed);
    t->fp.Seal();
    const Pass kind = Dominant(*t);
    c_tasks_by_pass[static_cast<size_t>(kind)].fetch_add(1, std::memory_order_relaxed);
    c_closed.fetch_add(1, std::memory_order_relaxed);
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
        return kind;
    }
    since_boundary.push_back(t->id);
    // the resource version table: edges to the writers it reads or overwrites and the readers it overwrites; its writes become the new versions
    for (const Range& r : t->fp.ranges) {
        auto& list = versions[r.handle];
        for (Version& v : list) {
            if (v.generation != r.generation || v.end <= r.begin || r.end <= v.begin) {
                continue;
            }
            if (r.write) {
                AddProducer(*t, v.writer, c_edges_waw);
                for (const u64 reader : v.readers) {
                    AddProducer(*t, reader, c_edges_war);
                }
            } else {
                AddProducer(*t, v.writer, c_edges_raw);
                if (std::find(v.readers.begin(), v.readers.end(), t->id) == v.readers.end()) {
                    std::erase_if(v.readers, [](u64 id) { return !Live(id); });
                    v.readers.push_back(t->id);
                }
            }
        }
        if (r.write) {
            // the new version: older versions it covers whole are gone (their readers are ordered before it by the edges above)
            std::erase_if(list, [&](const Version& v) { return v.generation == r.generation && r.begin <= v.begin && v.end <= r.end; });
            list.push_back({r.generation, r.begin, r.end, t->id, {}});
            c_versions.fetch_add(1, std::memory_order_relaxed);
        } else if (std::none_of(list.begin(), list.end(), [&](const Version& v) {
                       return v.generation == r.generation && v.begin <= r.begin && r.end <= v.end;
                   })) {
            // a read of a range no tracked task wrote: one unwritten entry per allocation (its span grows to cover the reads; conservative for WAR) keeps
            // its readers, so a later writer orders after them; the table stays as small as the live tasks' allocations
            auto unwritten = std::find_if(list.begin(), list.end(), [&](const Version& v) { return v.writer == 0 && v.generation == r.generation; });
            if (unwritten == list.end()) {
                list.push_back({r.generation, r.begin, r.end, 0, {}});
                unwritten = list.end() - 1;
            }
            unwritten->begin = std::min(unwritten->begin, r.begin), unwritten->end = std::max(unwritten->end, r.end);
            if (std::find(unwritten->readers.begin(), unwritten->readers.end(), t->id) == unwritten->readers.end()) {
                unwritten->readers.push_back(t->id);
            }
        }
        t->wrote.push_back(r.handle); // (every allocation it touched: its entries are cleaned when it retires)
    }
    std::sort(t->wrote.begin(), t->wrote.end());
    t->wrote.erase(std::unique(t->wrote.begin(), t->wrote.end()), t->wrote.end());
    return kind;
}
void SetValue(u64 task, u64 value) {
    std::scoped_lock lock{m};
    Task* t = Find(task);
    if (t == nullptr || value == 0) {
        return;
    }
    t->value = value;
    by_value[value] = task;
    if (value <= submitted_up_to && t->state < State::Submitted) {
        t->state = std::max(t->state, State::Closed);
    }
}
void NoteState(u64 task, State s) {
    std::scoped_lock lock{m};
    if (Task* t = Find(task); t != nullptr && t->state < s) {
        t->state = s;
    }
}
const Footprint* CompleteFootprint(u64 task) {
    std::scoped_lock lock{m};
    const Task* t = Find(task);
    return t != nullptr && t->state >= State::Closed && !t->boundary && t->published ? &t->fp : nullptr;
}
void ProducerValues(u64 value, std::vector<u64>& out) {
    std::scoped_lock lock{m};
    const auto it = by_value.find(value);
    if (it == by_value.end()) {
        return;
    }
    const Task* t = Find(it->second);
    if (t == nullptr) {
        return;
    }
    for (const u64 p : t->producers) {
        const Task* pt = Find(p);
        if (pt != nullptr && pt->value != 0 && pt->value < value && pt->state < State::Submitted) {
            out.push_back(pt->value);
        }
    }
}
void NoteSubmittedUpTo(u64 value) {
    std::scoped_lock lock{m};
    for (u64 v = submitted_up_to + 1; v <= value; ++v) {
        if (const auto it = by_value.find(v); it != by_value.end()) {
            if (Task* t = Find(it->second); t != nullptr && t->state < State::Submitted) {
                t->state = State::Submitted;
            }
        }
    }
    submitted_up_to = std::max(submitted_up_to, value);
}
void Retire(u64 done) {
    std::scoped_lock lock{m};
    std::vector<u64> gone;
    for (auto& [id, t] : tasks) {
        if (t->value != 0 && t->value <= done && t->state >= State::Recorded) {
            t->state = State::Retired;
            gone.push_back(id);
        }
    }
    for (const u64 id : gone) {
        DropTask(*tasks[id]);
        tasks.erase(id);
    }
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

nlohmann::json Report() {
    nlohmann::json by_pass = nlohmann::json::object();
    for (size_t i = 0; i < static_cast<size_t>(Pass::Count); ++i) {
        by_pass[PassName(static_cast<Pass>(i))] = {{"tasks", c_tasks_by_pass[i].load()}, {"jobs", c_jobs_by_pass[i].load()}, {"pool_takes", c_pool_takes[i].load()}};
    }
    u64 live = 0, live_versions = 0, frames = 0;
    {
        std::scoped_lock lock{m};
        live = tasks.size(), frames = frames_live.size();
        for (const auto& [h, l] : versions) {
            live_versions += l.size();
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
                      {"most_recording_at_once", c_pool_most_recording.load()}}}};
}

} // namespace Core::Vkb::Coord::Graph
