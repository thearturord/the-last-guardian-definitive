// SPDX-License-Identifier: GPL-2.0-or-later
#include "wetness/live.h"
#include <array>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <span>
#include <fmt/format.h>
#include <nlohmann/json.hpp>
#include "native/native_debug_server.h"
#include "wetness/rule.h"
#include "scene_replay/recorder.h"

namespace Core::Vkb::Wet {
namespace {
struct Counts {
    std::atomic<u64> lists{0}, lists_idle{0}, not_judged{0}, asked{0}, left_out{0}, groups_left_out{0}, would_leave_out{0}, a_force_acts{0};
} n;
struct Decision { u64 number{}, hash{}; u32 count{}; bool idle{}; };
std::mutex decisions_m;
std::deque<Decision> decisions; ///< (decisions_m)
u32 FromEnv() {
    const char* e = std::getenv("TLG_WET_SKIP");
    return e != nullptr && *e != 0 && *e != '0' ? 2u : 0u;
}
nlohmann::json Endpoint(const Core::DebugServer::Params& p) {
    const auto flag = [&](const char* name) -> int { const auto it = p.find(name); return it == p.end() ? -1 : it->second != "0"; };
    if (const int skip = flag("skip"); skip >= 0) g_mode.store(skip != 0 ? 2 : 0, std::memory_order_relaxed);
    if (const int watch = flag("watch"); watch >= 0) g_mode.store(watch != 0 ? 1 : 0, std::memory_order_relaxed);
    const char* folder = std::getenv("TLG_WET_CENSUS");
    const bool can = folder != nullptr && *folder != 0 && !SceneCapture::On();
    if (const int census = flag("census"); census >= 0 && can) {
        static constexpr std::array<u64, 4> programs{Elapse, Intersect, Force, ForcePaint};
        SceneCapture::Recorder::Instance().Tap(census != 0 ? std::span<const u64>{programs} : std::span<const u64>{}, 65536);
    }
    if (flag("finish") == 1 && can) SceneCapture::Recorder::Instance().End({{"scene", "wetness census"}});
    const u32 mode = g_mode.load(std::memory_order_relaxed);
    nlohmann::json last = nlohmann::json::array();
    if (flag("decisions") == 1) {
        const std::scoped_lock lock{decisions_m};
        for (const Decision& d : decisions) last.push_back({d.number, d.count, d.idle, fmt::format("{:016x}", d.hash)});
    }
    return {{"mode", mode == 2 ? "skip" : mode == 1 ? "watch" : "off"}, {"lists", n.lists.load()}, {"lists_idle", n.lists_idle.load()}, {"not_judged", n.not_judged.load()}, {"asked", n.asked.load()}, {"left_out", n.left_out.load()},
            {"groups_left_out", n.groups_left_out.load()}, {"would_leave_out", n.would_leave_out.load()}, {"a_force_acts", n.a_force_acts.load()}, {"census_possible", can}, {"census_running", SceneCapture::g_tapping.load()}, {"decisions", last}};
}
} // namespace
std::atomic<u32> g_mode{FromEnv()};

bool Idle(u64 records, u32 count) {
    if (g_mode.load(std::memory_order_relaxed) == 0) [[likely]] return false;
    Decision d{.number = n.lists.fetch_add(1, std::memory_order_relaxed), .hash = 0xcbf29ce484222325ull, .count = count};
    if (records == 0 || count > WetRule::MostRecords) return n.not_judged.fetch_add(1, std::memory_order_relaxed), false;
    std::array<u8, std::size_t{WetRule::RecordBytes} * WetRule::MostRecords> copy; // (what is judged is what is hashed)
    std::memcpy(copy.data(), reinterpret_cast<const void*>(records), std::size_t{WetRule::RecordBytes} * count);
    d.idle = WetRule::NoForceActs(copy.data(), count);
    for (std::size_t i = 0; i < std::size_t{WetRule::RecordBytes} * count; ++i) d.hash = (d.hash ^ copy[i]) * 0x100000001b3ull;
    n.lists_idle.fetch_add(d.idle, std::memory_order_relaxed);
    const std::scoped_lock lock{decisions_m};
    decisions.push_back(d);
    if (decisions.size() > 512) decisions.pop_front();
    return d.idle;
}
bool LeaveOut(bool idle, u32 groups) {
    const u32 mode = g_mode.load(std::memory_order_relaxed);
    if (mode == 0) [[likely]] return false;
    n.asked.fetch_add(1, std::memory_order_relaxed);
    if (!idle) return n.a_force_acts.fetch_add(1, std::memory_order_relaxed), false;
    if (mode != 2) return n.would_leave_out.fetch_add(1, std::memory_order_relaxed), false;
    n.left_out.fetch_add(1, std::memory_order_relaxed), n.groups_left_out.fetch_add(groups, std::memory_order_relaxed);
    return true;
}
void Register() {
    Core::DebugServer::Register("/wet", "exp-shadow-scene: the wetness pass's force step: ?skip=1|0 leaves it out when no force can act, ?watch=1 only counts; ?census=1|0, ?finish=1 with TLG_WET_CENSUS", Endpoint);
}
} // namespace Core::Vkb::Wet
