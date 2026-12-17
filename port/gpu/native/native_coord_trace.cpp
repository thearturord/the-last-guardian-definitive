// SPDX-License-Identifier: GPL-2.0-or-later
// COORD-1212 C0 / C1 event trace (see native_coord_trace.h). Inert until armed.

#include "native/native_coord_trace.h"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <vector>
#include <nlohmann/json.hpp>

#include "common/path_util.h"
#include "native/native_debug_server.h"
#include "native/native_gpu_costs.h"
#include "native/wetness/live.h"

namespace Core::Vkb::CoordTrace {

std::atomic<bool> g_armed{false};

namespace {

struct Event {
    u64 t;
    u64 a, b, c;
    u32 id;
    u8 type;
    u8 thread;
    u16 pad;
};
static_assert(sizeof(Event) == 40);

std::vector<Event> events;
std::atomic<u64> next_event{0}, dropped{0};
std::atomic<u32> next_id{0};
std::atomic<u32> frames_left{0};
std::atomic<u8> next_thread{0};
std::mutex control;
thread_local u8 t_thread = 0;
thread_local u32 t_current = 0;
u64 armed_at = 0;

u64 Now() {
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}
u8 ThreadIndex() {
    if (t_thread == 0) {
        t_thread = static_cast<u8>(next_thread.fetch_add(1, std::memory_order_relaxed) + 1);
    }
    return t_thread;
}

nlohmann::json Endpoint(const Core::DebugServer::Params& p) {
    std::scoped_lock lock{control};
    if (const auto it = p.find("frames"); it != p.end()) {
        g_armed.store(false, std::memory_order_release);
        const u32 frames = static_cast<u32>(std::atoi(it->second.c_str()));
        const u64 capacity = p.contains("events") ? std::strtoull(p.at("events").c_str(), nullptr, 10) : 8'000'000ull;
        if (events.empty()) {
            events.assign(capacity, Event{}); // once: writers may still be inside Ev from an earlier capture, so the buffer never moves
        }
        next_event.store(0), dropped.store(0), next_id.store(0);
        frames_left.store(frames + 1); // (the first flip starts the first whole frame)
        armed_at = Now();
        g_armed.store(true, std::memory_order_release);
        return {{"armed", true}, {"frames", frames}, {"capacity", capacity}};
    }
    if (p.contains("dump")) {
        const u64 n = std::min<u64>(next_event.load(), events.size());
        const auto dir = Common::FS::GetUserPath(Common::FS::PathType::LogDir);
        const std::string name = p.contains("name") ? p.at("name") : std::string("coord_trace");
        const auto path = dir / (name + ".bin");
        if (FILE* f = std::fopen(path.string().c_str(), "wb")) {
            std::fwrite(events.data(), sizeof(Event), n, f);
            std::fclose(f);
        }
        return {{"written", path.string()}, {"events", n}, {"dropped", dropped.load()}, {"ids", next_id.load()}};
    }
    if (p.contains("reset")) {
        g_armed.store(false);
        next_event.store(0);
        return {{"reset", true}};
    }
    return {{"armed", g_armed.load()}, {"frames_left", frames_left.load()}, {"events", next_event.load()}, {"dropped", dropped.load()}, {"ids", next_id.load()},
            {"event_bytes", sizeof(Event)}};
}

struct Registrar {
    Registrar() {
        Core::DebugServer::Register("/coord_trace", "COORD-1212 C1 event trace: ?frames=N[&events=M] arms, ?dump=1[&name=x] writes log/<name>.bin, ?reset=1", Endpoint);
        GpuCosts::Register();
        Wet::Register();
    }
};

} // namespace

u32 NewId() {
    return Armed() ? next_id.fetch_add(1, std::memory_order_relaxed) + 1 : 0u;
}
void Ev(u8 type, u32 id, u64 a, u64 b, u64 c) {
    if (!Armed()) {
        return;
    }
    const u64 i = next_event.fetch_add(1, std::memory_order_relaxed);
    if (i >= events.size()) {
        dropped.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    events[i] = Event{Now(), a, b, c, id, type, ThreadIndex(), 0};
}
void SetCurrent(u32 id) {
    t_current = id;
}
u32 Current() {
    return t_current;
}
void NoteFlip() {
    static Registrar registrar; // (the endpoint exists from the first flip on)
    if (!Armed()) {
        return;
    }
    Ev(Flip, 0);
    if (frames_left.fetch_sub(1, std::memory_order_acq_rel) <= 1) {
        g_armed.store(false, std::memory_order_release);
    }
}

} // namespace Core::Vkb::CoordTrace
