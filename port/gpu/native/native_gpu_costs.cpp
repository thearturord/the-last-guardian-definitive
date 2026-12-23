// SPDX-License-Identifier: GPL-2.0-or-later
#include "native/native_gpu_costs.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <mutex>
#include <vector>
#include <nlohmann/json.hpp>
#include "common/path_util.h"
#include "native/native_coord_trace.h"
#include "native/native_debug_server.h"

namespace Core::Vkb::GpuCosts {
std::atomic<u32> g_level{0};
namespace {
constexpr std::size_t MostRows = 1u << 21;
std::mutex job_names_mutex;
std::map<u64, std::string> job_names;
std::mutex m;
std::vector<Row> rows;
u64 lost = 0;
std::atomic<u64> full{0};

nlohmann::json Endpoint(const Core::DebugServer::Params& p) {
    if (const auto it = p.find("level"); it != p.end()) {
        const u32 level = static_cast<u32>(std::strtoul(it->second.c_str(), nullptr, 10));
        if (level != 0 && Level() == 0) {
            std::scoped_lock lock{m};
            rows.clear(), rows.reserve(MostRows), lost = 0, full = 0;
        }
        g_level.store(level > 2 ? 2 : level, std::memory_order_relaxed);
    }
    std::scoped_lock lock{m};
    if (p.contains("dump")) {
        const auto path = Common::FS::GetUserPath(Common::FS::PathType::LogDir) / ((p.contains("name") ? p.at("name") : std::string{"gpu_costs"}) + ".costs");
        std::size_t written = 0;
        if (FILE* f = std::fopen(path.string().c_str(), "wb")) written = std::fwrite(rows.data(), sizeof(Row), rows.size(), f), std::fclose(f);
        nlohmann::json jobs = nlohmann::json::object();
        {
            std::scoped_lock names{job_names_mutex};
            for (const auto& [id, type] : job_names) jobs[std::to_string(id)] = type;
        }
        return {{"written", path.string()}, {"rows", rows.size()}, {"complete", written == rows.size()}, {"lost", lost}, {"no_room", full.load()}, {"jobs", std::move(jobs)}};
    }
    return {{"level", Level()}, {"rows", rows.size()}, {"lost", lost}, {"no_room", full.load()}};
}
} // namespace

void Done(u64 value, u32 level, std::span<const u64> ns, std::span<const Label> labels) {
    std::scoped_lock lock{m};
    const std::size_t n = std::min(ns.size(), labels.size());
    for (std::size_t i = 0; i < n; ++i) { // (the first one: where the command buffer's own work begins)
        if (rows.size() == MostRows) {
            lost += n - i;
            return;
        }
        const Label& l = labels[i];
        rows.push_back({value, ns[i == 0 ? 0 : i - 1], ns[i], l.a, l.b, l.target, l.job, l.count, l.pass, static_cast<u32>(i), l.width, l.height, l.what, l.work, l.colours, static_cast<u8>(level), 0});
    }
}
u64 JobName(const char* type) {
    std::scoped_lock lock{job_names_mutex};
    job_names.try_emplace(reinterpret_cast<u64>(type), type);
    return reinterpret_cast<u64>(type);
}
void Register() {
    Core::DebugServer::Register("/gpu_costs", "exp-shadow-scene: GPU time by job, pass, dispatch and native part: ?level=1|2 starts, ?level=0 ends, ?dump=1[&name=x] writes log/<name>.costs", Endpoint);
}
void NoteFull() {
    full.fetch_add(1, std::memory_order_relaxed);
}
void NoteInput(u32 index, const u8* bytes, u64 size) {
    u64 h = 0;
    if (bytes != nullptr) {
        h = 0xcbf29ce484222325ull ^ size;
        for (u64 i = 0; i < size; ++i) h = (h ^ bytes[i]) * 0x100000001b3ull;
        h |= 1;
    }
    CoordTrace::Ev(CoordTrace::Input, CoordTrace::Current(), index, h, size);
}
} // namespace Core::Vkb::GpuCosts
