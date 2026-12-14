// SPDX-License-Identifier: GPL-2.0-or-later
// COORD-1212-bazzite: switches, C4 identity / diagnostics (see native_coord.h). C5a and C5b add their parts below.
#include "native/native_coord.h"
#include "native/native_coord_frame.h"
#include "native/native_coord_late.h"
#include <algorithm>
#include <array>
#include <tuple>
#include <chrono>
#include <cstdlib>
#include <mutex>
#include <string>
#include <vector>
#include <nlohmann/json.hpp>
#include "common/logging/log.h"
#include "native/native_debug_server.h"
#include "native/native_vkb.h"
#include "native/native_coord_trace.h"
#include "native/shadps4/video_core/renderer_vulkan/vk_common.h"
#include <deque>
#include <map>
#include <shared_mutex>
#include <unordered_map>

namespace Core::Vkb::Coord {
namespace {

bool EnvOn(const char* name) {
    const char* e = std::getenv(name);
    return e != nullptr && e[0] == '1';
}
u32 EnvU32(const char* name, u32 fallback) {
    const char* e = std::getenv(name);
    return e != nullptr && e[0] != 0 ? static_cast<u32>(std::strtoul(e, nullptr, 10)) : fallback;
}
const bool split_default = EnvOn("TLG_COORD_SPLIT_SUBMIT");
const u32 split_min_default = EnvU32("TLG_COORD_SPLIT_MIN", 64);
const u32 sched_default = EnvU32("TLG_COORD_SCHED", 0);
const bool route_default = EnvOn("TLG_COORD_COMPUTE_ROUTE");
std::atomic<bool> split_submit{split_default};
std::atomic<u32> split_min{split_min_default};
std::atomic<u32> sched{sched_default};
std::atomic<bool> compute_route{route_default};
const u32 route_kinds_default = EnvU32("TLG_COORD_ROUTE_KINDS", 15), route_queue_default = EnvU32("TLG_COORD_ROUTE_QUEUE", 0);
std::atomic<u32> route_kinds{route_kinds_default}, route_queue{route_queue_default};
const bool route_strict_default = EnvU32("TLG_COORD_ROUTE_STRICT", 0) != 0;
std::atomic<bool> route_strict{route_strict_default};
const bool declare_default = EnvU32("TLG_COORD_DECLARE", 0) != 0;
std::atomic<bool> declare_on{declare_default};
const bool cpu_boundary_default = EnvU32("TLG_COORD_CPU_BOUNDARY", 0) != 0;
std::atomic<bool> cpu_boundary{cpu_boundary_default};
const bool unified_default = EnvU32("TLG_COORD_UNIFIED", 0) != 0;
/// C6d: the declaration audit runs on every Nth value (1: every value, the default; 0: none). The scheduler never reads it: a verification, not a decision.
const u32 audit_default = EnvU32("TLG_COORD_AUDIT", 1);
std::atomic<u32> audit_every{audit_default};
std::atomic<u64> c_fp_submit_ns{0}, c_fp_submit_n{0}, c_audit_ns{0}, c_audit_n{0}, c_audit_skipped{0};
std::atomic<bool> unified{unified_default};

std::atomic<u64> c_split_proposed{0}, c_chunks{0}, c_chunks_last{0}, c_chunk_weight{0}, c_split_values{0};
std::array<std::atomic<u64>, static_cast<size_t>(HoldWhy::Count)> c_split_held{};
std::array<std::atomic<u64>, static_cast<size_t>(Step::Count)> c_steps{};

u64 NowNs() {
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

/// The last batches' steps (a ring), for the report: where the time between publication and completion goes
struct BatchLife {
    u64 batch{};
    std::array<u64, static_cast<size_t>(Step::Count)> t{};
};
constexpr u32 LifeRing = 256;
std::mutex life_mutex;
std::array<BatchLife, LifeRing> lives{};

nlohmann::json C4Report() {
    nlohmann::json held = nlohmann::json::object();
    static constexpr const char* names[] = {"not_released", "below_min", "query_open", "switch_off"};
    for (size_t i = 0; i < c_split_held.size(); ++i) {
        held[names[i]] = c_split_held[i].load();
    }
    // the median gap between steps over the ring (us), for the batches that reached each pair
    nlohmann::json gaps = nlohmann::json::object();
    {
        std::scoped_lock lock{life_mutex};
        static constexpr const char* pairs[] = {"published_to_recorded", "recorded_to_authorized", "authorized_to_submitted", "submitted_to_completed"};
        for (u32 s = 0; s + 1 < static_cast<u32>(Step::Count); ++s) {
            std::vector<s64> d;
            for (const BatchLife& l : lives) {
                if (l.t[s] != 0 && l.t[s + 1] != 0) {
                    d.push_back((static_cast<s64>(l.t[s + 1]) - static_cast<s64>(l.t[s])) / 1000);
                }
            }
            std::sort(d.begin(), d.end());
            gaps[pairs[s]] = d.empty() ? nlohmann::json(nullptr) : nlohmann::json(d[d.size() / 2]);
        }
    }
    return {{"split_proposed", c_split_proposed.load()}, {"chunks_submitted", c_chunks.load()}, {"chunks_last", c_chunks_last.load()},
            {"values_split", c_split_values.load()}, {"chunk_draws", c_chunk_weight.load()}, {"held_because", held},
            {"steps_noted", {{"published", c_steps[0].load()}, {"recorded", c_steps[1].load()}, {"authorized", c_steps[2].load()}, {"submitted", c_steps[3].load()},
                             {"completed", c_steps[4].load()}}},
            {"median_step_gap_us", gaps}};
}

std::mutex extra_mutex;
std::vector<std::pair<std::string, nlohmann::json (*)()>> extra_reports;
nlohmann::json Endpoint(const Core::DebugServer::Params& p) {
    if (p.contains("off")) {
        split_submit.store(split_default), split_min.store(split_min_default), sched.store(sched_default), compute_route.store(route_default);
        route_kinds.store(route_kinds_default), route_queue.store(route_queue_default), route_strict.store(route_strict_default);
        declare_on.store(declare_default);
        cpu_boundary.store(cpu_boundary_default);
        unified.store(unified_default);
        audit_every.store(audit_default);
        Graph::SetOn(Graph::EnvDefault());
        LateWrite::SetOn(LateWrite::EnvDefault());
    }
    if (const auto it = p.find("unified"); it != p.end()) {
        unified.store(it->second == "1");
    }
    if (const auto it = p.find("cpu_boundary"); it != p.end()) {
        cpu_boundary.store(it->second == "1");
    }
    if (const auto it = p.find("late_audit"); it != p.end()) {
        LateWrite::SetOn(it->second == "1");
    }
    if (const auto it = p.find("split_submit"); it != p.end()) {
        split_submit.store(it->second == "1");
    }
    if (const auto it = p.find("split_min"); it != p.end()) {
        split_min.store(std::max<u32>(1, static_cast<u32>(std::strtoul(it->second.c_str(), nullptr, 10))));
    }
    if (const auto it = p.find("sched"); it != p.end()) {
        sched.store(std::min<u32>(2, static_cast<u32>(std::strtoul(it->second.c_str(), nullptr, 10))));
    }
    if (const auto it = p.find("compute_route"); it != p.end()) {
        compute_route.store(it->second == "1");
    }
    if (const auto it = p.find("route_kinds"); it != p.end()) {
        route_kinds.store(static_cast<u32>(std::strtoul(it->second.c_str(), nullptr, 10)));
    }
    if (const auto it = p.find("graph"); it != p.end()) {
        Graph::SetOn(it->second == "1");
    }
    if (const auto it = p.find("audit"); it != p.end()) {
        audit_every.store(static_cast<u32>(std::strtoul(it->second.c_str(), nullptr, 10)));
    }
    if (p.contains("graph_reset")) {
        Graph::ResetStats();
    }
    if (const auto it = p.find("declare"); it != p.end()) {
        declare_on.store(it->second == "1");
    }
    if (const auto it = p.find("route_strict"); it != p.end()) {
        route_strict.store(it->second == "1");
    }
    if (const auto it = p.find("route_queue"); it != p.end()) {
        route_queue.store(static_cast<u32>(std::strtoul(it->second.c_str(), nullptr, 10)));
    }
    if (p.size() != 0) {
        LOG_INFO(Render_Vulkan, "COORD-1212-bazzite configuration: {}", Config().dump());
    }
    nlohmann::json out = {{"config", Config()}, {"c4", C4Report()}, {"c5a", SchedReport()}, {"c5b", RouteReport()}};
    {
        std::scoped_lock lock{extra_mutex};
        for (const auto& [name, report] : extra_reports) {
            out[name] = report();
        }
    }
    return out;
}

struct Registrar {
    Registrar() {
        Core::DebugServer::Register("/coord", "COORD-1212-bazzite C4/C5: ?split_submit=0|1&split_min=N&sched=0|1|2&compute_route=0|1 (live), ?off: defaults; report",
                                    Endpoint);
    }
};
} // namespace

void Init() {
    static Registrar registrar; // (at the stream's Init: the debug server's registry exists then)
}
void AddReport(const char* name, nlohmann::json (*report)()) {
    std::scoped_lock lock{extra_mutex};
    for (auto& [n, r] : extra_reports) {
        if (n == name) {
            r = report;
            return;
        }
    }
    extra_reports.emplace_back(name, report);
}
nlohmann::json Report() {
    return Endpoint({});
}

bool SplitSubmit() {
    return split_submit.load(std::memory_order_relaxed);
}
u32 SplitMin() {
    return split_min.load(std::memory_order_relaxed);
}
u32 Sched() {
    return sched.load(std::memory_order_relaxed);
}
bool ComputeRoute() {
    return compute_route.load(std::memory_order_relaxed);
}
u32 RouteKinds() {
    return route_kinds.load(std::memory_order_relaxed);
}
bool UnifiedWorkers() {
    return unified.load(std::memory_order_relaxed);
}
bool CpuConsumerBoundary() {
    return cpu_boundary.load(std::memory_order_relaxed);
}
bool DeclareOn() {
    return declare_on.load(std::memory_order_relaxed);
}
bool AuditWanted(u64 value) {
    const u32 n = audit_every.load(std::memory_order_relaxed);
    if (n != 0 && value % n == 0) {
        return true;
    }
    c_audit_skipped.fetch_add(1, std::memory_order_relaxed);
    return false;
}
void NoteFootprintSubmit(u64 ns, u64 audit_ns) {
    c_fp_submit_ns.fetch_add(ns, std::memory_order_relaxed);
    c_fp_submit_n.fetch_add(1, std::memory_order_relaxed);
    c_audit_ns.fetch_add(audit_ns, std::memory_order_relaxed);
}
void NoteAudit(u64 ns) {
    c_audit_ns.fetch_add(ns, std::memory_order_relaxed);
    c_audit_n.fetch_add(1, std::memory_order_relaxed);
}
bool RouteStrict() {
    return route_strict.load(std::memory_order_relaxed);
}
u32 RouteQueue() {
    return route_queue.load(std::memory_order_relaxed);
}
bool NeedsOwner() {
    return SplitSubmit() || Sched() != 0 || ComputeRoute() || Graph::On(); // (shadow scheduling observes the owner's pending values too; C5f: the pool records out of order)
}
nlohmann::json Config();

void NoteSplitProposed() {
    c_split_proposed.fetch_add(1, std::memory_order_relaxed);
}
void NoteSplitHeld(HoldWhy why) {
    c_split_held[static_cast<size_t>(why)].fetch_add(1, std::memory_order_relaxed);
}
void NoteChunk(u64 value, u32 index, u32 weight, bool last) {
    (void)value;
    if (last) {
        c_chunks_last.fetch_add(1, std::memory_order_relaxed);
        if (index != 0) {
            c_split_values.fetch_add(1, std::memory_order_relaxed);
        }
        return;
    }
    c_chunks.fetch_add(1, std::memory_order_relaxed);
    c_chunk_weight.fetch_add(weight, std::memory_order_relaxed);
}
void NoteBatchStep(u64 batch, Step step) {
    c_steps[static_cast<size_t>(step)].fetch_add(1, std::memory_order_relaxed);
    std::scoped_lock lock{life_mutex};
    BatchLife& l = lives[batch % LifeRing];
    if (l.batch != batch) {
        l = BatchLife{};
        l.batch = batch;
    }
    if (l.t[static_cast<size_t>(step)] == 0) {
        l.t[static_cast<size_t>(step)] = NowNs();
    }
}
u32 CurrentFrame() {
    return static_cast<u32>(Core::Vkb::Flips());
}

// ------------------------------------------------------------------------------------------------ C5a
namespace {
std::shared_mutex gen_mutex;
std::unordered_map<u64, u32> generations; ///< (gen_mutex) handles retired at least once: their current generation
std::unordered_map<u64, u32> image_aspects; ///< (gen_mutex)
std::unordered_map<u64, u32> image_layouts; ///< (gen_mutex) C6 D10: images not in GENERAL (rare)
/// C6d: each thread's last generations, direct-mapped by handle; an entry counts only while no handle was retired since it was read (the epoch), as the one-entry
/// cache before it did. The lookups it saves took the shared generation lock (lanes, recorder and resolver all add footprints).
struct GenSlot {
    u64 handle = 0, epoch = ~0ull;
    u32 value = 0;
};
constexpr size_t GenSlots = 1024; // (64 hit 66% of the uses: the per-submission working set is larger)
thread_local std::array<GenSlot, GenSlots> t_gen{};
std::atomic<u64> c_gen_hits{0}, c_gen_lookups{0};
thread_local u64 t_gen_hits = 0, t_gen_lookups = 0;
std::atomic<u64> retire_epoch{0}; ///< one per Retire: a thread's cached generation is good only while no handle was retired since (a retired handle can come back)
std::atomic<u64> c_retired{0};

bool Overlap(const Range& a, const Range& b) {
    return a.handle == b.handle && a.generation == b.generation && a.begin < b.end && b.begin < a.end;
}

std::mutex declared_mutex;
std::map<u64, Footprint> declared; ///< (declared_mutex) by value

std::array<std::atomic<u64>, static_cast<size_t>(Verdict::Count)> c_verdicts{};
std::array<std::atomic<u64>, 5> c_deps{};
std::atomic<u64> c_fp_seen{0}, c_fp_known{0}, c_fp_ranges{0};
std::array<std::atomic<u64>, 8> c_fp_unknown_bit{};
std::atomic<u64> c_decl_audited{0}, c_decl_clean{0}, c_decl_miss_values{0}, c_decl_miss_resource{0}, c_decl_miss_range{0}, c_decl_miss_write{0},
    c_decl_unknown{0}; ///< C6 D5 audit
std::atomic<u64> c_proposals{0}, c_issued{0}, c_cycles{0}, c_windows{0}, c_window_most{0}, c_producer_authorized{0}, c_barrier_narrowable{0};
struct ProposalRow {
    u64 value, blocked_by;
    u8 verdict, dep;
    bool issued;
};
std::mutex rows_mutex;
std::deque<ProposalRow> rows; ///< the last proposals (C6 compares them with the original order)
std::array<std::atomic<u64>, 4096> value_decisions{}; ///< per value slot: value << 3 | conflict << 2 | issued << 1 | any
} // namespace

void Footprint::Add(u64 handle, u64 begin, u64 end, bool write, u8 agent, bool image) {
    if (handle == 0) {
        return;
    }
    ++uses;
    u32 gen = 0;
    const u64 epoch = retire_epoch.load(std::memory_order_acquire);
    GenSlot& slot = t_gen[(handle * 0x9E3779B97F4A7C15ull) >> 54]; // (Fibonacci hash: the handles are aligned pointers; 1024 slots)
    if (slot.handle == handle && slot.epoch == epoch) {
        gen = slot.value;
        ++t_gen_hits;
    } else {
        gen = Generation(handle);
        slot = {handle, epoch, gen};
        if ((++t_gen_lookups & 255) == 0) { // (the counters in batches: no shared write per use)
            c_gen_lookups.fetch_add(256, std::memory_order_relaxed);
            c_gen_hits.fetch_add(t_gen_hits, std::memory_order_relaxed);
            t_gen_hits = 0;
        }
    }
    // merge into an entry of the same resource and kind whose range touches (most uses repeat the last one or two resources)
    const size_t n = ranges.size();
    for (size_t i = n; i > 0 && i + 8 > n; --i) {
        Range& r = ranges[i - 1];
        if (r.handle == handle && r.generation == gen && r.write == write && r.image == image && begin <= r.end && r.begin <= end) {
            r.begin = std::min(r.begin, begin), r.end = std::max(r.end, end), r.agents |= agent;
            return;
        }
    }
    ranges.push_back({handle, gen, image, write, agent, begin, end});
}
void Footprint::Merge(const Footprint& other) {
    for (const Range& r : other.ranges) {
        ranges.push_back(r);
    }
    unknown |= other.unknown;
    uses += other.uses;
}
void Footprint::Clear() {
    ranges.clear();
    unknown = UnknownNone;
    uses = 0;
    declared = false;
    sealed = false;
}
void Footprint::Seal() {
    std::sort(ranges.begin(), ranges.end(), [](const Range& a, const Range& b) {
        return std::tie(a.handle, a.generation, a.write, a.begin) < std::tie(b.handle, b.generation, b.write, b.begin);
    });
    size_t out = 0;
    for (size_t i = 0; i < ranges.size(); ++i) {
        if (out != 0) {
            Range& last = ranges[out - 1];
            const Range& r = ranges[i];
            if (last.handle == r.handle && last.generation == r.generation && last.write == r.write && r.begin <= last.end) {
                last.end = std::max(last.end, r.end), last.agents |= r.agents, last.image |= r.image;
                continue;
            }
        }
        ranges[out++] = ranges[i];
    }
    ranges.resize(out);
    sealed = true;
}

u32 Generation(u64 handle) {
    std::shared_lock lock{gen_mutex};
    const auto it = generations.find(handle);
    return it != generations.end() ? it->second : 0u;
}
void Retire(u64 handle) {
    std::unique_lock lock{gen_mutex};
    ++generations[handle];
    retire_epoch.fetch_add(1, std::memory_order_release);
    image_aspects.erase(handle);
    image_layouts.erase(handle);
    c_retired.fetch_add(1, std::memory_order_relaxed);
}
void NoteImage(u64 handle, u32 aspect) {
    std::unique_lock lock{gen_mutex};
    image_aspects[handle] = aspect;
}
void NoteImageLayout(u64 handle, u32 layout) {
    std::unique_lock lock{gen_mutex};
    if (layout == 1u /* VK_IMAGE_LAYOUT_GENERAL */) {
        image_layouts.erase(handle);
    } else {
        image_layouts[handle] = layout;
    }
}
u32 ImageLayout(u64 handle) {
    std::shared_lock lock{gen_mutex};
    const auto it = image_layouts.find(handle);
    return it != image_layouts.end() ? it->second : 1u;
}
u32 ImageAspect(u64 handle) {
    std::shared_lock lock{gen_mutex};
    const auto it = image_aspects.find(handle);
    return it != image_aspects.end() ? it->second : 0u;
}

namespace {
/// Calls f(l, e) for every pair of entries of the same resource whose ranges overlap (both sealed: a merge over the sorted resources; unsealed: all pairs)
template <class F>
void ForOverlaps(const Footprint& later, const Footprint& earlier, F&& f) {
    const auto key = [](const Range& r) { return std::pair{r.handle, r.generation}; };
    if (!later.sealed || !earlier.sealed) {
        for (const Range& l : later.ranges) {
            for (const Range& e : earlier.ranges) {
                if (Overlap(l, e) && !f(l, e)) {
                    return;
                }
            }
        }
        return;
    }
    size_t i = 0, j = 0;
    const auto& L = later.ranges;
    const auto& E = earlier.ranges;
    while (i < L.size() && j < E.size()) {
        const auto kl = key(L[i]), ke = key(E[j]);
        if (kl < ke) {
            ++i;
        } else if (ke < kl) {
            ++j;
        } else {
            size_t i2 = i, j2 = j;
            while (i2 < L.size() && key(L[i2]) == kl) {
                ++i2;
            }
            while (j2 < E.size() && key(E[j2]) == ke) {
                ++j2;
            }
            for (size_t a = i; a < i2; ++a) {
                for (size_t b = j; b < j2; ++b) {
                    if (Overlap(L[a], E[b]) && !f(L[a], E[b])) {
                        return;
                    }
                }
            }
            i = i2, j = j2;
        }
    }
}
} // namespace
Dep DependsOn(const Footprint& later, const Footprint& earlier) {
    if (!later.Known() || !earlier.Known()) {
        return Dep::Unknown;
    }
    Dep found = Dep::None;
    ForOverlaps(later, earlier, [&](const Range& l, const Range& e) {
        if (!(l.write || e.write)) {
            return true;
        }
        const Dep d = e.write ? (l.write ? Dep::Waw : Dep::Raw) : Dep::War;
        found = d;
        return d != Dep::Raw; // (the strongest: data flows; stop there)
    });
    return found;
}
u64 StagesOf(u8 agents) {
    u64 s = 0;
    if (agents & AgentGraphics) {
        s |= VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT;
    }
    if (agents & AgentCompute) {
        s |= VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT;
    }
    if (agents & AgentTransfer) {
        s |= VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
    }
    if (agents & AgentHost) {
        s |= VK_PIPELINE_STAGE_2_HOST_BIT;
    }
    return s != 0 ? s : VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
}
BarrierSpec BarrierFor(const Footprint& later, const Footprint& earlier) {
    BarrierSpec b{};
    if (!later.Known() || !earlier.Known()) { // an ordering boundary: the full barrier
        return {true, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT};
    }
    u8 src = 0, dst = 0;
    bool src_write = false, dst_write = false, dst_read = false;
    ForOverlaps(later, earlier, [&](const Range& l, const Range& e) {
        if (l.write || e.write) {
            src |= e.agents, dst |= l.agents;
            src_write |= e.write;
            (l.write ? dst_write : dst_read) = true;
        }
        return true;
    });
    if (src == 0) {
        return b;
    }
    b.needed = true;
    b.src_stages = StagesOf(src);
    b.src_access = src_write ? VK_ACCESS_2_MEMORY_WRITE_BIT : 0; // (write after read: an execution dependency only)
    b.dst_stages = StagesOf(dst);
    b.dst_access = (dst_read ? VK_ACCESS_2_MEMORY_READ_BIT : 0) | (dst_write ? VK_ACCESS_2_MEMORY_WRITE_BIT : 0);
    return b;
}

std::vector<Decision> Propose(std::span<const Unit> window, std::span<const Edge> extra_edges) {
    const size_t n = window.size();
    std::vector<Decision> out(n);
    c_windows.fetch_add(1, std::memory_order_relaxed);
    if (n > c_window_most.load(std::memory_order_relaxed)) {
        c_window_most.store(n, std::memory_order_relaxed);
    }
    // the edges: j depends on i (i < j) by footprint; plus the cross-queue waits handed in
    std::vector<std::vector<u32>> preds(n);
    std::vector<Dep> first_dep(n, Dep::None);
    std::vector<u64> first_by(n, 0);
    for (size_t j = 0; j < n; ++j) {
        for (size_t i = 0; i < j; ++i) {
            const Footprint* a = window[j].fp;
            const Footprint* b = window[i].fp;
            Dep d = Dep::Unknown;
            if (a != nullptr && b != nullptr) {
                d = DependsOn(*a, *b);
            }
            if (d != Dep::None) {
                preds[j].push_back(static_cast<u32>(i));
                if (first_dep[j] == Dep::None) {
                    first_dep[j] = d, first_by[j] = window[i].value;
                }
                c_deps[static_cast<size_t>(d)].fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
    std::unordered_map<u64, u32> index;
    for (size_t i = 0; i < n; ++i) {
        index[window[i].value] = static_cast<u32>(i);
    }
    std::vector<std::vector<u32>> forced(n); ///< preds from the handed-in edges (cross-queue waits, the frame graph): binding whatever the footprints say
    for (const Edge& e : extra_edges) {
        const auto f = index.find(e.from), t = index.find(e.to);
        if (f != index.end() && t != index.end()) {
            preds[t->second].push_back(f->second);
            forced[t->second].push_back(f->second);
        }
    }
    // acyclic? (Kahn over the whole window)
    std::vector<u32> indegree(n, 0);
    std::vector<std::vector<u32>> succ(n);
    for (size_t j = 0; j < n; ++j) {
        for (const u32 i : preds[j]) {
            succ[i].push_back(static_cast<u32>(j));
            ++indegree[j];
        }
    }
    std::vector<u32> queue;
    for (size_t i = 0; i < n; ++i) {
        if (indegree[i] == 0) {
            queue.push_back(static_cast<u32>(i));
        }
    }
    size_t seen = 0;
    std::vector<bool> acyclic(n, false);
    while (!queue.empty()) {
        const u32 i = queue.back();
        queue.pop_back();
        acyclic[i] = true;
        ++seen;
        for (const u32 j : succ[i]) {
            if (--indegree[j] == 0) {
                queue.push_back(j);
            }
        }
    }
    if (seen != n) {
        c_cycles.fetch_add(1, std::memory_order_relaxed);
    }
    // the verdicts: a ready unit goes ahead only when every unsubmitted unit before it is independent of it and nothing waits in a cycle
    bool all_before_ready = true;
    for (size_t j = 0; j < n; ++j) {
        const Unit& u = window[j];
        Decision& d = out[j];
        const bool ready = u.authorized && u.recorded && !u.submitted;
        if (!ready) {
            d.verdict = Verdict::HeldNotReady;
            all_before_ready = false;
            continue;
        }
        if (all_before_ready) {
            d.verdict = Verdict::InOrder; // (nothing unready before it: the original order sends it now)
            continue;
        }
        if (!acyclic[j]) {
            d.verdict = Verdict::HeldCycle;
            continue;
        }
        d.verdict = Verdict::Issue;
        for (const u32 i : preds[j]) {
            if (window[i].submitted) {
                continue;
            }
            const bool unready_pred = !(window[i].authorized && window[i].recorded);
            if (std::find(forced[j].begin(), forced[j].end(), i) != forced[j].end()) {
                d = {Verdict::HeldConflict, window[i].value, Dep::Raw}; // (a handed-in edge: its producer goes first)
                break;
            }
            const Footprint* a = u.fp;
            const Footprint* b = window[i].fp;
            const Dep dep = a != nullptr && b != nullptr ? DependsOn(*a, *b) : Dep::Unknown;
            if (dep == Dep::Unknown) {
                d = {Verdict::HeldUnknown, window[i].value, dep};
                break;
            }
            if (dep != Dep::None || !unready_pred) { // (a ready predecessor it depends on goes in order first: no jump over it either)
                d = {Verdict::HeldConflict, window[i].value, dep};
                break;
            }
        }
    }
    return out;
}

void NoteDecision(const Unit& unit, const Decision& d, bool issued) {
    c_verdicts[static_cast<size_t>(d.verdict)].fetch_add(1, std::memory_order_relaxed);
    if (d.verdict == Verdict::InOrder) {
        return;
    }
    c_proposals.fetch_add(1, std::memory_order_relaxed);
    if (issued) {
        c_issued.fetch_add(1, std::memory_order_relaxed);
    }
    Core::Vkb::CoordTrace::Ev(Core::Vkb::CoordTrace::Proposal, 0, unit.value, d.blocked_by, issued ? 1 : 0);
    {
        std::atomic<u64>& slot = value_decisions[unit.value & 4095];
        u64 old = slot.load(std::memory_order_relaxed);
        u64 bits = (old >> 3) == unit.value ? old & 7 : 0;
        bits |= 1 | (issued ? 2 : 0) | (d.verdict == Verdict::HeldConflict ? 4 : 0);
        slot.store(unit.value << 3 | bits, std::memory_order_relaxed);
    }
    std::scoped_lock lock{rows_mutex};
    rows.push_back({unit.value, d.blocked_by, static_cast<u8>(d.verdict), static_cast<u8>(d.dep), issued});
    if (rows.size() > 64) {
        rows.pop_front();
    }
}
ValueDecisions DecisionsFor(u64 value) {
    const u64 x = value_decisions[value & 4095].load(std::memory_order_relaxed);
    if ((x >> 3) != value) {
        return {};
    }
    return {true, (x & 2) != 0, (x & 4) != 0};
}
void AuditDeclared(u64 value, const Footprint& recorded) {
    std::scoped_lock lock{declared_mutex};
    const auto it = declared.find(value);
    if (it == declared.end()) {
        return;
    }
    const Footprint& d = it->second;
    c_decl_audited.fetch_add(1, std::memory_order_relaxed);
    if (!recorded.Known()) {
        c_decl_unknown.fetch_add(1, std::memory_order_relaxed); // (the recording found something a declaration cannot cover: a query, a CPU consumer, ...)
    }
    u64 res = 0, range = 0, write = 0;
    if (d.sealed) { // C6b: sorted by (handle, generation, write, begin), each (handle, generation, write) run disjoint: one binary search per recorded range
        const auto key = [](const Range& x) { return std::tie(x.handle, x.generation); };
        const auto covered = [&](u64 h, u32 g, bool w, const Range& r) { // the one candidate: the last range of the run that begins at or before r
            const Range probe{.handle = h, .generation = g, .write = w, .begin = r.begin};
            auto it = std::upper_bound(d.ranges.begin(), d.ranges.end(), probe, [](const Range& a, const Range& b) {
                return std::tie(a.handle, a.generation, a.write, a.begin) < std::tie(b.handle, b.generation, b.write, b.begin);
            });
            if (it == d.ranges.begin()) {
                return false;
            }
            --it;
            return it->handle == h && it->generation == g && it->write == w && it->begin <= r.begin && r.end <= it->end;
        };
        for (const Range& r : recorded.ranges) {
            const auto first = std::lower_bound(d.ranges.begin(), d.ranges.end(), r, [&](const Range& a, const Range& b) { return key(a) < key(b); });
            const bool same = first != d.ranges.end() && key(*first) == key(r);
            const bool as_write = same && covered(r.handle, r.generation, true, r);
            const bool as_read = same && !r.write && covered(r.handle, r.generation, false, r);
            const bool inside = as_write || as_read || (same && r.write && covered(r.handle, r.generation, false, r));
            const bool ok = as_write || as_read;
            res += !same, range += same && !inside, write += inside && !ok;
        }
    } else {
        for (const Range& r : recorded.ranges) {
            bool same = false, inside = false, ok = false;
            for (const Range& x : d.ranges) {
                if (x.handle != r.handle || x.generation != r.generation) {
                    continue;
                }
                same = true;
                if (x.begin <= r.begin && r.end <= x.end) {
                    inside = true;
                    if (x.write || !r.write) {
                        ok = true;
                        break;
                    }
                }
            }
            res += !same, range += same && !inside, write += inside && !ok;
        }
    }
    c_decl_miss_resource.fetch_add(res, std::memory_order_relaxed);
    c_decl_miss_range.fetch_add(range, std::memory_order_relaxed);
    c_decl_miss_write.fetch_add(write, std::memory_order_relaxed);
    if (res + range + write == 0 && recorded.Known()) {
        c_decl_clean.fetch_add(1, std::memory_order_relaxed);
    } else {
        c_decl_miss_values.fetch_add(1, std::memory_order_relaxed);
    }
}
void Declare(u64 value, Footprint fp) {
    fp.declared = true;
    std::scoped_lock lock{declared_mutex};
    declared[value] = std::move(fp);
}
const Footprint* Declared(u64 value) {
    std::scoped_lock lock{declared_mutex};
    const auto it = declared.find(value);
    return it != declared.end() ? &it->second : nullptr; // (std::map: stable until ForgetDeclared drops it, which only the owner does)
}
void ForgetDeclared(u64 below_value) {
    std::scoped_lock lock{declared_mutex};
    declared.erase(declared.begin(), declared.lower_bound(below_value));
}
bool ProducerAuthorizationOn() {
    return Sched() == 2;
}
void NoteProducerAuthorized() {
    c_producer_authorized.fetch_add(1, std::memory_order_relaxed);
}
void NoteFootprintSeen(const Footprint& fp) {
    c_fp_seen.fetch_add(1, std::memory_order_relaxed);
    c_fp_ranges.fetch_add(fp.ranges.size(), std::memory_order_relaxed);
    if (fp.Known()) {
        c_fp_known.fetch_add(1, std::memory_order_relaxed);
    }
    for (u32 b = 0; b < 8; ++b) {
        if (fp.unknown & (1u << b)) {
            c_fp_unknown_bit[b].fetch_add(1, std::memory_order_relaxed);
        }
    }
}
void NoteNarrowable(u32 n) {
    c_barrier_narrowable.fetch_add(n, std::memory_order_relaxed);
}
nlohmann::json SchedReport() {
    static constexpr const char* verdicts[] = {"in_order", "issue", "held_unknown", "held_conflict", "held_not_ready", "held_cycle"};
    static constexpr const char* deps[] = {"none", "raw", "war", "waw", "unknown"};
    nlohmann::json v = nlohmann::json::object(), dj = nlohmann::json::object(), last = nlohmann::json::array();
    for (size_t i = 0; i < c_verdicts.size(); ++i) {
        v[verdicts[i]] = c_verdicts[i].load();
    }
    for (size_t i = 0; i < c_deps.size(); ++i) {
        dj[deps[i]] = c_deps[i].load();
    }
    {
        std::scoped_lock lock{rows_mutex};
        for (const ProposalRow& r : rows) {
            last.push_back({{"value", r.value}, {"blocked_by", r.blocked_by}, {"verdict", verdicts[r.verdict]}, {"dep", deps[r.dep]}, {"issued", r.issued}});
        }
    }
    size_t n_declared = 0;
    {
        std::scoped_lock lock{declared_mutex};
        n_declared = declared.size();
    }
    static constexpr const char* bits[] = {"undeclared", "query", "label", "cpu_consumer", "present", "incomplete", "pending_write", "cancelled"};
    nlohmann::json ub = nlohmann::json::object();
    for (u32 b = 0; b < 8; ++b) {
        ub[bits[b]] = c_fp_unknown_bit[b].load();
    }
    const u64 seen = c_fp_seen.load();
    return {{"footprints", {{"complete_seen", seen}, {"trusted", c_fp_known.load()}, {"untrusted_because", ub},
                            {"mean_ranges", seen != 0 ? c_fp_ranges.load() / seen : 0}}},
            {"windows", c_windows.load()}, {"window_most", c_window_most.load()}, {"verdicts", v}, {"edges_by_dep", dj}, {"proposals", c_proposals.load()},
            {"issued_ahead", c_issued.load()},
            {"declarations", {{"audited", c_decl_audited.load()}, {"clean", c_decl_clean.load()}, {"values_missed", c_decl_miss_values.load()},
                              {"ranges_undeclared_resource", c_decl_miss_resource.load()}, {"ranges_outside_declared", c_decl_miss_range.load()},
                              {"writes_declared_as_reads", c_decl_miss_write.load()}, {"recorded_unknown", c_decl_unknown.load()},
                              {"skipped_by_rate", c_audit_skipped.load()}}},
            {"generation_cache", {{"lookups", c_gen_lookups.load()}, {"hits", c_gen_hits.load()}}},
            {"footprint_at_submit", {{"n", c_fp_submit_n.load()}, {"mean_ns", c_fp_submit_n.load() != 0 ? c_fp_submit_ns.load() / c_fp_submit_n.load() : 0},
                                     {"audit_mean_ns", c_audit_n.load() != 0 ? c_audit_ns.load() / c_audit_n.load() : 0}, {"audits_on_submitter", c_audit_n.load()}}}, {"cycles", c_cycles.load()}, {"declared_pending", n_declared}, {"handles_retired", c_retired.load()},
            {"producer_authorized", c_producer_authorized.load()}, {"barrier_narrowable", c_barrier_narrowable.load()}, {"last", last}};
}

bool AnyOverlap(const Footprint& a, const Footprint& b) {
    bool any = false;
    ForOverlaps(a, b, [&](const Range&, const Range&) {
        any = true;
        return false;
    });
    return any;
}

// ------------------------------------------------------------------------------------------------ C5b
namespace {
std::atomic<bool> cq_available{false}, cq_same_family{false};
std::atomic<u32> cq_family{~0u};
std::array<std::atomic<u64>, static_cast<size_t>(RouteFallback::Count)> c_route_fallback{};
std::atomic<u64> c_routed{0}, c_joins{0}, c_joins_forced{0}, c_transfers{0}, c_collections{0};
struct CollectionRow {
    u32 queue;
    u64 graphics_value, compute_value;
};
std::mutex collect_mutex;
std::deque<CollectionRow> collections;
} // namespace
void SetComputeQueue(bool available, u32 family, bool same_family) {
    cq_available.store(available), cq_family.store(family), cq_same_family.store(same_family);
}
bool ComputeQueueAvailable() {
    return cq_available.load(std::memory_order_relaxed);
}
void NoteRouteFallback(RouteFallback why) {
    c_route_fallback[static_cast<size_t>(why)].fetch_add(1, std::memory_order_relaxed);
}
void NoteRouted(u64 value, u64 compute_value, u32 transfers) {
    c_routed.fetch_add(1, std::memory_order_relaxed);
    c_transfers.fetch_add(transfers, std::memory_order_relaxed);
    Core::Vkb::CoordTrace::Ev(Core::Vkb::CoordTrace::Route, 0, value, compute_value);
}
void NoteJoin(u64 graphics_value, u64 compute_value, bool forced, u32 transfers) {
    c_joins.fetch_add(1, std::memory_order_relaxed);
    if (forced) {
        c_joins_forced.fetch_add(1, std::memory_order_relaxed);
    }
    c_transfers.fetch_add(transfers, std::memory_order_relaxed);
    Core::Vkb::CoordTrace::Ev(Core::Vkb::CoordTrace::Join, 0, graphics_value, compute_value);
}
void NoteCollection(u32 game_queue, u64 graphics_value, u64 compute_value) {
    c_collections.fetch_add(1, std::memory_order_relaxed);
    std::scoped_lock lock{collect_mutex};
    collections.push_back({game_queue, graphics_value, compute_value});
    if (collections.size() > 32) {
        collections.pop_front();
    }
}
nlohmann::json RouteReport() {
    static constexpr const char* names[] = {"no_queue", "switch_off", "not_a_compute_queue", "work_kind", "transitions", "no_prerecord", "single_recorder", "failed",
                                            "direct_path_while_active", "unknown_image_aspect"};
    nlohmann::json fb = nlohmann::json::object(), rows = nlohmann::json::array();
    for (size_t i = 0; i < c_route_fallback.size(); ++i) {
        fb[names[i]] = c_route_fallback[i].load();
    }
    {
        std::scoped_lock lock{collect_mutex};
        for (const CollectionRow& r : collections) {
            rows.push_back({{"game_queue", r.queue}, {"graphics_value", r.graphics_value}, {"compute_value", r.compute_value}});
        }
    }
    return {{"routed_units", c_routed.load()}, {"joins", c_joins.load()}, {"joins_forced", c_joins_forced.load()}, {"ownership_transfers", c_transfers.load()},
            {"fallbacks", fb}, {"collections", c_collections.load()}, {"last_collections", rows}};
}
nlohmann::json Config() {
    return {{"split_submit", SplitSubmit()}, {"split_min", SplitMin()}, {"sched", Sched()}, {"compute_route", ComputeRoute()},
            {"route_kinds", RouteKinds()}, {"route_queue", RouteQueue()}, {"route_strict", RouteStrict()}, {"declare", DeclareOn()}, {"audit_every", audit_every.load()}, {"graph", Graph::On()}, {"cpu_boundary", CpuConsumerBoundary()}, {"unified", UnifiedWorkers()},
            {"compute_queue", {{"available", ComputeQueueAvailable()}, {"family", cq_family.load()}, {"graphics_family", cq_same_family.load()}}}};
}

} // namespace Core::Vkb::Coord
