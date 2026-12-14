// SPDX-License-Identifier: GPL-2.0-or-later
// COORD-1212-bazzite: switches, C4 identity / diagnostics (see native_coord.h). C5a and C5b add their parts below.
#include "native/native_coord.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <mutex>
#include <string>
#include <nlohmann/json.hpp>
#include "common/logging/log.h"
#include "native/native_debug_server.h"
#include "native/native_vkb.h"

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

nlohmann::json Endpoint(const Core::DebugServer::Params& p) {
    if (p.contains("off")) {
        split_submit.store(split_default), split_min.store(split_min_default), sched.store(sched_default), compute_route.store(route_default);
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
    if (p.size() != 0) {
        LOG_INFO(Render_Vulkan, "COORD-1212-bazzite configuration: {}", Config().dump());
    }
    return {{"config", Config()}, {"c4", C4Report()}};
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
bool NeedsOwner() {
    return SplitSubmit() || Sched() == 2 || ComputeRoute();
}
nlohmann::json Config() {
    return {{"split_submit", SplitSubmit()}, {"split_min", SplitMin()}, {"sched", Sched()}, {"compute_route", ComputeRoute()}};
}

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

} // namespace Core::Vkb::Coord
