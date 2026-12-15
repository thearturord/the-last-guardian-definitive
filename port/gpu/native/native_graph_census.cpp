// SPDX-License-Identifier: GPL-2.0-or-later
// Redesign stage 2b: the live per-frame task graph and its hand-off gaps (see native_graph_census.h).
//
// Per frame and per node: the node's completion (the first moment the poll's own test says done: state 3 ? pending == 1 : pending == 0, seen in our
// JobRun right after the job signalled its owner, i.e. the real pending-count transition, on the worker that made it), the manager's dispatch (the
// SchedDispatch hook, per-frame runner only), the node's first job start and first body start (JobRun). At the next frame's start the frame is closed:
// every dispatched node B gets its last-completing prerequisite A, and the edge A -> B its gaps (done A -> dispatch B, dispatch -> job start,
// job start -> body start), whether a worker (not the manager) completed A, and whether the edge lies on the chain that ends the frame (from the
// last-completing node back through each last prerequisite).

#include "native/native_graph_census.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <map>
#include <mutex>
#include <string>
#include <vector>
#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include "native/native_debug_server.h"
#include "native/native_guest.h"
#include "native/native_hooks.h"
#include "native/native_timeline.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace Core::GraphCensus {
namespace {
using NativeGuest::Global;
using NativeGuest::R;

constexpr u32 MaxNodes = 1024, Slots = 4096, MaxSamples = 20000;
constexpr u64 PollSiteExpected = 0x01e4a399, FrameRunnerDispatchRet = 0x01e4a3dd;

u64 Ghidra(u64 runtime) {
    const u64 base = GuestHooks::EbootBase();
    return base != 0 && runtime >= base && runtime < base + 0x4000000 ? runtime - base + 0x1000000 : runtime;
}
bool Plausible(u64 p) {
    return p >= 0x10000 && p < (1ull << 40) && (p & 7) == 0;
}

// node -> index (insert on the manager thread at dispatch, lock-free lookup from the workers)
std::array<std::atomic<u64>, Slots> keys{};
std::array<std::atomic<u32>, Slots> vals{};
std::atomic<u32> node_count{0};
std::array<u64, MaxNodes> node_ptr{};
u32 Hash(u64 p) {
    return static_cast<u32>((p >> 3) * 0x9e3779b97f4a7c15ull >> 52) & (Slots - 1);
}
s32 Find(u64 node) {
    for (u32 h = Hash(node), k = 0; k < Slots; ++k, h = (h + 1) & (Slots - 1)) {
        const u64 key = keys[h].load(std::memory_order_acquire);
        if (key == node) {
            return static_cast<s32>(vals[h].load(std::memory_order_relaxed));
        }
        if (key == 0) {
            return -1;
        }
    }
    return -1;
}
s32 Insert(u64 node) { // manager thread only
    if (const s32 i = Find(node); i >= 0) {
        return i;
    }
    const u32 n = node_count.load();
    if (n >= MaxNodes) {
        return -1;
    }
    for (u32 h = Hash(node), k = 0; k < Slots; ++k, h = (h + 1) & (Slots - 1)) {
        if (keys[h].load() == 0) {
            node_ptr[n] = node;
            vals[h].store(n, std::memory_order_relaxed);
            keys[h].store(node, std::memory_order_release);
            node_count.store(n + 1);
            return static_cast<s32>(n);
        }
    }
    return -1;
}

// per node, this frame (0 = not yet)
std::array<std::atomic<u64>, MaxNodes> disp_t{}, job_t{}, body_t{}, done_t{};
std::array<std::atomic<u32>, MaxNodes> done_tid{};
std::array<std::vector<u32>, MaxNodes> deps_now; // the runtime prerequisites at the last dispatch (manager thread)
std::atomic<u32> manager_tid{0}, last_job_tid{0}, last_inline_tid{0};

struct Series {
    std::vector<u32> v;
    void Add(u64 ns) {
        if (v.size() < MaxSamples) {
            v.push_back(static_cast<u32>(std::min<u64>(ns, 0xffffffffull)));
        }
    }
};
struct Edge {
    u64 frames{0}, worker{0}, on_chain{0}, negative{0};
    Series ready_disp, disp_job, job_body, eligible;
};
std::mutex stats_lock;
std::map<std::pair<u32, u32>, Edge> edges; // (to B, from A)
std::map<std::pair<u64, u64>, u64> poll_sites, dispatch_sites; // (manager or 0, ghidra return) -> calls
Series chain_gap_total, chain_len;
/// 2026-12-11 (backward attribution): per node on the chain that ends the frame, how often and how long: span = its first job start -> done (its run and
/// every job it made, waits included), gap = its last prerequisite done -> its first job start. Plus the whole chain (root job start -> last done) and
/// the time between frame closes.
struct ChainNode {
    u64 count{0}, span_ns{0}, gap_ns{0};
};
std::map<u32, ChainNode> chain_nodes;
Series chain_whole, frame_period;
u64 last_close_t = 0;
u64 frames_closed = 0, runs = 0, roots = 0, missing_done = 0, late_dispatch = 0, polls = 0;
std::atomic<u64> jobs_seen{0}, jobs_unknown_owner{0}, done_marks{0};

bool Finished(u64 node) {
    const u32 state = R<u32>(node + 0x80), pending = R<u32>(node + 0x78);
    return state == 3 ? pending == 1 : pending == 0;
}

// close the frame (manager thread, before the next frame's first dispatch; the stats lock held)
void CloseFrame() {
    const u32 n = node_count.load();
    u32 end = UINT32_MAX;
    u64 end_t = 0;
    bool any = false;
    for (u32 b = 0; b < n; ++b) {
        if (disp_t[b].load() == 0) {
            continue;
        }
        any = true;
        const u64 finish = std::max(done_t[b].load(), body_t[b].load());
        if (finish > end_t) {
            end_t = finish, end = b;
        }
    }
    if (any) {
        ++frames_closed;
        // per node: its last prerequisite and the gaps of that edge
        std::vector<s32> last(n, -1);
        for (u32 b = 0; b < n; ++b) {
            const u64 d = disp_t[b].load();
            if (d == 0) {
                continue;
            }
            u64 best = 0;
            s32 a = -1;
            bool missing = false;
            for (const u32 dep : deps_now[b]) {
                const u64 t = done_t[dep].load();
                if (t == 0) {
                    missing = true;
                    continue;
                }
                if (t > best) {
                    best = t, a = static_cast<s32>(dep);
                }
            }
            if (deps_now[b].empty()) {
                ++roots;
                continue;
            }
            if (missing) {
                ++missing_done;
            }
            if (a < 0) {
                continue;
            }
            last[b] = a;
            Edge& e = edges[{b, static_cast<u32>(a)}];
            ++e.frames;
            if (const u32 tid = done_tid[a].load(); tid != 0 && tid != manager_tid.load()) {
                ++e.worker;
            }
            if (d < best) {
                ++e.negative; // dispatched before its last prerequisite was seen done (e.g. a dropped or unmade edge)
                ++late_dispatch;
                continue;
            }
            e.ready_disp.Add(d - best);
            if (const u64 j = job_t[b].load(); j >= d && j != 0) {
                e.disp_job.Add(j - d);
                e.eligible.Add(j - best);
                if (const u64 s = body_t[b].load(); s >= j && s != 0) {
                    e.job_body.Add(s - j);
                }
            }
        }
        // the chain that ends the frame
        u64 total = 0;
        u32 length = 0;
        u32 cur = end;
        for (; cur != UINT32_MAX && length < 512;) {
            const s32 a = last[cur];
            if (a < 0) {
                break;
            }
            Edge& e = edges[{cur, static_cast<u32>(a)}];
            ++e.on_chain;
            const u64 j = job_t[cur].load(), t = done_t[a].load(), dn = done_t[cur].load();
            ChainNode& cn = chain_nodes[cur];
            ++cn.count;
            if (j > t && t != 0) {
                total += j - t;
                cn.gap_ns += j - t;
            }
            if (dn > j && j != 0) {
                cn.span_ns += dn - j;
            }
            ++length;
            cur = static_cast<u32>(a);
        }
        if (cur != UINT32_MAX) { // the root the chain starts at
            const u64 j = job_t[cur].load(), dn = done_t[cur].load();
            ChainNode& cn = chain_nodes[cur];
            ++cn.count;
            if (dn > j && j != 0) {
                cn.span_ns += dn - j;
            }
            if (end_t > j && j != 0) {
                chain_whole.Add(end_t - j);
            }
        }
        const u64 now = FrameTimeline::Now();
        if (last_close_t != 0) {
            frame_period.Add(now - last_close_t);
        }
        last_close_t = now;
        chain_gap_total.Add(total);
        chain_len.Add(length);
    }
    for (u32 b = 0; b < n; ++b) {
        disp_t[b].store(0), job_t[b].store(0), body_t[b].store(0), done_t[b].store(0), done_tid[b].store(0);
    }
}

void SetOnce(std::atomic<u64>& field, u64 value) {
    u64 zero = 0;
    field.compare_exchange_strong(zero, value, std::memory_order_relaxed);
}

std::string NodeName(u64 node) {
    if (!Plausible(node)) {
        return fmt::format("{:#x}", node);
    }
    const u64 table = Global(0x02716230);
    for (const u32 off : {0x10u, 0x14u, 0x18u, 0x1cu, 0x20u, 0x8u, 0xcu, 0x24u, 0x28u}) {
        const u32 id = R<u32>(node + off);
        if (id == 0 || id > 400000) {
            continue;
        }
        if (R<u64>(table + 0x20ull * id + 0x18) == node) {
            const u64 text = R<u64>(table + 0x20ull * id);
            if (Plausible(text & ~7ull)) {
                return std::string(reinterpret_cast<const char*>(text));
            }
        }
    }
    return fmt::format("vt {:#x}", Ghidra(R<u64>(node)));
}

nlohmann::json Pct(const Series& s) {
    if (s.v.empty()) {
        return nullptr;
    }
    std::vector<u32> v = s.v;
    std::sort(v.begin(), v.end());
    const auto at = [&](double q) { return v[std::min<size_t>(v.size() - 1, static_cast<size_t>(q * static_cast<double>(v.size())))] / 1000.0; };
    return {{"n", v.size()}, {"p50_us", at(0.5)}, {"p90_us", at(0.9)}};
}
double P50(const Series& s) {
    if (s.v.empty()) {
        return 0.0;
    }
    std::vector<u32> v = s.v;
    std::nth_element(v.begin(), v.begin() + static_cast<long>(v.size() / 2), v.end());
    return v[v.size() / 2] / 1000.0;
}

nlohmann::json Endpoint(const DebugServer::Params& p) {
    std::lock_guard lock(stats_lock);
    if (p.contains("reset")) {
        edges.clear(), poll_sites.clear(), dispatch_sites.clear(), chain_gap_total.v.clear(), chain_len.v.clear();
        chain_nodes.clear(), chain_whole.v.clear(), frame_period.v.clear(), last_close_t = 0;
        frames_closed = roots = missing_done = late_dispatch = polls = 0;
        return {{"reset", true}};
    }
    nlohmann::json j;
    j["on"] = On();
    j["frames_closed"] = frames_closed;
    j["graph_runs"] = runs;
    j["polls"] = polls;
    j["jobs_seen"] = jobs_seen.load();
    j["jobs_unknown_owner"] = jobs_unknown_owner.load();
    j["done_marks"] = done_marks.load();
    j["roots"] = roots;
    j["missing_done"] = missing_done;
    j["dispatched_before_done"] = late_dispatch;
    j["manager_tid"] = manager_tid.load();
    j["last_job_done_tid"] = last_job_tid.load();
    j["last_manager_observed_tid"] = last_inline_tid.load();
    j["poll_expected"] = fmt::format("{:#x}", PollSiteExpected);
    for (const auto& [k, c] : poll_sites) {
        j["poll_sites"].push_back({{"manager", fmt::format("{:#x}", k.first)}, {"ret", fmt::format("{:#x}", k.second)}, {"calls", c}});
    }
    for (const auto& [k, c] : dispatch_sites) {
        j["dispatch_sites"].push_back({{"ret", fmt::format("{:#x}", k.second)}, {"calls", c}});
    }
    if (const u64 g = R<u64>(Global(0x06832568)); Plausible(g)) {
        j["limiter_mode"] = R<u32>(g + 0x19c);
    }
    j["chain_gap_total_per_frame"] = Pct(chain_gap_total);
    j["chain_length"] = Pct(chain_len);
    const u32 n = node_count.load();
    std::vector<std::string> names(n);
    for (u32 i = 0; i < n; ++i) {
        names[i] = NodeName(node_ptr[i]);
    }
    j["chain_whole"] = Pct(chain_whole);
    j["frame_period"] = Pct(frame_period);
    {
        std::vector<std::pair<double, nlohmann::json>> rows;
        const double fr = static_cast<double>(frames_closed ? frames_closed : 1);
        for (const auto& [node, cn] : chain_nodes) {
            const double span = static_cast<double>(cn.span_ns) / fr / 1e6, gap = static_cast<double>(cn.gap_ns) / fr / 1e6;
            rows.push_back({span + gap, {{"node", node < n ? names[node] : std::string("?")}, {"on_chain", static_cast<double>(cn.count) / fr},
                                         {"span_ms_per_frame", span}, {"gap_ms_per_frame", gap},
                                         {"span_ms_when_on", cn.count ? static_cast<double>(cn.span_ns) / static_cast<double>(cn.count) / 1e6 : 0.0}}});
        }
        std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
        for (auto& r : rows) {
            j["chain_nodes"].push_back(std::move(r.second));
        }
    }
    if (p.contains("graph")) {
        for (u32 i = 0; i < n; ++i) {
            nlohmann::json deps = nlohmann::json::array();
            for (const u32 d : deps_now[i]) {
                deps.push_back(names[d]);
            }
            j["graph"].push_back({{"node", names[i]}, {"deps", deps}});
        }
    }
    struct Row {
        double score;
        nlohmann::json row;
    };
    std::vector<Row> rows;
    for (const auto& [k, e] : edges) {
        if (e.frames == 0) {
            continue;
        }
        const double chain = static_cast<double>(e.on_chain) / static_cast<double>(frames_closed ? frames_closed : 1);
        const double worker = static_cast<double>(e.worker) / static_cast<double>(e.frames);
        const double elig = P50(e.eligible);
        rows.push_back({elig * chain * worker,
                        {{"to", names[k.first]},
                         {"from", names[k.second]},
                         {"frames", e.frames},
                         {"worker_supplied", worker},
                         {"on_end_chain", chain},
                         {"dispatched_before_done", e.negative},
                         {"done_to_dispatch", Pct(e.ready_disp)},
                         {"dispatch_to_job", Pct(e.disp_job)},
                         {"job_to_body", Pct(e.job_body)},
                         {"eligible_done_to_job", Pct(e.eligible)}}});
    }
    std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.score > b.score; });
    const size_t top = p.contains("all") ? rows.size() : std::min<size_t>(rows.size(), 40);
    for (size_t i = 0; i < top; ++i) {
        rows[i].row["score_us"] = rows[i].score;
        j["edges"].push_back(rows[i].row);
    }
    return j;
}

void RegisterEndpoint() {
    static std::once_flag once;
    std::call_once(once, [] {
        DebugServer::Register("/graph_census",
                              "stage 2b (TLG_GRAPH_CENSUS=1): live task graph hand-off gaps per edge; ?graph=1 the runtime graph, ?all=1 every edge, ?reset=1",
                              Endpoint);
    });
}

// the per-frame manager's run step (0x01e4a040, vtable + 0x58): called several times a frame (measured ~5.7), so it only counts; the frame is closed
// when a node is dispatched a second time (OnDispatch)
u64 PS4_SYSV_ABI RunHook(u64 manager, u64, u64, u64, u64, u64, u64, u64) {
    if (!On()) {
        return 0;
    }
    RegisterEndpoint();
    std::lock_guard lock(stats_lock);
    ++runs;
    manager_tid.store(FrameTimeline::ThreadId());
    (void)manager;
    return 0;
}
} // namespace

bool On() {
    static const bool on = [] {
        const char* v = std::getenv("TLG_GRAPH_CENSUS");
        return v != nullptr && v[0] == '1';
    }();
    return on;
}

void OnPoll(u64 manager, u64 ret) {
    if (!On()) {
        return;
    }
    std::lock_guard lock(stats_lock);
    ++polls;
    if (poll_sites.size() < 64) {
        ++poll_sites[{manager, Ghidra(ret)}];
    } else if (const auto it = poll_sites.find({manager, Ghidra(ret)}); it != poll_sites.end()) {
        ++it->second;
    }
}

void OnDispatch(u64 node, u64 ret) {
    if (!On() || !Plausible(node)) {
        return;
    }
    const u64 site = Ghidra(ret);
    {
        std::lock_guard lock(stats_lock);
        if (dispatch_sites.size() < 64 || dispatch_sites.contains({0, site})) {
            ++dispatch_sites[{0, site}];
        }
    }
    if (site != FrameRunnerDispatchRet) {
        return;
    }
    const u64 now = FrameTimeline::Now();
    const s32 b = Insert(node);
    if (b < 0) {
        return;
    }
    std::lock_guard lock(stats_lock);
    if (disp_t[b].load() != 0) { // dispatched again without a frame boundary seen: close the frame here
        CloseFrame();
    }
    // the runtime prerequisites now (the limiter may have made or unmade edges)
    std::vector<u32>& deps = deps_now[b];
    deps.clear();
    const u64 arr = R<u64>(node + 0x40);
    const u32 count = R<u32>(node + 0x48);
    for (u32 i = 0; Plausible(arr) && i < count && i < 128; ++i) {
        const u64 dep = R<u64>(arr + 8ull * i);
        if (Plausible(dep)) {
            if (const s32 a = Insert(dep); a >= 0) {
                deps.push_back(static_cast<u32>(a));
                if (done_t[a].load() == 0 && Finished(dep)) {
                    // done without a job of ours seeing it (a node with no jobs): the first sight is now, on the manager
                    SetOnce(done_t[a], now);
                    done_tid[a].store(FrameTimeline::ThreadId());
                    last_inline_tid.store(FrameTimeline::ThreadId());
                }
            }
        }
    }
    disp_t[b].store(now);
}

void OnJobStart(u64 owner) {
    if (!On()) {
        return;
    }
    jobs_seen.fetch_add(1, std::memory_order_relaxed);
    const s32 i = Find(owner);
    if (i < 0) {
        jobs_unknown_owner.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    SetOnce(job_t[i], FrameTimeline::Now());
}

void OnBodyStart(u64 owner) {
    if (!On()) {
        return;
    }
    if (const s32 i = Find(owner); i >= 0) {
        SetOnce(body_t[i], FrameTimeline::Now());
    }
}

void OnJobEnd(u64 owner) {
    if (!On()) {
        return;
    }
    const s32 i = Find(owner);
    if (i < 0 || done_t[i].load(std::memory_order_relaxed) != 0 || !Finished(owner)) {
        return;
    }
    u64 zero = 0;
    if (done_t[i].compare_exchange_strong(zero, FrameTimeline::Now())) {
        done_tid[i].store(FrameTimeline::ThreadId());
        last_job_tid.store(FrameTimeline::ThreadId());
        done_marks.fetch_add(1, std::memory_order_relaxed);
    }
}

u64 FindHandler(const char* name) {
    if (std::string(name) == "graph_census_run") {
        return reinterpret_cast<u64>(&RunHook);
    }
    return 0;
}

std::string NodeNameOf(u64 node) {
    return NodeName(node);
}

} // namespace Core::GraphCensus
