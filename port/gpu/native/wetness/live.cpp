// SPDX-License-Identifier: GPL-2.0-or-later
#include "wetness/live.h"
#include <array>
#include <cstdlib>
#include <cstring>
#include <nlohmann/json.hpp>
#include "native/native_debug_server.h"
#include "native/native_vkb_stream.h"
#include "wetness/rule.h"
#include "scene_replay/recorder.h"

namespace Core::Vkb::Wet {
namespace {
constexpr u32 Constants = 1, Forces = 2, CountAt = 80; // both programs: the block (the number of forces at its end), the list
struct Counts {
    std::atomic<u64> asked{0}, left_out{0}, groups_left_out{0}, would_leave_out{0}, a_force_acts{0}, not_judged{0}, device_bytes_seen{0}, device_bytes_differ{0}, lists_empty{0};
} n;
u32 FromEnv() {
    const char* e = std::getenv("TLG_WET_SKIP");
    return e != nullptr && *e != 0 && *e != '0' ? 2u : 0u;
}
struct Seen { bool judged{}, idle{}; u32 count{}; };
Seen Judge(const u8* block, const u8* list, u64 list_bytes) {
    u32 count;
    std::memcpy(&count, block + CountAt, 4);
    if (count > WetRule::MostRecords || u64{count} * WetRule::RecordBytes > list_bytes) return {};
    return {true, WetRule::NoForceActs(list, count), count};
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
    return {{"mode", mode == 2 ? "skip" : mode == 1 ? "watch" : "off"}, {"asked", n.asked.load()}, {"left_out", n.left_out.load()}, {"groups_left_out", n.groups_left_out.load()}, {"would_leave_out", n.would_leave_out.load()},
            {"a_force_acts", n.a_force_acts.load()}, {"not_judged", n.not_judged.load()}, {"lists_empty", n.lists_empty.load()}, {"device_bytes_seen", n.device_bytes_seen.load()}, {"device_bytes_differ", n.device_bytes_differ.load()},
            {"census_possible", can}, {"census_running", SceneCapture::g_tapping.load()}};
}
} // namespace
std::atomic<u32> g_mode{FromEnv()};

bool LeaveOut(bool more_than_a_dispatch, u32 groups, std::span<const std::pair<u64, u64>> guest, std::span<const vk::DescriptorBufferInfo> device, std::span<const u32> offsets) {
    n.asked.fetch_add(1, std::memory_order_relaxed);
    const auto no = [&] { n.not_judged.fetch_add(1, std::memory_order_relaxed); return false; };
    if (more_than_a_dispatch || guest.size() <= Forces || device.size() <= Forces || offsets.size() <= Forces || guest[Constants].first == 0 || guest[Forces].first == 0 || guest[Constants].second < CountAt + 4) return no();
    const Seen game = Judge(reinterpret_cast<const u8*>(guest[Constants].first), reinterpret_cast<const u8*>(guest[Forces].first), guest[Forces].second);
    if (!game.judged) return no();
    // the same bytes where the device reads them, if the CPU can see those: both must say the same
    const auto at = [&](u32 i, u64 bytes) { return Stream::HostBytes(device[i].buffer, device[i].offset + offsets[i], bytes); };
    const u8 *const block = at(Constants, CountAt + 4), *const list = at(Forces, guest[Forces].second);
    if (block != nullptr && list != nullptr) {
        n.device_bytes_seen.fetch_add(1, std::memory_order_relaxed);
        const Seen there = Judge(block, list, guest[Forces].second);
        if (!there.judged || there.idle != game.idle || there.count != game.count) return n.device_bytes_differ.fetch_add(1, std::memory_order_relaxed), no();
    }
    n.lists_empty.fetch_add(game.count == 0, std::memory_order_relaxed);
    if (!game.idle) return n.a_force_acts.fetch_add(1, std::memory_order_relaxed), false;
    if (g_mode.load(std::memory_order_relaxed) != 2) return n.would_leave_out.fetch_add(1, std::memory_order_relaxed), false;
    n.left_out.fetch_add(1, std::memory_order_relaxed), n.groups_left_out.fetch_add(groups, std::memory_order_relaxed);
    return true;
}
void Register() {
    Core::DebugServer::Register("/wet", "exp-shadow-scene: the wetness pass's force step: ?skip=1|0 leaves it out when no force can act, ?watch=1 only counts; ?census=1|0, ?finish=1 with TLG_WET_CENSUS", Endpoint);
}
} // namespace Core::Vkb::Wet
