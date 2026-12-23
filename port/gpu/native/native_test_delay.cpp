// SPDX-License-Identifier: GPL-2.0-or-later
// Sensitivity test switches: see native_test_delay.h. Test only, all off unless set.

#include <cctype>
#include <cmath>
#include <map>
#include <shared_mutex>
#include <tuple>
#include <unordered_map>
#include <sys/uio.h>
#include <unistd.h>
#include "render_core/empty_gpu.h"
#include "render_core/cheap.h"
#include "render_core/leave_out.h"
#include "tlg_settings.h"
#include "native/native_c8.h"
#include "native/native_c8_verify.h"
#include "native/geometry_live/own.h"
#include "native/shadow_live/own.h"
#include "native/native_test_delay.h"
#include "native/native_guest.h"
#include "native/native_frame.h"
#include "native/native_systems.h"
#include "native/native_physics.h"
#include "native/native_draw.h"

#include <algorithm>
#include <array>
#include <vector>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <cstdio>
#include <deque>
#include <unordered_set>
#include <x86intrin.h>
#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include "common/logging/log.h"
#include "native/native_debug_server.h"
#include "native/native_vkb_stream.h"
#include "native/native_hooks.h"
#include "native/native_capture.h"
#include "common/path_util.h"
#include "native/shadps4/video_core/host_shaders/vkb_spin_comp.h"
#include "native/shadps4/video_core/renderer_vulkan/vk_instance.h"
#include <vk_mem_alloc.h>
#include "native/shadps4/video_core/thread_usage.h"
#include "native/vkb_core/vkb_device.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#undef MemoryBarrier // (a Windows macro; vk::MemoryBarrier is used below)
#else
#include <cerrno>
#include <sys/mman.h>
#endif

namespace Core::TestDelay {

namespace Stream = Core::Vkb::Stream;

namespace {

u64 EnvUs(const char* name) {
    const char* e = std::getenv(name);
    return e != nullptr && *e != '\0' ? std::strtoull(e, nullptr, 10) : 0ull;
}

// the delays (us); start values from the environment, changed live by /test_delay
std::atomic<u64> d_render{EnvUs("TLG_TEST_DELAY_RENDER_US")};
/// /test_delay?huge=bits, once per bit, Linux only: asks the kernel to put memory that is in use into 2 MB pages (MADV_COLLAPSE, no rights needed, contents stay).
/// 1 the game's memory (memfd), 2 the game's program, 4 private memory of the process (heaps). It cannot be taken back: compare the windows before and after
std::atomic<u32> huge_asked{0};
std::atomic<u64> huge_done[3]{}, huge_refused[3]{}, huge_ms{0};
std::atomic<bool> huge_running{false};
std::atomic<u32> huge_why[3][64]{}; ///< refusals by errno
#ifndef _WIN32
void CollapsePages(u32 bits) {
    constexpr u64 Page = 2ull << 20;
    const auto t0 = std::chrono::steady_clock::now();
    struct Range { u64 lo, hi; int kind; };
    std::vector<Range> ranges;
    if (FILE* f = std::fopen("/proc/self/maps", "r")) {
        char line[1024];
        while (std::fgets(line, sizeof line, f)) {
            unsigned long long lo{}, hi{}, offset{}, inode{};
            char prot[8]{}, dev[16]{}, path[512]{};
            if (std::sscanf(line, "%llx-%llx %7s %llx %15s %llu %511[^\n]", &lo, &hi, prot, &offset, dev, &inode, path) < 6 || prot[0] != 'r') continue;
            const std::string_view name{path};
            int kind = -1;
            if (name.find("memfd:tlg-guest-memory") != name.npos) kind = 0;
            else if (lo >= 0x800000000ull && hi <= 0x900000000ull) kind = 1;
            else if (inode == 0 && prot[1] == 'w' && name.find("[stack") == name.npos) kind = 2;
            if (kind >= 0 && (bits >> kind & 1)) ranges.push_back({(lo + Page - 1) & ~(Page - 1), hi & ~(Page - 1), kind});
        }
        std::fclose(f);
    }
    std::vector<unsigned char> resident(Page / 4096);
    for (const auto& r : ranges) {
        for (u64 at = r.lo; at < r.hi; at += Page) {
            // only what is mostly in use: a merge fills the holes with new zero pages
            if (::mincore(reinterpret_cast<void*>(at), Page, resident.data()) != 0) continue;
            const auto used = std::count_if(resident.begin(), resident.end(), [](unsigned char c) { return (c & 1) != 0; });
            if (used < 256) continue;
            int why = 0;
            for (int tries = 0; tries < 3; ++tries) {
                why = ::madvise(reinterpret_cast<void*>(at), Page, 25 /* MADV_COLLAPSE */) == 0 ? 0 : errno;
                if (why != EAGAIN) break;
            }
            (why == 0 ? huge_done : huge_refused)[r.kind].fetch_add(1, std::memory_order_relaxed);
            if (why != 0) huge_why[r.kind][std::min(why, 63)].fetch_add(1, std::memory_order_relaxed);
        }
    }
    huge_ms.fetch_add(static_cast<u64>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count()), std::memory_order_relaxed);
    huge_running.store(false, std::memory_order_release);
}
void AskHugePages(u32 bits) {
    if (huge_running.exchange(true, std::memory_order_acquire)) return;
    bits &= ~huge_asked.fetch_or(bits);
    if (bits == 0) { huge_running.store(false, std::memory_order_release); return; }
    std::thread(CollapsePages, bits).detach();
}
#else
void AskHugePages(u32) {}
#endif
std::atomic<u64> d_prepare{0}; ///< /test_delay?prepare=us only: the render thread, once a frame, when the scene is there and before it prepares the passes
std::atomic<u64> d_resolver{EnvUs("TLG_TEST_DELAY_RESOLVER_US")};
std::atomic<u64> d_record{EnvUs("TLG_TEST_DELAY_RECORD_US")};
std::atomic<u64> d_gpu{EnvUs("TLG_TEST_DELAY_GPU_US")};
std::atomic<u64> d_present{EnvUs("TLG_TEST_DELAY_PRESENT_US")};

constexpr u32 MaxTaskIds = 4096;
std::array<std::atomic<u32>, MaxTaskIds> task_us{};
std::array<std::atomic<u64>, MaxTaskIds> task_runs{};
std::mutex task_names_mutex;
std::array<std::string, MaxTaskIds> task_names; ///< every registered span (names given or not)
std::string tasks_asked = [] { const char* e = std::getenv("TLG_TEST_DELAY_TASK"); return e != nullptr ? std::string{e} : std::string{}; }();
std::string tasks_slow; ///< /test_delay?slow_task=
std::string tasks_skipped; ///< /test_delay?skip_task= (kill test), under the same mutex

std::atomic<u64> c_render{0}, c_resolver{0}, c_record{0}, c_gpu{0}, c_present{0}, c_gpu_skipped{0};
std::atomic<bool> armed{false};
std::atomic<bool> no_capture{false};
std::atomic<u32> skip_shadows{0};
std::atomic<u32> skin_early{[] { const char* e = std::getenv("TLG_SKIN_EARLY"); return e != nullptr && e[0] == '1' ? 1u : 0u; }()};
std::atomic<u32> rest_bits{[] { const char* e = std::getenv("TLG_REST"); return e != nullptr ? static_cast<u32>(std::strtoul(e, nullptr, 10)) : 0u; }()};
std::atomic<u32> triangle_runs{[] { const char* e = std::getenv("TLG_RUNS"); return e != nullptr ? static_cast<u32>(std::strtoul(e, nullptr, 10)) : 0u; }()};
std::string Lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}
std::shared_mutex hide_mutex;
std::string hide_word;                    ///< lower case; under hide_mutex, as the next one
std::unordered_map<u64, bool> hide_known; ///< by component (forgotten with a new word: a test is short)
std::atomic<bool> hide_on{false};
std::atomic<s64> cull_list_until{0};
std::mutex cull_list_mutex;
std::map<std::tuple<u32, u64, u64>, nlohmann::json> cull_list;
std::atomic<bool> radius_lamps{false}; ///< /test_delay?radius_lamps=1: what is outside the radius casts no lamp shadow either (light then falls where it must not: 23 Dec, cave)
std::atomic<float> radius_m{[] { const char* e = std::getenv("TLG_RADIUS"); return e != nullptr ? std::strtof(e, nullptr) : 0.0f; }()};
std::atomic<float> boy_x{0}, boy_y{0}, boy_z{0};
std::atomic<s64> boy_ns{0}; ///< when the script last said so (0 never)
std::array<std::atomic<u64>, 4> c_radius_in{}, c_radius_out{}; ///< by the cull's pass: 0 camera, 1 lamp, 2 sun
std::atomic<bool> no_cs_waw{false};
std::atomic<bool> sched_all{false};
std::atomic<u64> c_sched_polls{0}, c_sched_moved{0}, c_sched_multi{0}, c_sched_idle{0};
std::atomic<bool> twin_on{false};
std::atomic<bool> twin_census{false};
std::atomic<bool> publish_ids{[] { const char* e = std::getenv("TLG_PUBLISH_OBJECT_IDS"); return e != nullptr && e[0] == '1'; }()};
std::atomic<u32> twin_image{~0u};
std::mutex twin_mutex;
std::unordered_map<u64, u64> twin_first; ///< key -> hash seen in the tick's first image
struct TwinPassStats {
    u64 dsv = 0, rtv0 = 0;
    u64 reads[2]{}, draws[2]{}, ticks[2]{}, last_tick[2]{~0ull, ~0ull};
    u64 same = 0, missing = 0, moved = 0;
};
std::unordered_map<u64, TwinPassStats> twin_passes; ///< pass key -> counts over the run
u64 twin_tick = 0;
thread_local u64 t_twin_dsv = 0, t_twin_rtv0 = 0;
thread_local bool t_twin_override = false;
thread_local u32 t_twin_image = ~0u;
u32 ImageHere() {
    return t_twin_override ? t_twin_image : twin_image.load(std::memory_order_acquire);
}
std::unordered_set<u64> twin_hashes; ///< (site, hash) seen in the first image: a key missing in image 1 whose bytes image 0 had elsewhere = moved
constexpr u32 TwinSites = 12;
// cross-tick probe
std::atomic<bool> xtick_on{false};
std::atomic<bool> own_on{false};
std::atomic<bool> xcensus_on{false};
std::atomic<int> xcensus_kind{-1};
std::mutex xcensus_mutex;
std::unordered_map<u64, std::array<u64, 2>> xcensus_counts;
std::array<std::atomic<u64>, 2> xcensus_images{};
std::atomic<bool> job_times_on{false};
std::atomic<u64> c_light_fills{0}, c_light_fill_ns{0};
std::atomic<bool> wide_cull2_on{[] { const char* e = std::getenv("TLG_VKB_WIDE_CULL2"); return e != nullptr && e[0] == '1'; }()};
std::atomic<u32> fewer_copies{[] { const char* e = std::getenv("TLG_FEWER"); return e != nullptr ? static_cast<u32>(std::strtoul(e, nullptr, 10)) : 0u; }()}; ///< Low preset: Trico's feathers drawn, 0 all, 1 every 2nd, 2 every 2nd and every 4th for the lamps, 3 every 3rd and 4th (needs TLG_M4_FACING=1)
std::atomic<bool> m4_facing_on{true}; ///< (only where TLG_M4_FACING=1 built the pipeline)
std::atomic<bool> m4_ao_on{true};     ///< (only with TLG_M4_AO=1: the occlusion stage ours or the game's)
std::atomic<bool> m4_fog_on{true};    ///< (only with TLG_M4_FOG=1: the fog stage ours or the game's)
std::atomic<u32> xshots_extra{0}, xshots_real{0}, xshots_total{0};
std::atomic<bool> gbuf_half{false};
std::atomic<bool> gskip{false};
std::atomic<bool> cut_after_pass{[] { const char* e = std::getenv("TLG_TEST_CUT_AFTER_PASS"); return e != nullptr && e[0] == '1'; }()};
// COORD-1212 C2 live bounds (2026-12-12): release_hold=0 turns issue 74's release-at-submit off (picture bug in the corridor scenes: bound only);
// ahead_past_hold=1 lets run-ahead placeholders run while work is held (their pass may reach the GPU before held work made before it: bound only)
const bool release_hold_default = [] { const char* e = std::getenv("TLG_VKB_RELEASE_AT_SUBMIT"); return e == nullptr || e[0] != '0'; }();
std::atomic<bool> release_hold{release_hold_default};
std::atomic<bool> ahead_past_hold{false};
const bool prerecord_default = [] { const char* e = std::getenv("TLG_COORD_PRERECORD"); return e != nullptr && e[0] == '1'; }();
std::atomic<bool> prerecord{prerecord_default}; ///< COORD-1212 C3 (live: /test_delay?prerecord=0/1)
// COORD-1212 C3b (each live, default from its variable): one submission owner batching consecutive values; no segment cut at signal marks; buffer copies recorded
// ahead unless fur tracing reads their value
bool EnvOn(const char* name) { const char* e = std::getenv(name); return e != nullptr && e[0] == '1'; }
const bool batch_submit_default = EnvOn("TLG_COORD_BATCH_SUBMIT"), no_signal_cut_default = EnvOn("TLG_COORD_NO_SIGNAL_CUT"), fur_early_default = EnvOn("TLG_COORD_FUR_EARLY");
std::atomic<bool> batch_submit{batch_submit_default}, no_signal_cut{no_signal_cut_default}, fur_early{fur_early_default};
const u32 release_cut_default = [] { const char* e = std::getenv("TLG_RELEASE_CUT"); return e != nullptr ? static_cast<u32>(std::strtoul(e, nullptr, 10)) : 0u; }();
std::atomic<u32> release_cut{release_cut_default};
const u32 record_ahead_default = [] { const char* e = std::getenv("TLG_RECORD_AHEAD"); return e != nullptr ? static_cast<u32>(std::strtoul(e, nullptr, 10)) : 0u; }();
std::atomic<u32> record_ahead{record_ahead_default};
const bool flip_in_turn_default = EnvOn("TLG_FLIP_IN_TURN");
std::atomic<bool> flip_in_turn{flip_in_turn_default};
const bool narrow_barriers_default = EnvOn("TLG_NARROW_BARRIERS");
std::atomic<bool> narrow_barriers{narrow_barriers_default};
std::atomic<bool> lane_first{std::getenv("TLG_LANE_FIRST") != nullptr && std::getenv("TLG_LANE_FIRST")[0] == '1'}; ///< /test_delay?lane_first=0/1: the physics question goes to the driver in front of the picture's work when it waits for none of it
std::atomic<u32> async_lane{0}; ///< /test_delay?async_lane=0..3 (1: the particles, 2: wetness too, 3: all of it): the game's async compute on a queue of its own (TLG_ASYNC_LANE=1 at start makes the queue)
std::atomic<bool> query_lane{false}; ///< (never from the environment: TLG_QUERY_LANE only makes the queue)
std::atomic<bool> seg_barrier_off{false}; ///< C3 kill experiment (test only)
std::atomic<bool> freeze_sim{false}; ///< equivalence test: extra frames of the same tick until cleared (test only)
std::atomic<u32> seg_cap{0}; ///< C3: a segment ends at this many draws (weight; 0: the default, TLG_VKB_SPLIT's 512)
std::atomic<bool> splice_ahead{[] { const char* e = std::getenv("TLG_VKB_SPLICE_AHEAD"); return e == nullptr || e[0] != '0'; }()}; // DEFAULT since 2026-12-02 (owner)
std::atomic<u32> gchunks{[] { const char* e = std::getenv("TLG_VKB_PAR_GCHUNKS"); return e != nullptr ? static_cast<u32>(std::atoi(e)) : 2u; }()};
std::atomic<bool> gsplit{[] { const char* e = std::getenv("TLG_VKB_PAR_GSPLIT"); return e == nullptr || e[0] != '0'; }()};
std::atomic<u32> extra_objects{[] { const char* e = std::getenv("TLG_EXTRA_FRAMES_OBJECTS"); return e != nullptr ? static_cast<u32>(std::atoi(e)) : 0u; }()};
std::atomic<u32> extra_still{[] { const char* e = std::getenv("TLG_EXTRA_FRAMES_STILL"); return e != nullptr ? static_cast<u32>(std::atoi(e)) : 0u; }()};
std::atomic<u32> extra_s10{[] { const char* e = std::getenv("TLG_EXTRA_FRAMES_S10"); return e != nullptr ? static_cast<u32>(std::atoi(e)) : 0u; }()};
std::atomic<bool> extra_before{[] { const char* e = std::getenv("TLG_EXTRA_BEFORE"); return e != nullptr && e[0] == '1'; }()};
std::atomic<bool> extra_own{[] { const char* e = std::getenv("TLG_EXTRA_OWN"); return e != nullptr && e[0] == '1'; }()};
std::atomic<bool> extra_always{[] { const char* e = std::getenv("TLG_EXTRA_ALWAYS"); return e != nullptr && e[0] == '1'; }()};
std::atomic<u32> extra_frames{[] { const char* e = std::getenv("TLG_EXTRA_FRAMES"); return e != nullptr ? static_cast<u32>(std::atoi(e)) : 0u; }()};
std::mutex own_mutex;
struct OwnHandle {
    u64 write_gen = 0, writer_program = 0, gen_written = 0, last_read_gen = 0, versioned_for = 0;
    std::vector<std::pair<u64, u64>> ranges; ///< written by tick work in write_gen
    u64 scene_reads = 0, overlap_reads = 0, overlap_bytes = 0, same_gen = 0, older_gen = 0, versioned_bytes = 0, scene_writes = 0, reader_program = 0;
    bool whole = false;
};
std::unordered_map<u64, OwnHandle> own_handles;
std::atomic<u64> c_own_whole_versions{0}, c_own_uses{0}, c_own_untagged{0}, c_own_tick_written{0}, c_own_versioned{0};
std::atomic<u64> own_first_gen{0}, own_last_gen{0};
std::mutex x_mutex;
struct XManifest {
    u64 gen = 0;
    bool sealed = false, probed = false;
    std::unordered_map<u64, std::array<u64, 5>> reads; ///< key -> {site, address, size, hash, tag}
    u64 late = 0, intra = 0;
};
std::deque<XManifest> x_manifests;
u64 x_fd[2]{}, x_fd_gen[2]{};
u64 x_gen_counter = 0, x_published = 0;
std::atomic<u64> x_cur_gen{0};
thread_local bool t_x_override = false;
thread_local u64 t_x_gen = 0;
thread_local u64 t_x_tag = 0;
std::atomic<bool> x_in_scene{false};
thread_local int t_x_scene = -1; ///< a pass worker: the scene flag of the hand-over (-1: use the render thread's)
struct XTagStats {
    u64 ranges = 0, changed = 0, bytes = 0, sites = 0;
};
std::unordered_map<u64, XTagStats> x_tags; ///< under x_mutex
std::array<std::atomic<u64>, TwinSites> c_x_probed{}, c_x_same{}, c_x_changed{}, c_x_bytes_changed{};
std::atomic<u64> c_x_probe_after_two{0}, c_x_ticks_probed{0}, c_x_outside{0}, c_x_late{0}, c_x_intra{0}, c_x_no_gen{0}, c_x_dropped{0}, c_x_probe_ns{0};
std::array<std::atomic<u64>, TwinSites> c_tw_first{}, c_tw_same{}, c_tw_differ{}, c_tw_missing{}, c_tw_moved{}, c_tw_bytes_differ{};
std::atomic<u64> c_ticks{0}, c_images{0}, c_query_gens{0}, c_flips{0};
std::atomic<u64> c_twins{0};
constexpr u32 MaxDropDeps = 8;
std::array<std::atomic<u64>, MaxDropDeps * 2> drop_deps{}; ///< pairs (task vtable, input vtable); 0 = empty
std::atomic<u32> drop_count{0};
std::array<std::atomic<u64>, MaxDropDeps> c_drop_used{};

// K7: the render side starts after the physics step
std::atomic<bool> k7_on{false};
std::atomic<u64> k7_cap_us{3000};
std::atomic<u64> k7_offset_us{0}; ///< K7b: the render thread's BeginRecording starts this much later (yielding its core), 0 = off
std::atomic<u64> c_k7_offsets{0};
std::atomic<u32> id_phys_update{~0u}, id_phys_end{~0u}, id_begin_rec{~0u};
std::atomic<bool> phys_active{false};
std::atomic<u64> c_k7_gates{0}, c_k7_waits{0}, c_k7_wait_us{0}, c_k7_capped{0};

// ---- Task profiler (/task_profile?seconds=8&hz=1000, perf-leads "profile inside the critical tasks"): every thread that runs engine task spans
// registers a slot with its current task (the innermost span); a sampler suspends each such thread, reads its instruction pointer and the slot,
// and counts (task, game-image offset). Only while a profile runs; nothing otherwise beyond a relaxed load per span.
struct TaskSlot {
    std::atomic<u32> tid{0};
    std::atomic<u32> task{~0u}; ///< innermost running span id, ~0u none
    u32 stack[16]{};
    u32 depth = 0;
};
constexpr u32 MaxTaskSlots = 64;
std::array<TaskSlot, MaxTaskSlots> task_slots;
std::atomic<u32> task_slot_count{0};
std::atomic<bool> task_profiling{false};
thread_local TaskSlot* t_slot = nullptr;
TaskSlot* MySlot() {
    if (t_slot == nullptr) {
        const u32 i = task_slot_count.fetch_add(1, std::memory_order_relaxed);
        if (i >= MaxTaskSlots) {
            static TaskSlot overflow;
            t_slot = &overflow;
            return nullptr;
        }
        t_slot = &task_slots[i];
#ifdef _WIN32
        t_slot->tid.store(GetCurrentThreadId(), std::memory_order_release);
#endif
    }
    return t_slot->tid.load(std::memory_order_relaxed) != 0 ? t_slot : nullptr;
}
void SlotPush(u32 id) {
    if (TaskSlot* sl = MySlot(); sl != nullptr) {
        if (sl->depth < 16) {
            sl->stack[sl->depth] = id;
        }
        ++sl->depth;
        sl->task.store(id, std::memory_order_relaxed);
    }
}
void SlotPop() {
    if (TaskSlot* sl = MySlot(); sl != nullptr && sl->depth > 0) {
        --sl->depth;
        sl->task.store(sl->depth > 0 && sl->depth <= 16 ? sl->stack[sl->depth - 1] : ~0u, std::memory_order_relaxed);
    }
}

// K4: the game's kernel semaphores (src/runtime_sema.c): meters in TSC cycles and the spin-before-sleep setting, handed over at boot
void (*sema_meters_fn)(u64*, int) = nullptr;
volatile u64* sema_reject_ctl = nullptr; ///< C7c.1 O3c (runtime_sema.c): [0] on, [1] fast refusals, [2] locked refusals
volatile u64* sema_spin_cycles = nullptr;
std::atomic<u64> sema_spin_us{0};
double TscPerUs() {
    static const double rate = [] {
        const auto t0 = std::chrono::steady_clock::now();
        const u64 c0 = __rdtsc();
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        const u64 c1 = __rdtsc();
        const double us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count();
        return static_cast<double>(c1 - c0) / us;
    }();
    return rate;
}
void SetSemaSpin(u64 us) {
    sema_spin_us.store(us, std::memory_order_relaxed);
    if (sema_spin_cycles != nullptr) {
        *sema_spin_cycles = static_cast<u64>(static_cast<double>(us) * TscPerUs());
    }
}
nlohmann::json SemaJson() {
    nlohmann::json j;
    j["spin_us"] = sema_spin_us.load();
    if (sema_reject_ctl != nullptr) {
        j["reject_fast"] = {{"on", __atomic_load_n(&sema_reject_ctl[0], __ATOMIC_RELAXED) != 0}, {"fast", __atomic_load_n(&sema_reject_ctl[1], __ATOMIC_RELAXED)},
                            {"locked", __atomic_load_n(&sema_reject_ctl[2], __ATOMIC_RELAXED)}, {"stats_perthread", __atomic_load_n(&sema_reject_ctl[3], __ATOMIC_RELAXED) != 0}};
    }
    if (sema_meters_fn == nullptr) {
        j["meters"] = "not connected";
        return j;
    }
    u64 m[9]{};
    sema_meters_fn(m, 9);
    const double r = TscPerUs();
    j["signals"] = m[0];
    j["signal_us_total"] = static_cast<double>(m[1]) / r;
    j["wakes"] = m[2];
    j["blocks"] = m[3];
    j["blocked_us_total"] = static_cast<double>(m[4]) / r;
    j["wake_latency_us_total"] = static_cast<double>(m[5]) / r;
    j["spin_hits"] = m[6];
    j["spin_us_total"] = static_cast<double>(m[7]) / r;
    j["waits"] = m[8];
    return j;
}
} // namespace (reopened below)
/// Havok probe (TLG_HAVOK_PROBE=1, src/runtime_sema.c): the per thread kind meters and the yield sites appended to the K4 meters.
nlohmann::json HavokRuntimeJson() {
    nlohmann::json j;
    if (sema_meters_fn == nullptr) {
        j["meters"] = "not connected";
        return j;
    }
    constexpr int Base = 9, Kinds = 4, PerKind = 12, Sites = 8, Total = Base + Kinds * PerKind + Sites * 3;
    u64 m[Total]{};
    sema_meters_fn(m, Total);
    const double r = TscPerUs() / 1000.0; // cycles per ns
    static const char* const kind_names[Kinds] = {"other", "havok_worker", "game_worker", "main"};
    for (int k = 0; k < Kinds; ++k) {
        const u64* v = m + Base + k * PerKind;
        j["kinds"][kind_names[k]] = {{"sema_blocks", v[0]}, {"sema_block_ns", static_cast<u64>(v[1] / r)}, {"hk_blocks", v[2]},
                                     {"hk_block_ns", static_cast<u64>(v[3] / r)}, {"hk_wake_latency_ns", static_cast<u64>(v[4] / r)},
                                     {"hk_nowait", v[5]}, {"hk_signals", v[6]}, {"hk_signal_woke", v[7]}, {"mutex_contended", v[8]},
                                     {"mutex_wait_ns", static_cast<u64>(v[9] / r)}, {"yields", v[10]}, {"yield_ns", static_cast<u64>(v[11] / r)}};
    }
    j["spin_hits"] = m[6];
    j["spin_ns"] = static_cast<u64>(m[7] / r);
    j["spin_us_setting"] = sema_spin_us.load();
    const u64 base = NativeDraw::ImageBase();
    for (int i = 0; i < Sites; ++i) {
        const u64* v = m + Base + Kinds * PerKind + 3 * i;
        if (v[0] == 0) {
            continue;
        }
        const u64 site = v[0] >= base && v[0] < base + 0x8000000 ? v[0] - base + 0x1000000 : v[0];
        j["yield_sites"].push_back({{"site", fmt::format("{:#x}", site)}, {"in_image", v[0] >= base && v[0] < base + 0x8000000}, {"yields", v[1]},
                                    {"ns", static_cast<u64>(v[2] / r)}});
    }
    return j;
}
namespace {
std::atomic<u64> skip_below{0}, c_skipped_dispatches{0};
std::mutex skip_keep_mutex;
std::vector<u64> skip_keep{0xe15f3156, 0x9369a7f3, 0x950403da, 0xb664417a, 0xb5a91460, 0xbdcd8c92};

std::string_view StripTask(std::string_view v) {
    return v.starts_with("Task:") ? v.substr(5) : v;
}

/// `list` = name@us[+name@us...]: each registered span of that name gets its delay; every other span none (task_names_mutex held)
void ApplyTaskList(const std::string& list) {
    for (u32 id = 0; id < MaxTaskIds; ++id) {
        if (task_names[id].empty()) {
            continue;
        }
        u32 us = 0;
        size_t pos = 0;
        while (pos < list.size()) {
            const size_t end = std::min(list.find('+', pos), list.size());
            const std::string_view item{list.data() + pos, end - pos};
            const size_t at = item.rfind('@');
            if (at != std::string_view::npos && StripTask(item.substr(0, at)) == StripTask(task_names[id])) {
                us = static_cast<u32>(std::strtoul(std::string{item.substr(at + 1)}.c_str(), nullptr, 10));
            }
            pos = end + 1;
        }
        if (us != task_us[id].load(std::memory_order_relaxed)) {
            task_us[id].store(us, std::memory_order_relaxed);
            if (us != 0) {
                LOG_WARNING(Core, "TEST DELAY ON: task {} +{} us at each run", task_names[id], us);
            }
        }
    }
}

// GPU spin (made on first use, on the recording thread). One invocation runs a chain of `steps` multiply-adds and writes the result to a small buffer: the write
// keeps the loop (a loop without output is dead code; RADV removed the earlier clock-read loop whole, so that delay never waited). How long a step takes differs per
// chip and clock, so it is measured where it runs: two timestamps around every spin, and the measured time per step turns the asked us into steps for the next
// spins. Until the first measurement is back (a few frames) the start guess is used.
constexpr u32 SpinSlots = 8;             ///< timestamp pairs in turn: a pair is read back when its slot comes round again, frames later
constexpr u64 SpinMaxUs = 1'000'000;     ///< one frame's spin stays below the drivers' GPU watchdog (Windows: 2 s; a 2.3 s spin lost the device on the AMD test box)
std::once_flag spin_once;
vk::DescriptorSetLayout spin_set_layout{};
vk::PipelineLayout spin_layout{};
vk::Pipeline spin_pipeline{};
vk::QueryPool spin_stamps{};
VkBuffer spin_sink = VK_NULL_HANDLE;
VmaAllocation spin_sink_allocation{};
double spin_tick_ns = 1.0;   ///< timestampPeriod
u64 spin_stamp_mask = ~0ull; ///< the graphics queue's timestampValidBits
bool spin_ok = false;
std::mutex spin_mutex;                       ///< the slots and the measurement below
std::array<u32, SpinSlots> spin_slot_steps{}; ///< steps recorded in each slot (0: not used yet)
u32 spin_next = 0;
double spin_ns_per_step = 25.0; ///< start guess (the AMD test box measures about 23), replaced by the measurement
u64 spin_measured = 0;          ///< spins measured
double spin_measured_ns = 0.0;  ///< their GPU time together
double spin_last_ns = 0.0;
std::atomic<u64> c_gpu_capped{0};

void MakeSpin() {
    const VkbVulkan::Instance& instance = Core::Vkb::Device::Instance();
    const vk::PhysicalDevice physical = instance.GetPhysicalDevice();
    const u32 family = instance.GetGraphicsQueueFamilyIndex();
    const auto families = physical.getQueueFamilyProperties();
    const u32 valid_bits = family < families.size() ? families[family].timestampValidBits : 0;
    if (valid_bits == 0) {
        LOG_ERROR(Render_Vulkan, "test delay: the GPU delay needs timestamps on the graphics queue (timestampValidBits 0): GPU delay off");
        return;
    }
    spin_stamp_mask = valid_bits >= 64 ? ~0ull : (1ull << valid_bits) - 1;
    spin_tick_ns = physical.getProperties().limits.timestampPeriod;
    const vk::Device device = instance.GetDevice();
    const vk::DescriptorSetLayoutBinding sink{.binding = 0, .descriptorType = vk::DescriptorType::eStorageBuffer, .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute};
    spin_set_layout = device.createDescriptorSetLayout({.flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR, .bindingCount = 1, .pBindings = &sink}).value;
    const vk::PushConstantRange range{.stageFlags = vk::ShaderStageFlagBits::eCompute, .offset = 0, .size = sizeof(u32)};
    spin_layout = device.createPipelineLayout({.setLayoutCount = 1, .pSetLayouts = &spin_set_layout, .pushConstantRangeCount = 1, .pPushConstantRanges = &range}).value;
    const std::span<const u32> code{VKB_SPIN_COMP};
    const vk::ShaderModule module = device.createShaderModule({.codeSize = code.size_bytes(), .pCode = code.data()}).value;
    const auto [r, pipeline] = device.createComputePipeline({}, {.stage = {.stage = vk::ShaderStageFlagBits::eCompute, .module = module, .pName = "main"}, .layout = spin_layout});
    device.destroyShaderModule(module);
    const VkBufferCreateInfo buffer_info{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 16, .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT};
    const VmaAllocationCreateInfo alloc_info{.usage = VMA_MEMORY_USAGE_AUTO};
    if (r != vk::Result::eSuccess || vmaCreateBuffer(instance.GetAllocator(), &buffer_info, &alloc_info, &spin_sink, &spin_sink_allocation, nullptr) != VK_SUCCESS) {
        LOG_ERROR(Render_Vulkan, "test delay: spin pipeline or its buffer failed: GPU delay off");
        return;
    }
    spin_stamps = device.createQueryPool({.queryType = vk::QueryType::eTimestamp, .queryCount = 2 * SpinSlots}).value;
    spin_pipeline = pipeline;
    spin_ok = true;
}

void RecordSpin(vk::CommandBuffer cmd, u64 us) {
    std::call_once(spin_once, MakeSpin);
    if (!spin_ok) {
        c_gpu_skipped.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (us > SpinMaxUs) {
        if (c_gpu_capped.fetch_add(1, std::memory_order_relaxed) == 0) {
            LOG_WARNING(Render_Vulkan, "test delay: GPU delay {} us is above the {} us a frame's spin may take (GPU watchdog): capped", us, SpinMaxUs);
        }
        us = SpinMaxUs;
    }
    std::scoped_lock lock{spin_mutex};
    const u32 slot = spin_next;
    spin_next = (spin_next + 1) % SpinSlots;
    if (const u32 steps = spin_slot_steps[slot]; steps != 0) { // this slot's last spin, frames ago: its time per step
        std::array<u64, 4> stamps{}; // start, its availability, end, its availability
        const vk::Result status = Core::Vkb::Device::Instance().GetDevice().getQueryPoolResults(
            spin_stamps, 2 * slot, 2, sizeof(stamps), stamps.data(), 2 * sizeof(u64), vk::QueryResultFlagBits::e64 | vk::QueryResultFlagBits::eWithAvailability);
        if (status == vk::Result::eSuccess && stamps[1] != 0 && stamps[3] != 0) {
            const double ns = static_cast<double>((stamps[2] - stamps[0]) & spin_stamp_mask) * spin_tick_ns;
            spin_measured += 1;
            spin_measured_ns += ns;
            spin_last_ns = ns;
            if (steps >= 1000 && ns > 0.0) { // long enough that the dispatch's own start cost does not count
                spin_ns_per_step = ns / steps;
            }
        }
    }
    const double want = static_cast<double>(us) * 1000.0 / spin_ns_per_step;
    const u32 steps = static_cast<u32>(std::clamp(want, 1.0, 4294967295.0));
    spin_slot_steps[slot] = steps;
    // a serial step: everything before it finishes first, everything after waits for it (the stream's own barrier tracking does not see these: more order, never less)
    const vk::MemoryBarrier all{.srcAccessMask = vk::AccessFlagBits::eMemoryWrite, .dstAccessMask = vk::AccessFlagBits::eMemoryRead | vk::AccessFlagBits::eMemoryWrite};
    cmd.resetQueryPool(spin_stamps, 2 * slot, 2);
    cmd.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands, vk::PipelineStageFlagBits::eAllCommands, {}, all, {}, {});
    cmd.writeTimestamp(vk::PipelineStageFlagBits::eBottomOfPipe, spin_stamps, 2 * slot);
    cmd.bindPipeline(vk::PipelineBindPoint::eCompute, spin_pipeline);
    const vk::DescriptorBufferInfo sink_info{.buffer = spin_sink, .offset = 0, .range = 16};
    const vk::WriteDescriptorSet write{.dstBinding = 0, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &sink_info};
    cmd.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, spin_layout, 0, write);
    cmd.pushConstants(spin_layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(steps), &steps);
    cmd.dispatch(1, 1, 1);
    cmd.writeTimestamp(vk::PipelineStageFlagBits::eBottomOfPipe, spin_stamps, 2 * slot + 1);
    cmd.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands, vk::PipelineStageFlagBits::eAllCommands, {}, all, {}, {});
    c_gpu.fetch_add(1, std::memory_order_relaxed);
}

nlohmann::json SpinJson() {
    std::scoped_lock lock{spin_mutex};
    return {{"ns_per_step", spin_ns_per_step}, {"measured", spin_measured}, {"ms_mean", spin_measured != 0 ? spin_measured_ns / spin_measured / 1e6 : 0.0},
            {"ms_last", spin_last_ns / 1e6}, {"capped", c_gpu_capped.load()}};
}

nlohmann::json ReportJson() {
    nlohmann::json j;
    j["huge"] = {{"asked", huge_asked.load()}, {"running", huge_running.load()}, {"ms", huge_ms.load()},
                 {"done", {huge_done[0].load(), huge_done[1].load(), huge_done[2].load()}}, {"refused", {huge_refused[0].load(), huge_refused[1].load(), huge_refused[2].load()}}};
    for (int kind = 0; kind < 3; ++kind) for (int e = 1; e < 64; ++e)
        if (const u32 n = huge_why[kind][e].load(); n != 0) j["huge"]["why"].push_back({kind, e, n});
    j["us"] = {{"render", d_render.load()}, {"prepare", d_prepare.load()}, {"resolver", d_resolver.load()}, {"record", d_record.load()}, {"gpu", d_gpu.load()}, {"present", d_present.load()}};
    j["ran"] = {{"render", c_render.load()}, {"resolver", c_resolver.load()}, {"record", c_record.load()}, {"gpu", c_gpu.load()}, {"gpu_skipped", c_gpu_skipped.load()},
                {"present", c_present.load()}};
    j["gpu_spin"] = SpinJson(); // the GPU delay as it really ran (measured by timestamps)
    nlohmann::json tasks = nlohmann::json::object();
    u32 spans = 0;
    std::scoped_lock lock{task_names_mutex};
    for (u32 i = 0; i < MaxTaskIds; ++i) {
        spans += task_names[i].empty() ? 0 : 1;
        if (const u32 us = task_us[i].load(std::memory_order_relaxed); us != 0) {
            tasks[task_names[i]] = {{"us", us}, {"runs", task_runs[i].load()}};
        }
    }
    j["tasks"] = tasks;
    j["task_list"] = tasks_asked;
    j["skip_task"] = tasks_skipped;
    j["skip_task_runs"] = GuestHooks::SkippedTasks();
    j["slow_task"] = tasks_slow;
    j["slow_task_runs"] = GuestHooks::SlowTaskRuns();
    j["spans_registered"] = spans;
    j["no_capture"] = no_capture.load();
    j["c8"] = Core::C8::Live();
    j["skip_shadows"] = skip_shadows.load();
    j["runs"] = triangle_runs.load();
    j["low"] = {{"fewer", fewer_copies.load()}, {"dof", TlgSettings::Get().dof.load()}, {"ssr", TlgSettings::Get().ssr.load()}, {"motion_blur", TlgSettings::Get().motion_blur.load()}, {"ssao", TlgSettings::Get().ssao.load()}, {"bloom", TlgSettings::Get().bloom.load()}};
    j["radius"] = {{"metres", radius_m.load()}, {"lamps_too", radius_lamps.load()}, {"boy", {boy_x.load(), boy_y.load(), boy_z.load()}}, {"known", boy_ns.load() != 0}, {"kept_camera_lamp_sun", {c_radius_in[0].load(), c_radius_in[1].load(), c_radius_in[2].load()}},
                   {"left_out", {c_radius_out[0].load(), c_radius_out[1].load(), c_radius_out[2].load()}}};
    j["rest"] = rest_bits.load();
    j["skin_early"] = skin_early.load();
    j["no_cs_waw"] = no_cs_waw.load();
    j["sched_all"] = {{"on", sched_all.load()}, {"polls", c_sched_polls.load()}, {"moved", c_sched_moved.load()}, {"polls_moving_several", c_sched_multi.load()},
                      {"polls_idle", c_sched_idle.load()}};
    nlohmann::json drops = nlohmann::json::array();
    for (u32 i = 0; i < drop_count.load(); ++i) {
        drops.push_back({{"task", fmt::format("{:#x}", drop_deps[2 * i].load())}, {"input", fmt::format("{:#x}", drop_deps[2 * i + 1].load())}, {"used", c_drop_used[i].load()}});
    }
    j["drop_dep"] = drops;
    j["twin"] = {{"on", twin_on.load()}, {"twins", c_twins.load()}, {"census", twin_census.load()}, {"publish_ids", publish_ids.load()}};
    {
        nlohmann::json sites = nlohmann::json::array();
        for (u32 k = 0; k < TwinSites; ++k) {
            sites.push_back({{"first", c_tw_first[k].load()}, {"same", c_tw_same[k].load()}, {"differ", c_tw_differ[k].load()}, {"missing", c_tw_missing[k].load()}, {"moved", c_tw_moved[k].load()},
                             {"bytes_differ", c_tw_bytes_differ[k].load()}});
        }
        j["twin_census"] = sites;
        nlohmann::json xs = nlohmann::json::array();
        for (u32 k = 0; k < TwinSites; ++k) {
            xs.push_back({{"probed", c_x_probed[k].load()}, {"same", c_x_same[k].load()}, {"changed", c_x_changed[k].load()}, {"bytes_changed", c_x_bytes_changed[k].load()}});
        }
        j["xtick"] = {{"on", xtick_on.load()}, {"sites", xs}, {"ticks_probed", c_x_ticks_probed.load()}, {"outside", c_x_outside.load()}, {"late", c_x_late.load()},
                      {"intra", c_x_intra.load()}, {"no_gen", c_x_no_gen.load()}, {"dropped", c_x_dropped.load()}, {"probes_after_two_published", c_x_probe_after_two.load()}, {"probe_ms", static_cast<double>(c_x_probe_ns.load()) / 1e6}};
        {
            std::scoped_lock lock{x_mutex};
            std::vector<std::pair<u64, XTagStats>> tags(x_tags.begin(), x_tags.end());
            std::sort(tags.begin(), tags.end(), [](const auto& a, const auto& b) { return a.second.bytes > b.second.bytes; });
            nlohmann::json tj = nlohmann::json::array();
            for (size_t i = 0; i < tags.size() && i < 20; ++i) {
                if (tags[i].second.changed == 0) {
                    break;
                }
                char tag[24];
                std::snprintf(tag, sizeof(tag), "%016llx", static_cast<unsigned long long>(tags[i].first));
                tj.push_back({{"tag", tag}, {"ranges", tags[i].second.ranges}, {"changed", tags[i].second.changed}, {"bytes", tags[i].second.bytes}, {"sites", tags[i].second.sites}});
            }
            j["xtick"]["tags"] = tj;
        }
        {
            std::scoped_lock lock{xcensus_mutex};
            const double i0 = static_cast<double>(std::max<u64>(1, xcensus_images[0].load())), i1 = static_cast<double>(std::max<u64>(1, xcensus_images[1].load()));
            std::vector<std::pair<u64, std::array<u64, 2>>> rows(xcensus_counts.begin(), xcensus_counts.end());
            const auto diff = [&](const std::array<u64, 2>& c) { return std::abs(c[0] / i0 - c[1] / i1); };
            std::sort(rows.begin(), rows.end(), [&](const auto& a, const auto& b) { return diff(a.second) > diff(b.second); });
            nlohmann::json list = nlohmann::json::array();
            for (size_t i = 0; i < rows.size() && i < 40; ++i) {
                if (diff(rows[i].second) < 0.01) {
                    break;
                }
                char tag[24];
                std::snprintf(tag, sizeof(tag), "%016llx", static_cast<unsigned long long>(rows[i].first));
                list.push_back({{"program", tag}, {"per_real_image", rows[i].second[0] / i0}, {"per_extra_image", rows[i].second[1] / i1}});
            }
            j["xcensus"] = {{"on", xcensus_on.load()}, {"real_images", xcensus_images[0].load()}, {"extra_images", xcensus_images[1].load()},
                            {"programs", rows.size()}, {"differ", list}};
        }
        {
            std::scoped_lock lock{own_mutex};
            std::vector<std::pair<u64, const OwnHandle*>> hs;
            u64 tick_handles = 0, whole_read = 0;
            for (const auto& [h, o] : own_handles) {
                tick_handles += o.write_gen != 0 ? 1 : 0;
                whole_read += o.whole && o.overlap_reads != 0 ? 1 : 0;
                if (o.overlap_reads != 0) {
                    hs.push_back({h, &o});
                }
            }
            std::sort(hs.begin(), hs.end(), [](const auto& a, const auto& b) { return a.second->versioned_bytes > b.second->versioned_bytes; });
            nlohmann::json list = nlohmann::json::array();
            for (size_t i = 0; i < hs.size() && i < 40; ++i) {
                const OwnHandle& o = *hs[i].second;
                char wp[24], rp[24];
                std::snprintf(wp, sizeof(wp), "%016llx", static_cast<unsigned long long>(o.writer_program));
                std::snprintf(rp, sizeof(rp), "%016llx", static_cast<unsigned long long>(o.reader_program));
                list.push_back({{"whole", o.whole}, {"writer", wp}, {"reader", rp}, {"scene_reads", o.scene_reads}, {"overlap_reads", o.overlap_reads},
                                {"overlap_bytes", o.overlap_bytes}, {"versioned_bytes", o.versioned_bytes}, {"same_gen", o.same_gen}, {"older_gen", o.older_gen},
                                {"scene_writes", o.scene_writes}});
            }
            j["own"] = {{"on", own_on.load()}, {"uses", c_own_uses.load()}, {"untagged", c_own_untagged.load()}, {"tick_written_bytes", c_own_tick_written.load()},
                        {"versioned_bytes", c_own_versioned.load()}, {"handles_tick_written", tick_handles}, {"handles_read_by_scene", hs.size()}, {"whole_handles_read_by_scene", whole_read}, {"whole_versions", c_own_whole_versions.load()},
                        {"gens", own_last_gen.load() - own_first_gen.load()}, {"top", list}};
        }
        std::vector<const TwinPassStats*> list;
        {
            std::scoped_lock lock{twin_mutex};
            for (const auto& [k, ps] : twin_passes) {
                list.push_back(&ps);
            }
            std::sort(list.begin(), list.end(), [](const TwinPassStats* a, const TwinPassStats* b) { return a->reads[0] + a->reads[1] > b->reads[0] + b->reads[1]; });
            nlohmann::json passes = nlohmann::json::array();
            for (size_t i = 0; i < list.size() && i < 32; ++i) {
                const TwinPassStats& ps = *list[i];
                passes.push_back({{"dsv", ps.dsv}, {"rtv0", ps.rtv0}, {"reads0", ps.reads[0]}, {"reads1", ps.reads[1]}, {"draws0", ps.draws[0]}, {"draws1", ps.draws[1]}, {"ticks0", ps.ticks[0]}, {"ticks1", ps.ticks[1]},
                                  {"same", ps.same}, {"missing", ps.missing}, {"moved", ps.moved}});
            }
            j["twin_passes"] = passes;
            j["twin_ticks"] = twin_tick;
        }
    }
    j["ids"] = {{"ticks", c_ticks.load()}, {"images", c_images.load()}, {"query_gens", c_query_gens.load()}, {"flips", c_flips.load()}};
    j["k7"] = {{"on", k7_on.load()}, {"cap_us", k7_cap_us.load()}, {"gates", c_k7_gates.load()}, {"waits", c_k7_waits.load()}, {"wait_us", c_k7_wait_us.load()},
               {"capped", c_k7_capped.load()}, {"offset_us", k7_offset_us.load()}, {"offsets", c_k7_offsets.load()}, {"ids_known", id_phys_update.load() != ~0u && id_phys_end.load() != ~0u && id_begin_rec.load() != ~0u}};
    j["sema"] = SemaJson();
    j["light_fill"] = {{"fills", c_light_fills.load()}, {"ns", c_light_fill_ns.load()}};
    j["skip_dispatch_below"] = skip_below.load();
    j["empty_gpu"] = render::empty_gpu.load();
    j["cheap"] = {{"bits", render::cheap::bits.load()}, {"waits", render::cheap::waits.load()}, {"naps", render::cheap::naps.load()}, {"wait_ns", render::cheap::wait_ns.load()}, {"pools_made", render::cheap::pools_made.load()}, {"pools_kept", render::cheap::pools_kept.load()}, {"maps_direct", render::cheap::maps_direct.load()},
                  {"idle_signals", render::cheap::idle_signals.load()}, {"idle_quiet", render::cheap::idle_quiet.load()}, {"sweeps", render::cheap::sweeps.load()}, {"sweep_waits", render::cheap::sweep_waits.load()}, {"clears_spared", render::cheap::clears_spared.load()}, {"clears_done", render::cheap::clears_done.load()}, {"clears_wrong", render::cheap::clears_wrong.load()},
                  {"walk_nodes", render::cheap::walk_nodes.load()}, {"walk_calls", render::cheap::walk_calls.load()}, {"bound_nodes", render::cheap::bound_nodes.load()}, {"bound_calls", render::cheap::bound_calls.load()},
                  {"names_quick", render::cheap::names_quick.load()}, {"names_slow", render::cheap::names_slow.load()}, {"names_undone", render::cheap::names_undone.load()}, {"lists_warmed", render::cheap::lists_warmed.load()}, {"objects_warmed", render::cheap::objects_warmed.load()}, {"gc_rests", render::cheap::gc_rests.load()}, {"names_game", render::cheap::names_game.load()}};
    j["skipped_dispatches"] = c_skipped_dispatches.load();
    return j;
}

/// /test_delay?render=us&resolver=us&record=us&gpu=us&present=us&task=name@us+name@us ; ?off=1 clears every delay; no arguments: the state
nlohmann::json Endpoint(const Core::DebugServer::Params& p) {
    const auto set = [&p](const char* key, std::atomic<u64>& v) {
        if (const auto it = p.find(key); it != p.end()) {
            v.store(std::strtoull(it->second.c_str(), nullptr, 10), std::memory_order_relaxed);
        }
    };
    if (p.contains("off")) {
        for (std::atomic<u64>* v : {&d_render, &d_prepare, &d_resolver, &d_record, &d_gpu, &d_present}) {
            v->store(0, std::memory_order_relaxed);
        }
        no_capture.store(false, std::memory_order_relaxed);
        skip_shadows.store(0, std::memory_order_relaxed);
        release_hold.store(release_hold_default, std::memory_order_relaxed);
        ahead_past_hold.store(false, std::memory_order_relaxed);
        prerecord.store(prerecord_default, std::memory_order_relaxed);
        batch_submit.store(batch_submit_default, std::memory_order_relaxed);
        release_cut.store(release_cut_default, std::memory_order_relaxed);
        record_ahead.store(record_ahead_default, std::memory_order_relaxed);
        flip_in_turn.store(flip_in_turn_default, std::memory_order_relaxed);
        narrow_barriers.store(narrow_barriers_default, std::memory_order_relaxed);
        query_lane.store(false, std::memory_order_relaxed);
        seg_cap.store(0, std::memory_order_relaxed);
        seg_barrier_off.store(false, std::memory_order_relaxed);
        freeze_sim.store(false, std::memory_order_relaxed);
        no_signal_cut.store(no_signal_cut_default, std::memory_order_relaxed);
        fur_early.store(fur_early_default, std::memory_order_relaxed);
        no_cs_waw.store(false, std::memory_order_relaxed);
        sched_all.store(false, std::memory_order_relaxed);
        drop_count.store(0, std::memory_order_release);
        twin_on.store(false, std::memory_order_relaxed);
        Core::C8::SetLive(true);
        twin_census.store(false, std::memory_order_relaxed);
        publish_ids.store(false, std::memory_order_relaxed);
        xtick_on.store(false, std::memory_order_relaxed);
        own_on.store(false, std::memory_order_relaxed);
        NativeFrame::SetQueryWake(false, true);
        NativeFrame::SetJobSleep(false, true);
        NativeSystems::SetSr2Edge(false, true);
        job_times_on.store(false, std::memory_order_relaxed);
        extra_frames.store(0, std::memory_order_relaxed);
        k7_on.store(false, std::memory_order_relaxed);
        k7_offset_us.store(0, std::memory_order_relaxed);
        SetSemaSpin(0);
        skip_below.store(0, std::memory_order_relaxed);
        render::empty_gpu.store(0, std::memory_order_relaxed);
        std::scoped_lock lock{task_names_mutex};
        tasks_skipped = GuestHooks::SkipTasks("");
        tasks_asked.clear();
        ApplyTaskList(tasks_asked);
    }
    set("skip_dispatch_below", skip_below);
    set("empty_gpu", render::empty_gpu);
    if (const auto it = p.find("skip_keep"); it != p.end()) {
        std::scoped_lock lock{skip_keep_mutex};
        for (const char* q = it->second.c_str(); *q != 0;) {
            char* end = nullptr;
            const u64 h = std::strtoull(q, &end, 16);
            if (end == q) {
                break;
            }
            skip_keep.push_back(h);
            q = (*end == '+' || *end == ' ' || *end == ',') ? end + 1 : end;
        }
    }
    if (const auto it = p.find("k7"); it != p.end()) {
        k7_on.store(it->second == "1", std::memory_order_relaxed);
    }
    set("k7_cap_us", k7_cap_us);
    set("k7_offset_us", k7_offset_us);
    if (const auto it = p.find("sema_reject"); it != p.end() && sema_reject_ctl != nullptr) { // C7c.1 O3c: refuse full-semaphore signals before the lock
        __atomic_store_n(&sema_reject_ctl[0], it->second == "1" ? 1 : 0, __ATOMIC_RELAXED);
    }
    if (const auto it = p.find("sema_spin"); it != p.end()) {
        SetSemaSpin(std::strtoull(it->second.c_str(), nullptr, 10));
    }
    if (const auto it = p.find("sema_spin_main"); it != p.end()) { // K8: only the engine's task manager thread ("main") spins
        const u64 us = std::strtoull(it->second.c_str(), nullptr, 10);
        sema_spin_us.store(us, std::memory_order_relaxed);
        if (sema_spin_cycles != nullptr) {
            *sema_spin_cycles = us != 0 ? (static_cast<u64>(static_cast<double>(us) * TscPerUs()) | (u64{1} << 63)) : 0;
        }
    }
    if (const auto it = p.find("hk_spin"); it != p.end()) { // Havok research: only the hkSemaphore waits (Havok workers, the step's caller) spin up to us before blocking
        const u64 us = std::strtoull(it->second.c_str(), nullptr, 10);
        sema_spin_us.store(us, std::memory_order_relaxed);
        if (sema_spin_cycles != nullptr) {
            *sema_spin_cycles = us != 0 ? (static_cast<u64>(static_cast<double>(us) * TscPerUs()) | (u64{1} << 62)) : 0;
        }
    }
    if (const auto it = p.find("sched_all"); it != p.end()) {
        sched_all.store(it->second == "1", std::memory_order_relaxed);
    }
    if (const auto it = p.find("shadow_own"); it != p.end()) { // exp-shadow-scene S7 (TLG_SHADOW_OWN): 0 the game's own pass, 1 ours
        Core::ShadowOwn::SetLive(it->second != "0");
    }
    if (const auto it = p.find("shadow_lights"); it != p.end()) { // how many of the scene's light views are ours to take (1, 2)
        Core::ShadowOwn::SetLights(static_cast<u32>(std::strtoul(it->second.c_str(), nullptr, 10)));
    }
    if (const auto it = p.find("lamp_tiles"); it != p.end()) {
        Core::ShadowOwn::SetTiles(static_cast<u32>(std::strtoul(it->second.c_str(), nullptr, 10)));
    }
    if (const auto it = p.find("shadow_parts"); it != p.end()) { // 1 the game leaves the view's preparation out, 2 hidden sections are left out
        Core::ShadowOwn::SetParts(static_cast<u32>(std::strtoul(it->second.c_str(), nullptr, 10)));
    }
    if (const auto it = p.find("gbuffer_own"); it != p.end()) { // the geometry scene (TLG_GBUFFER_OWN): 0 the game's pass, 1 ours, check compares
        Core::GeometryOwn::SetMode(it->second);
    }
    if (const auto it = p.find("gbuffer_parts"); it != p.end()) { // 1 the game leaves this pass's preparation out, 2 the facts are read on the planner's thread
        Core::GeometryOwn::SetParts(static_cast<u32>(std::strtoul(it->second.c_str(), nullptr, 10)));
    }
    if (const auto it = p.find("gbuffer_fault"); it != p.end()) { // tests: what is made wrong (geometry_live/plan.h), 16: every frame is refused
        Core::GeometryOwn::SetFaults(static_cast<u32>(std::strtoul(it->second.c_str(), nullptr, 10)));
    }
    if (const auto it = p.find("shadow_check"); it != p.end()) { // 0: the check mode of the launch rests
        Core::C8::Verify::SetPaused(it->second == "0");
    }
    if (const auto it = p.find("shadow_fault"); it != p.end()) { // tests: what is made to fail (shadow_live/own.h)
        Core::ShadowOwn::SetFaults(static_cast<u32>(std::strtoul(it->second.c_str(), nullptr, 10)));
    }
    if (const auto it = p.find("c8"); it != p.end()) {
        Core::C8::SetLive(it->second != "0");
    }
    if (const auto it = p.find("twin"); it != p.end()) {
        twin_on.store(it->second == "1", std::memory_order_relaxed);
    }
    if (const auto it = p.find("xcensus"); it != p.end()) {
        const bool on = it->second == "1";
        if (on) {
            std::scoped_lock lock{xcensus_mutex};
            xcensus_counts.clear();
            xcensus_images[0].store(0), xcensus_images[1].store(0);
        }
        xcensus_on.store(on, std::memory_order_relaxed);
    }
    if (const auto it = p.find("xshots"); it != p.end()) {
        // e<K> the extra present, r<K> the game's present: one shot, numbered K (one kind at a time: the screenshot slot takes one)
        const bool extra = !it->second.empty() && it->second[0] == 'e';
        const u32 k = static_cast<u32>(std::atoi(it->second.c_str() + 1));
        xshots_total.store(k + 1);
        (extra ? xshots_extra : xshots_real).store(1);
    }
    if (const auto it = p.find("gchunks"); it != p.end()) {
        gchunks.store(static_cast<u32>(std::atoi(it->second.c_str())), std::memory_order_relaxed);
    }
    if (const auto it = p.find("gsplit"); it != p.end()) {
        gsplit.store(it->second == "1", std::memory_order_relaxed);
    }
    if (const auto it = p.find("ahead"); it != p.end()) {
        splice_ahead.store(it->second == "1", std::memory_order_relaxed);
    }
    if (const auto it = p.find("cut_after_pass"); it != p.end()) {
        cut_after_pass.store(it->second == "1", std::memory_order_relaxed);
    }
    if (const auto it = p.find("release_hold"); it != p.end()) {
        release_hold.store(it->second == "1", std::memory_order_relaxed);
    }
    if (const auto it = p.find("freeze_sim"); it != p.end()) {
        freeze_sim.store(it->second == "1", std::memory_order_relaxed);
    }
    if (const auto it = p.find("seg_barrier_off"); it != p.end()) {
        seg_barrier_off.store(it->second == "1", std::memory_order_relaxed);
    }
    if (const auto it = p.find("seg_cap"); it != p.end()) {
        seg_cap.store(static_cast<u32>(std::atoi(it->second.c_str())), std::memory_order_relaxed);
    }
    if (const auto it = p.find("record_ahead"); it != p.end()) {
        record_ahead.store(static_cast<u32>(std::strtoul(it->second.c_str(), nullptr, 10)), std::memory_order_relaxed);
    }
    if (const auto it = p.find("flip_in_turn"); it != p.end()) {
        flip_in_turn.store(it->second == "1", std::memory_order_relaxed);
    }
    if (const auto it = p.find("narrow_barriers"); it != p.end()) {
        narrow_barriers.store(it->second == "1", std::memory_order_relaxed);
    }
    if (const auto it = p.find("async_lane"); it != p.end()) {
        async_lane.store(static_cast<u32>(std::strtoul(it->second.c_str(), nullptr, 10)), std::memory_order_relaxed);
    }
    if (const auto it = p.find("lane_first"); it != p.end()) {
        lane_first.store(it->second == "1", std::memory_order_relaxed);
    }
    if (const auto it = p.find("query_lane"); it != p.end()) {
        query_lane.store(it->second == "1", std::memory_order_relaxed);
    }
    if (const auto it = p.find("release_cut"); it != p.end()) {
        release_cut.store(static_cast<u32>(std::strtoul(it->second.c_str(), nullptr, 10)), std::memory_order_relaxed);
    }
    if (const auto it = p.find("batch_submit"); it != p.end()) {
        batch_submit.store(it->second == "1", std::memory_order_relaxed);
    }
    if (const auto it = p.find("no_signal_cut"); it != p.end()) {
        no_signal_cut.store(it->second == "1", std::memory_order_relaxed);
    }
    if (const auto it = p.find("fur_early"); it != p.end()) {
        fur_early.store(it->second == "1", std::memory_order_relaxed);
    }
    if (const auto it = p.find("prerecord"); it != p.end()) {
        prerecord.store(it->second == "1", std::memory_order_relaxed);
    }
    if (const auto it = p.find("ahead_past_hold"); it != p.end()) {
        ahead_past_hold.store(it->second == "1", std::memory_order_relaxed);
    }
    if (const auto it = p.find("gskip"); it != p.end()) {
        gskip.store(it->second == "1", std::memory_order_relaxed);
    }
    if (const auto it = p.find("gbuf_half"); it != p.end()) {
        gbuf_half.store(it->second == "1", std::memory_order_relaxed);
    }
    if (const auto it = p.find("xobj"); it != p.end()) {
        extra_objects.store(static_cast<u32>(std::atoi(it->second.c_str())), std::memory_order_relaxed);
    }
    if (const auto it = p.find("extra_still"); it != p.end()) {
        extra_still.store(static_cast<u32>(std::atoi(it->second.c_str())), std::memory_order_relaxed);
    }
    if (const auto it = p.find("extra_s10"); it != p.end()) {
        extra_s10.store(static_cast<u32>(std::atoi(it->second.c_str())), std::memory_order_relaxed);
    }
    if (const auto it = p.find("video"); it != p.end()) { // every presented frame recorded for N seconds (user/screenshots, the Shift+F12 recorder)
        TlgCapture::RequestVideo(std::atof(it->second.c_str()));
    }
    if (const auto it = p.find("extra_before"); it != p.end()) {
        extra_before.store(it->second == "1");
    }
    if (const auto it = p.find("extra_own"); it != p.end()) {
        extra_own.store(it->second == "1");
    }
    if (const auto it = p.find("extra_always"); it != p.end()) {
        extra_always.store(it->second == "1");
    }
    if (const auto it = p.find("extra_frames"); it != p.end()) {
        extra_frames.store(static_cast<u32>(std::atoi(it->second.c_str())), std::memory_order_relaxed);
    }
    if (const auto it = p.find("sr2_edge"); it != p.end()) {
        NativeSystems::SetSr2Edge(it->second == "1", false);
    }
    if (const auto it = p.find("watch_us"); it != p.end()) {
        NativeFrame::SetWatchUs(static_cast<u32>(std::strtoul(it->second.c_str(), nullptr, 10)));
    }
    if (const auto it = p.find("hook_report"); it != p.end()) {
        GuestHooks::SetReportEvery(static_cast<u32>(std::strtoul(it->second.c_str(), nullptr, 10)));
    }
    if (const auto it = p.find("cheap"); it != p.end()) {
        render::cheap::bits.store(static_cast<u32>(std::strtoul(it->second.c_str(), nullptr, 10)));
    }
    if (const auto it = p.find("job_told"); it != p.end()) {
        NativeFrame::SetJobTold(it->second == "1");
    }
    if (const auto it = p.find("graph_chain"); it != p.end()) {
        NativeFrame::SetGraphChain(static_cast<u32>(std::strtoul(it->second.c_str(), nullptr, 10)));
    }
    if (const auto it = p.find("job_gate"); it != p.end()) {
        NativeFrame::SetJobGate(it->second == "1");
    }
    if (const auto it = p.find("spread"); it != p.end()) {
        NativePhysics::SetSpread(static_cast<u32>(std::strtoul(it->second.c_str(), nullptr, 10)));
    }
    if (const auto it = p.find("job_workers"); it != p.end()) {
        NativeFrame::SetJobWorkers(static_cast<u32>(std::strtoul(it->second.c_str(), nullptr, 10)));
    }
    if (const auto it = p.find("job_pick"); it != p.end()) {
        NativeFrame::SetJobPick(it->second == "1");
    }
    if (const auto it = p.find("ring_peek"); it != p.end()) {
        NativeFrame::SetRingPeek(it->second == "1");
    }
    if (const auto it = p.find("nap_yield"); it != p.end()) {
        NativeFrame::SetNapYield(it->second == "1");
    }
    if (const auto it = p.find("wide_cull2"); it != p.end()) {
        wide_cull2_on.store(it->second == "1", std::memory_order_relaxed);
    }
    if (const auto it = p.find("m4_ao"); it != p.end()) {
        m4_ao_on.store(it->second == "1", std::memory_order_relaxed);
    }
    if (const auto it = p.find("m4_fog"); it != p.end()) {
        m4_fog_on.store(it->second == "1", std::memory_order_relaxed);
    }
    if (const auto it = p.find("fewer"); it != p.end()) {
        fewer_copies.store(static_cast<u32>(std::strtoul(it->second.c_str(), nullptr, 10)), std::memory_order_relaxed);
    }
    if (const auto it = p.find("m4_facing"); it != p.end()) {
        m4_facing_on.store(it->second == "1", std::memory_order_relaxed);
    }
    if (const auto it = p.find("stats_perthread"); it != p.end()) {
        NativeFrame::SetStatsPerThread(it->second == "1");
        if (sema_reject_ctl != nullptr) { // the runtime's mutex/condvar/semaphore statistics too (C7 M2/O3d)
            __atomic_store_n(&sema_reject_ctl[3], it->second == "1" ? 1 : 0, __ATOMIC_RELAXED);
        }
    }
    if (const auto it = p.find("job_sleep"); it != p.end()) {
        NativeFrame::SetJobSleep(it->second == "1", false);
    }
    if (const auto it = p.find("query_wake"); it != p.end()) {
        NativeFrame::SetQueryWake(it->second == "1", false);
    }
    if (const auto it = p.find("havok_probe"); it != p.end()) {
        NativePhysics::SetProbe(it->second == "1");
    }
    if (const auto it = p.find("job_times"); it != p.end()) {
        job_times_on.store(it->second == "1", std::memory_order_relaxed);
    }
    if (const auto it = p.find("own"); it != p.end()) {
        const bool on = it->second == "1";
        if (on) {
            std::scoped_lock lock{own_mutex};
            own_handles.clear();
            own_first_gen.store(0), own_last_gen.store(0);
        }
        own_on.store(on, std::memory_order_relaxed);
    }
    if (const auto it = p.find("xtick"); it != p.end()) {
        xtick_on.store(it->second == "1", std::memory_order_relaxed);
        if (it->second == "1") {
            std::scoped_lock lock{x_mutex};
            x_tags.clear();
        }
    }
    if (const auto it = p.find("publish_ids"); it != p.end()) {
        publish_ids.store(it->second == "1", std::memory_order_relaxed);
    }
    if (const auto it = p.find("twin_census"); it != p.end()) {
        const bool on = it->second == "1";
        twin_census.store(on, std::memory_order_relaxed);
        if (on) {
            {
                std::scoped_lock lock{twin_mutex};
                twin_passes.clear();
                twin_tick = 0;
            }
            twin_on.store(true, std::memory_order_relaxed);
        }
    }
    if (const auto it = p.find("drop_dep"); it != p.end()) { // task:input+task:input (hex Ghidra vtables)
        drop_count.store(0, std::memory_order_release);
        u32 n = 0;
        for (const char* q = it->second.c_str(); *q != 0 && n < MaxDropDeps;) {
            char* end = nullptr;
            const u64 task = std::strtoull(q, &end, 16);
            if (end == q || *end != ':') {
                break;
            }
            const char* q2 = end + 1;
            const u64 input = std::strtoull(q2, &end, 16);
            if (end == q2) {
                break;
            }
            drop_deps[2 * n].store(task, std::memory_order_relaxed);
            drop_deps[2 * n + 1].store(input, std::memory_order_relaxed);
            c_drop_used[n].store(0, std::memory_order_relaxed);
            ++n;
            q = (*end == '+' || *end == ' ' || *end == ',') ? end + 1 : end;
        }
        drop_count.store(n, std::memory_order_release);
    }
    if (const auto it = p.find("no_cs_waw"); it != p.end()) {
        no_cs_waw.store(it->second == "1", std::memory_order_relaxed);
    }
    if (const auto it = p.find("skin_early"); it != p.end()) {
        skin_early.store(it->second == "1" ? 1 : 0, std::memory_order_relaxed);
    }
    if (const auto it = p.find("rest"); it != p.end()) {
        rest_bits.store(static_cast<u32>(std::strtoul(it->second.c_str(), nullptr, 10)), std::memory_order_relaxed);
    }
    if (const auto it = p.find("runs"); it != p.end()) {
        triangle_runs.store(static_cast<u32>(std::strtoul(it->second.c_str(), nullptr, 10)), std::memory_order_relaxed);
    }
    if (const auto it = p.find("radius"); it != p.end()) {
        radius_m.store(std::strtof(it->second.c_str(), nullptr), std::memory_order_relaxed);
    }
    for (const auto& [key, value] : std::initializer_list<std::pair<const char*, std::atomic<int>*>>{
             {"dof", &TlgSettings::Get().dof}, {"ssr", &TlgSettings::Get().ssr}, {"motion_blur", &TlgSettings::Get().motion_blur}, {"ssao", &TlgSettings::Get().ssao}, {"bloom", &TlgSettings::Get().bloom}}) {
        if (const auto it = p.find(key); it != p.end()) { // (settings of the in-game menu, for this launch only: nothing is saved)
            value->store(std::clamp(std::atoi(it->second.c_str()), 0, 100), std::memory_order_relaxed);
        }
    }
    if (const auto it = p.find("radius_lamps"); it != p.end()) {
        radius_lamps.store(it->second == "1", std::memory_order_relaxed);
    }
    if (const auto it = p.find("hide"); it != p.end()) {
        const std::unique_lock lock{hide_mutex};
        hide_known.clear(), hide_word = it->second == "-" ? std::string{} : Lower(it->second), hide_on.store(!hide_word.empty(), std::memory_order_relaxed);
        render::leave_out::hidden.store(hide_word.empty() ? nullptr : &HiddenByName, std::memory_order_relaxed);
    }
    if (const auto it = p.find("cull_list"); it != p.end()) {
        const std::scoped_lock lock{cull_list_mutex};
        cull_list.clear(), cull_list_until.store(std::chrono::steady_clock::now().time_since_epoch().count() + 1'200'000'000, std::memory_order_relaxed);
    }
    if (const auto it = p.find("skip_shadows"); it != p.end()) {
        skip_shadows.store(static_cast<u32>(std::strtoul(it->second.c_str(), nullptr, 10)), std::memory_order_relaxed);
    }
    if (const auto it = p.find("no_capture"); it != p.end()) {
        no_capture.store(it->second == "1", std::memory_order_relaxed);
    }
    set("render", d_render);
    set("prepare", d_prepare);
    if (const auto it = p.find("huge"); it != p.end()) {
        AskHugePages(static_cast<u32>(std::strtoul(it->second.c_str(), nullptr, 10)) & 7u);
    }
    set("resolver", d_resolver);
    set("record", d_record);
    set("gpu", d_gpu);
    set("present", d_present);
    if (const auto it = p.find("slow_task"); it != p.end()) {
        const auto hz = p.find("slow_hz");
        std::scoped_lock lock{task_names_mutex};
        tasks_slow = GuestHooks::SlowTasks(it->second, hz != p.end() ? static_cast<u32>(std::strtoul(hz->second.c_str(), nullptr, 10)) : 0);
    }
    if (const auto it = p.find("skip_task"); it != p.end()) {
        std::scoped_lock lock{task_names_mutex};
        tasks_skipped = GuestHooks::SkipTasks(it->second);
    }
    if (const auto it = p.find("task"); it != p.end()) {
        std::scoped_lock lock{task_names_mutex};
        tasks_asked = it->second;
        ApplyTaskList(tasks_asked);
    }
    if (p.size() != 0) {
        LOG_WARNING(Core, "TEST DELAY set: render {} us, resolver {} us, record {} us, gpu {} us, present {} us, tasks '{}'", d_render.load(), d_resolver.load(),
                    d_record.load(), d_gpu.load(), d_present.load(), tasks_asked);
    }
    return ReportJson();
}

// ---- K1 thread layout test (/test_layout, design review 2026-12-01): affinity masks by thread group, applied live, re-applied about once a second for
// threads made since. Groups by thread name: render = ps4render*, backend = vkb:* and tlg:Present, engine = workerThread* and main, havok =
// HavokWorkerThread, other = everything else. A mask of 0 (or ?off=1) = every logical CPU of the process. Test only.
constexpr const char* LayoutGroups[] = {"render", "backend", "engine", "havok", "other"};
std::array<std::atomic<u64>, 5> layout_mask{};
// K6: thread priority by group (Windows THREAD_PRIORITY_*: -2 lowest .. 2 highest); kNoPrio = leave it. Each thread's own priority is kept from the
// first change and given back by ?off=1.
constexpr int kNoPrio = 100;
std::array<std::atomic<int>, 5> layout_prio{kNoPrio, kNoPrio, kNoPrio, kNoPrio, kNoPrio};
std::mutex prio_mutex;
std::unordered_map<u32, int> prio_original;
std::atomic<bool> layout_on{false};
std::atomic<u64> c_layout_threads{0}, c_layout_applied{0};

u32 GroupOf(const std::string& name) {
    if (name.starts_with("ps4render")) return 0;
    if (name.starts_with("vkb:") || name == "tlg:Present") return 1;
    if (name.starts_with("workerThread") || name == "main") return 2;
    if (name == "HavokWorkerThread") return 3;
    return 4;
}

void ApplyLayout() {
#ifdef _WIN32
    DWORD_PTR process = 0, system = 0;
    GetProcessAffinityMask(GetCurrentProcess(), &process, &system);
    u64 n = 0;
    for (const auto& [tid, name] : VideoCore::ThreadNames()) {
        const u64 m = layout_mask[GroupOf(name)].load(std::memory_order_relaxed);
        const int pr = layout_prio[GroupOf(name)].load(std::memory_order_relaxed);
        if (const HANDLE h = OpenThread(THREAD_SET_INFORMATION | THREAD_QUERY_INFORMATION, FALSE, tid); h != nullptr) {
            if (SetThreadAffinityMask(h, m != 0 ? static_cast<DWORD_PTR>(m & process) : process) != 0) {
                ++n;
            }
            std::scoped_lock lock{prio_mutex};
            if (pr != kNoPrio) {
                prio_original.try_emplace(tid, GetThreadPriority(h));
                SetThreadPriority(h, pr);
            } else if (const auto it = prio_original.find(tid); it != prio_original.end()) {
                SetThreadPriority(h, it->second); // back to its own priority
                prio_original.erase(it);
            }
            CloseHandle(h);
        }
    }
    c_layout_threads.store(n, std::memory_order_relaxed);
    c_layout_applied.fetch_add(1, std::memory_order_relaxed);
#endif
}

nlohmann::json LayoutEndpoint(const Core::DebugServer::Params& p) {
    if (p.contains("off")) {
        for (auto& m : layout_mask) {
            m.store(0, std::memory_order_relaxed);
        }
        for (auto& pr : layout_prio) {
            pr.store(kNoPrio, std::memory_order_relaxed);
        }
    }
    for (u32 g = 0; g < 5; ++g) {
        if (const auto it = p.find(LayoutGroups[g]); it != p.end()) {
            layout_mask[g].store(std::strtoull(it->second.c_str(), nullptr, 0), std::memory_order_relaxed);
        }
        if (const auto it = p.find(std::string{"prio_"} + LayoutGroups[g]); it != p.end()) {
            layout_prio[g].store(std::clamp(std::atoi(it->second.c_str()), -2, 2), std::memory_order_relaxed);
        }
    }
    bool any = false;
    for (const auto& m : layout_mask) {
        any |= m.load(std::memory_order_relaxed) != 0;
    }
    for (const auto& pr : layout_prio) {
        any |= pr.load(std::memory_order_relaxed) != kNoPrio;
    }
    if (p.size() != 0) {
        ApplyLayout(); // (also resets every thread to the process mask when all are 0)
        layout_on.store(any, std::memory_order_relaxed);
        LOG_WARNING(Core, "TEST LAYOUT: render {:#x} backend {:#x} engine {:#x} havok {:#x} other {:#x} ({} threads)", layout_mask[0].load(), layout_mask[1].load(),
                    layout_mask[2].load(), layout_mask[3].load(), layout_mask[4].load(), c_layout_threads.load());
    }
    nlohmann::json j;
    for (u32 g = 0; g < 5; ++g) {
        j["masks"][LayoutGroups[g]] = fmt::format("{:#x}", layout_mask[g].load());
        j["priority"][LayoutGroups[g]] = layout_prio[g].load() == kNoPrio ? nlohmann::json("own") : nlohmann::json(layout_prio[g].load());
    }
    j["on"] = layout_on.load();
    j["threads_set"] = c_layout_threads.load();
    j["applied"] = c_layout_applied.load();
    return j;
}

nlohmann::json TaskProfile(const Core::DebugServer::Params& p) {
    nlohmann::json j;
#ifdef _WIN32
    const double seconds = p.contains("seconds") ? std::atof(p.at("seconds").c_str()) : 8.0;
    const u32 hz = p.contains("hz") ? static_cast<u32>(std::strtoul(p.at("hz").c_str(), nullptr, 10)) : 1000u;
    const u64 base = Core::GuestHooks::EbootBase();
    for (auto& sl : task_slots) { // fresh stacks: spans that began before the profile are not known (their samples count as "(none)" until they end)
        sl.depth = 0;
        sl.task.store(~0u, std::memory_order_relaxed);
    }
    task_profiling.store(true, std::memory_order_release);
    std::this_thread::sleep_for(std::chrono::milliseconds(300)); // slots of threads that run spans register now
    const u32 n_slots = std::min(task_slot_count.load(), MaxTaskSlots);
    std::vector<HANDLE> handles(n_slots, nullptr);
    for (u32 i = 0; i < n_slots; ++i) {
        handles[i] = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, task_slots[i].tid.load());
    }
    std::unordered_map<u64, u32> counts; // (task << 32) | image offset (or 0xffffffff outside the image)
    std::unordered_map<u32, std::unordered_map<u64, u32>> host;      // task -> instruction pointer outside the game image -> samples
    u64 samples = 0;
    const auto end = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
    const auto period = std::chrono::nanoseconds(1'000'000'000ull / std::max(hz, 1u));
    auto next = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() < end) {
        for (u32 i = 0; i < n_slots; ++i) {
            if (handles[i] == nullptr || SuspendThread(handles[i]) == static_cast<DWORD>(-1)) {
                continue;
            }
            CONTEXT ctx{};
            ctx.ContextFlags = CONTEXT_CONTROL;
            const bool ok = GetThreadContext(handles[i], &ctx) != 0;
            const u32 task = task_slots[i].task.load(std::memory_order_relaxed);
            ResumeThread(handles[i]);
            if (!ok) {
                continue;
            }
            const u64 off = ctx.Rip >= base && ctx.Rip - base < 0x8000000ull ? ctx.Rip - base : 0xffffffffull;
            ++counts[(static_cast<u64>(task) << 32) | off];
            if (off == 0xffffffffull) {
                ++host[task][ctx.Rip];
            }
            ++samples;
        }
        next += period;
        std::this_thread::sleep_until(next);
    }
    task_profiling.store(false, std::memory_order_release);
    for (HANDLE h : handles) {
        if (h != nullptr) {
            CloseHandle(h);
        }
    }
    // per task: samples and the image offsets (Ghidra address = offset + 0x1000000)
    std::unordered_map<u32, std::vector<std::pair<u32, u32>>> per;
    std::unordered_map<u32, u64> per_total;
    for (const auto& [k, c] : counts) {
        per[static_cast<u32>(k >> 32)].push_back({static_cast<u32>(k), c});
        per_total[static_cast<u32>(k >> 32)] += c;
    }
    j["samples"] = samples;
    j["threads"] = n_slots;
    j["seconds"] = seconds;
    j["hz"] = hz;
    j["note"] = "per task: samples and [ghidra address, samples] of the sampled instruction (0 = outside the game image: our code, system, driver)";
    auto& tasks = j["tasks"] = nlohmann::json::object();
    std::scoped_lock lock{task_names_mutex};
    for (auto& [task, list] : per) {
        std::sort(list.begin(), list.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
        const std::string name = task == ~0u ? std::string{"(none)"} : task < MaxTaskIds && !task_names[task].empty() ? task_names[task] : fmt::format("span {}", task);
        auto& t = tasks[name];
        t["samples"] = per_total[task];
        auto& top = t["top"] = nlohmann::json::array();
        for (size_t i = 0; i < list.size() && i < 400; ++i) {
            top.push_back({list[i].first == 0xffffffffu ? 0u : list[i].first + 0x1000000u, list[i].second});
        }
        // outside the game image: module + offset (tlg-probe.exe offsets resolve with llvm-symbolizer)
        std::unordered_map<std::string, u32> by_place;
        for (const auto& [rip, c] : host[task]) {
            HMODULE module = nullptr;
            std::string place = "unknown";
            if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(rip), &module) &&
                module != nullptr) {
                char path[MAX_PATH]{};
                GetModuleFileNameA(module, path, MAX_PATH);
                std::string mod{path};
                mod = mod.substr(mod.find_last_of("\/") + 1);
                place = fmt::format("{}+{:#x}", mod, rip - reinterpret_cast<u64>(module));
            }
            by_place[place] += c;
        }
        std::vector<std::pair<std::string, u32>> places(by_place.begin(), by_place.end());
        std::sort(places.begin(), places.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
        auto& hj = t["host"] = nlohmann::json::array();
        for (size_t i = 0; i < places.size() && i < 300; ++i) {
            hj.push_back({places[i].first, places[i].second});
        }
    }
#else
    (void)p;
    j["error"] = "Windows only";
#endif
    return j;
}

void RegisterEndpoint() {
    static std::once_flag once;
    std::call_once(once, [] {
        Core::DebugServer::Register("/test_delay",
                                    "sensitivity test delays: ?render=us&resolver=us&record=us&gpu=us&present=us&task=name@us+name@us, ?off=1; no arguments: the state",
                                    Endpoint);
        Core::DebugServer::Register("/test_layout",
                                    "K1 / K6 thread layout test: ?render=mask&backend=mask&engine=mask&havok=mask&other=mask (logical CPU bits), ?prio_<group>=-2..2 (thread priority), ?off=1; no arguments: the state",
                                    LayoutEndpoint);
        Core::DebugServer::Register("/cull_list", "the objects of the last /test_delay?cull_list=1: pass (0 camera, 1 lamp, 2 sun), what became of each, names upwards, box", [](const Core::DebugServer::Params&) -> nlohmann::json {
            const std::scoped_lock lock{cull_list_mutex};
            nlohmann::json rows = nlohmann::json::array();
            for (const auto& [k, row] : cull_list) rows.push_back(row);
            return rows;
        });
        Core::DebugServer::Register("/task_profile", "?seconds=8&hz=1000: samples every thread that runs engine task spans; per task the game-image addresses (spans file on)",
                                    TaskProfile);
        if (d_render.load() + d_resolver.load() + d_record.load() + d_gpu.load() + d_present.load() != 0 || !tasks_asked.empty()) {
            LOG_WARNING(Core, "TEST DELAY ON at start: render {} us, resolver {} us, record {} us, gpu {} us, present {} us, tasks '{}'", d_render.load(),
                        d_resolver.load(), d_record.load(), d_gpu.load(), d_present.load(), tasks_asked);
        }
    });
}

} // namespace

void BusyWaitUs(u64 us) {
    if (us == 0) {
        return;
    }
    const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(us);
    while (std::chrono::steady_clock::now() < until) {
    }
}

void AtFlip() {
    RegisterEndpoint();
    c_flips.fetch_add(1, std::memory_order_relaxed);
    if (const u64 us = d_render.load(std::memory_order_relaxed); us != 0) {
        BusyWaitUs(us);
        c_render.fetch_add(1, std::memory_order_relaxed);
    }
    if ((d_resolver.load(std::memory_order_relaxed) | d_record.load(std::memory_order_relaxed) | d_gpu.load(std::memory_order_relaxed)) != 0) {
        armed.store(true, std::memory_order_relaxed);
    }
}

void AtPrepare() {
    if (const u64 us = d_prepare.load(std::memory_order_relaxed); us != 0) [[unlikely]] {
        BusyWaitUs(us);
    }
}

void AtGraphicsSubmit() {
    if (!armed.exchange(false, std::memory_order_relaxed)) {
        return;
    }
    if (const u64 us = d_resolver.load(std::memory_order_relaxed); us != 0) {
        Stream::DeferPrepared(Stream::Work::Other,
                              [us] {
                                  BusyWaitUs(us);
                                  c_resolver.fetch_add(1, std::memory_order_relaxed);
                              },
                              [](vk::CommandBuffer) {});
    }
    const u64 record = d_record.load(std::memory_order_relaxed);
    const u64 gpu = d_gpu.load(std::memory_order_relaxed);
    if (record != 0 || gpu != 0) {
        Stream::Defer(Stream::Work::Other, [record, gpu](vk::CommandBuffer cmd) {
            if (record != 0) {
                BusyWaitUs(record);
                c_record.fetch_add(1, std::memory_order_relaxed);
            }
            if (gpu != 0) {
                RecordSpin(cmd, gpu);
            }
        });
    }
}

void AtPresent() {
    RegisterEndpoint();
    if (layout_on.load(std::memory_order_relaxed)) { // threads made since the layout was set get it too
        static u32 n = 0;
        if (++n % 120 == 0) {
            ApplyLayout();
        }
    }
    if (const u64 us = d_present.load(std::memory_order_relaxed); us != 0) {
        BusyWaitUs(us);
        c_present.fetch_add(1, std::memory_order_relaxed);
    }
}

void RegisterTask(u32 id, const char* name) {
    if (id >= MaxTaskIds || name == nullptr) {
        return;
    }
    const std::string_view nm{name};
    if (nm == "Task:PhysicsUpdatePhase0") id_phys_update.store(id);
    if (nm == "Task:PhysicsEndPhase0") id_phys_end.store(id);
    if (nm == "RenderDev_BeginRecording") id_begin_rec.store(id);
    std::scoped_lock lock{task_names_mutex};
    task_names[id] = name;
    if (!tasks_asked.empty()) {
        ApplyTaskList(tasks_asked);
    }
}

bool SkipDispatch(u64 groups, bool indirect, u64 hash) {
    const u64 below = skip_below.load(std::memory_order_relaxed);
    if (below == 0 || indirect || groups >= below) {
        return false;
    }
    {
        std::scoped_lock lock{skip_keep_mutex};
        if (std::find(skip_keep.begin(), skip_keep.end(), hash) != skip_keep.end()) {
            return false;
        }
    }
    c_skipped_dispatches.fetch_add(1, std::memory_order_relaxed);
    return true;
}

bool SchedAll() {
    return sched_all.load(std::memory_order_relaxed);
}

void NoteTick() {
    c_ticks.fetch_add(1, std::memory_order_relaxed);
}
void NoteImage() {
    c_images.fetch_add(1, std::memory_order_relaxed);
}
void NoteQueryGen() {
    c_query_gens.fetch_add(1, std::memory_order_relaxed);
}

u32 TwinImageNow() {
    return ImageHere();
}

void TwinImageThread(bool on, u32 image) {
    t_twin_override = on, t_twin_image = image;
}

bool TwinCensusOn() {
    return twin_census.load(std::memory_order_relaxed);
}

void TwinImage(u32 image) {
    if (image == 0 && twin_census.load(std::memory_order_relaxed)) {
        std::scoped_lock lock{twin_mutex};
        twin_first.clear();
        twin_hashes.clear();
        ++twin_tick;
    }
    twin_image.store(image, std::memory_order_release);
}

void TwinPass(u64 dsv, u64 rtv0) {
    t_twin_dsv = dsv, t_twin_rtv0 = rtv0;
    const u32 image = ImageHere();
    if (image > 1) {
        return;
    }
    std::scoped_lock lock{twin_mutex};
    TwinPassStats& ps = twin_passes[(dsv * 0x9e3779b97f4a7c15ull) ^ rtv0];
    ps.dsv = dsv, ps.rtv0 = rtv0;
    ps.draws[image]++;
}

namespace {
u64 HashRange(u64 address, u64 size) {
    u64 h = 0xcbf29ce484222325ull;
    const u8* p = reinterpret_cast<const u8*>(address);
    if (size > 8192) { // sampled: 64 blocks of 64 bytes spread over the range (a census, not a proof for large buffers)
        const u64 step = (size - 64) / 63;
        for (u64 b = 0; b < 64; ++b) {
            for (u64 k = 0; k < 64; k += 8) {
                u64 w;
                std::memcpy(&w, p + b * step + k, 8);
                h = (h ^ w) * 0x100000001b3ull;
            }
        }
        return h;
    }
    const u64 n = size;
    u64 k = 0;
    for (; k + 8 <= n; k += 8) {
        u64 w;
        std::memcpy(&w, p + k, 8);
        h = (h ^ w) * 0x100000001b3ull;
    }
    for (; k < n; ++k) {
        h = (h ^ p[k]) * 0x100000001b3ull;
    }
    return h;
}

XManifest* XFind(u64 gen) {
    for (XManifest& m : x_manifests) {
        if (m.gen == gen) {
            return &m;
        }
    }
    return nullptr;
}

/// Under x_mutex: hash N's ranges again (N+1 is published and N's capture sealed).
void XProbe(XManifest& m) {
    if (m.probed) {
        return;
    }
    m.probed = true;
    const auto t0 = std::chrono::steady_clock::now();
    for (const auto& [key, r] : m.reads) {
        const u32 site = static_cast<u32>(r[0]);
        c_x_probed[site].fetch_add(1, std::memory_order_relaxed);
        XTagStats& ts = x_tags[r[4]];
        ++ts.ranges, ts.sites |= 1ull << site;
        if (HashRange(r[1], r[2]) == r[3]) {
            c_x_same[site].fetch_add(1, std::memory_order_relaxed);
        } else {
            ++ts.changed, ts.bytes += r[2];
            c_x_changed[site].fetch_add(1, std::memory_order_relaxed);
            c_x_bytes_changed[site].fetch_add(r[2], std::memory_order_relaxed);
        }
    }
    c_x_ticks_probed.fetch_add(1, std::memory_order_relaxed);
    c_x_late.fetch_add(m.late, std::memory_order_relaxed);
    c_x_intra.fetch_add(m.intra, std::memory_order_relaxed);
    m.reads.clear();
    c_x_probe_ns.fetch_add(static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count()),
                           std::memory_order_relaxed);
}

void XRecord(u32 site, u64 address, u64 size) {
    const u64 gen = XtickGenNow();
    if (gen == 0) {
        c_x_outside.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const u64 h = HashRange(address, size);
    const u64 key = (address * 0x9e3779b97f4a7c15ull) ^ (size << 40) ^ (u64{site} << 60);
    std::scoped_lock lock{x_mutex};
    XManifest* m = XFind(gen);
    if (m == nullptr || m->probed) {
        c_x_dropped.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (m->sealed) {
        ++m->late;
        return;
    }
    const bool scene = t_x_scene >= 0 ? t_x_scene == 1 : x_in_scene.load(std::memory_order_relaxed);
    auto [it, fresh] = m->reads.try_emplace(key, std::array<u64, 5>{site, address, size, h, t_x_tag | (scene ? 1ull << 63 : 0)});
    if (!fresh && it->second[3] != h) {
        ++m->intra; // the same range read twice within N's capture with different bytes
    }
}
} // namespace

void XtickPublished(u64 fd) {
    if (!xtick_on.load(std::memory_order_relaxed) && !own_on.load(std::memory_order_relaxed)) {
        return;
    }
    std::scoped_lock lock{x_mutex};
    const u64 gen = ++x_gen_counter;
    const u32 side = x_fd[0] == fd ? 0 : x_fd[1] == fd ? 1 : (x_fd_gen[0] <= x_fd_gen[1] ? 0 : 1);
    x_fd[side] = fd, x_fd_gen[side] = gen;
    x_published = gen;
}

void XtickBegin(u64 fd) {
    if (!xtick_on.load(std::memory_order_relaxed) && !own_on.load(std::memory_order_relaxed)) {
        x_cur_gen.store(0, std::memory_order_relaxed);
        return;
    }
    std::scoped_lock lock{x_mutex};
    const u64 gen = x_fd[0] == fd && fd != 0 ? x_fd_gen[0] : x_fd[1] == fd && fd != 0 ? x_fd_gen[1] : 0;
    if (gen == 0) {
        c_x_no_gen.fetch_add(1, std::memory_order_relaxed);
        x_cur_gen.store(0, std::memory_order_release);
        return;
    }
    // a decoupled image of an older generation would render now, while this one is captured: probe every older, unprobed one
    for (XManifest& m : x_manifests) {
        if (m.gen + 1 < gen && !m.probed) { // N is probed when N+2 starts: N's pass workers (which outlive N's frame) are done by then
            m.sealed = true;
            if (x_published > m.gen + 1) {
                c_x_probe_after_two.fetch_add(1, std::memory_order_relaxed);
            }
            XProbe(m);
        }
    }
    if (XFind(gen) == nullptr) {
        while (x_manifests.size() >= 6) {
            x_manifests.pop_front();
        }
        x_manifests.emplace_back();
        x_manifests.back().gen = gen;
    }
    x_cur_gen.store(gen, std::memory_order_release);
}

void XtickEnd() {
    // the generation stays current on the render thread until the next frame's XtickBegin (the frame's work after RenderScene is its own)
}

u64 XtickGenNow() {
    return t_x_override ? t_x_gen : x_cur_gen.load(std::memory_order_acquire);
}

void XtickScene(bool in_scene) {
    x_in_scene.store(in_scene, std::memory_order_relaxed);
}

std::string XShotPath(bool extra) {
    std::atomic<u32>& left = extra ? xshots_extra : xshots_real;
    u32 n = left.load(std::memory_order_relaxed);
    while (n != 0 && !left.compare_exchange_weak(n, n - 1)) {
    }
    if (n == 0) {
        return {};
    }
    const u32 k = xshots_total.load() - n;
    return (Common::FS::GetUserPath(Common::FS::PathType::ScreenshotsDir) / (std::string(extra ? "xshot_extra_" : "xshot_real_") + std::to_string(k) + ".png")).string();
}

u32 GChunks() {
    return gchunks.load(std::memory_order_relaxed);
}

bool GSplit() {
    return gsplit.load(std::memory_order_relaxed);
}

bool ReleaseHold() {
    return release_hold.load(std::memory_order_relaxed);
}
bool FreezeSim() {
    return freeze_sim.load(std::memory_order_relaxed);
}
bool SegBarrierOff() {
    return seg_barrier_off.load(std::memory_order_relaxed);
}
u32 SegCap() {
    return seg_cap.load(std::memory_order_relaxed);
}
u32 RecordAhead() {
    return record_ahead.load(std::memory_order_relaxed);
}
bool FlipInTurn() {
    return flip_in_turn.load(std::memory_order_relaxed);
}
bool NarrowBarriers() {
    return narrow_barriers.load(std::memory_order_relaxed);
}
u32 AsyncLane() {
    return async_lane.load(std::memory_order_relaxed);
}
bool LaneFirst() {
    return lane_first.load(std::memory_order_relaxed);
}
bool QueryLane() {
    return query_lane.load(std::memory_order_relaxed);
}
u32 ReleaseCut() {
    return release_cut.load(std::memory_order_relaxed);
}
bool BatchSubmit() {
    return batch_submit.load(std::memory_order_relaxed);
}
bool NoSignalCut() {
    return no_signal_cut.load(std::memory_order_relaxed);
}
bool FurEarly() {
    return fur_early.load(std::memory_order_relaxed);
}
bool Prerecord() {
    return prerecord.load(std::memory_order_relaxed);
}
bool AheadPastHold() {
    return ahead_past_hold.load(std::memory_order_relaxed);
}
bool SpliceAhead() {
    return splice_ahead.load(std::memory_order_relaxed);
}

bool GSkip() {
    return gskip.load(std::memory_order_relaxed);
}
bool CutAfterPass() {
    return cut_after_pass.load(std::memory_order_relaxed);
}

bool GbufHalf() {
    return gbuf_half.load(std::memory_order_relaxed);
}

u32 ExtraObjects() {
    return extra_objects.load(std::memory_order_relaxed);
}

u32 ExtraStill() {
    return extra_still.load(std::memory_order_relaxed);
}

u32 ExtraS10() {
    return extra_s10.load(std::memory_order_relaxed);
}

u32 ExtraFrames() {
    return extra_frames.load(std::memory_order_relaxed);
}

bool JobTimesOn() {
    return job_times_on.load(std::memory_order_relaxed);
}
void NoteLightFill(u64 ns) {
    c_light_fills.fetch_add(1, std::memory_order_relaxed);
    c_light_fill_ns.fetch_add(ns, std::memory_order_relaxed);
}
bool WideCull2() {
    return wide_cull2_on.load(std::memory_order_relaxed);
}
u32 Fewer() {
    return fewer_copies.load(std::memory_order_relaxed);
}
bool M4Facing() {
    return m4_facing_on.load(std::memory_order_relaxed);
}
bool M4Ao() {
    return m4_ao_on.load(std::memory_order_relaxed);
}
bool M4Fog() {
    return m4_fog_on.load(std::memory_order_relaxed);
}

bool OwnCensusOn() {
    return own_on.load(std::memory_order_relaxed);
}

u64 OwnJobTag() {
    const bool scene = t_x_scene >= 0 ? t_x_scene == 1 : x_in_scene.load(std::memory_order_relaxed);
    return XtickGenNow() | (scene ? 1ull << 63 : 0);
}

u64 OwnJobProgram() {
    return t_x_tag;
}

void OwnUse(u64 handle, u64 begin, u64 end, bool write, u64 tag, u64 program) {
    if (handle == 0) {
        return;
    }
    c_own_uses.fetch_add(1, std::memory_order_relaxed);
    const u64 gen = tag & ~(1ull << 63);
    const bool scene = (tag >> 63) != 0;
    if (gen == 0) {
        c_own_untagged.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const bool whole = begin == 0 && end == ~0ull;
    std::scoped_lock lock{own_mutex};
    u64 first = own_first_gen.load(std::memory_order_relaxed);
    if (first == 0 || gen < first) {
        own_first_gen.store(gen, std::memory_order_relaxed);
    }
    if (gen > own_last_gen.load(std::memory_order_relaxed)) {
        own_last_gen.store(gen, std::memory_order_relaxed);
    }
    OwnHandle& o = own_handles[handle];
    o.whole |= whole;
    if (!scene) {
        if (!write) {
            return;
        }
        if (o.write_gen != gen) {
            o.write_gen = gen, o.ranges.clear(), o.gen_written = 0;
        }
        o.writer_program = program;
        const u64 bytes = whole ? 0 : end - begin;
        o.gen_written += bytes;
        c_own_tick_written.fetch_add(bytes, std::memory_order_relaxed);
        if (o.ranges.size() < 256) {
            o.ranges.push_back({begin, end});
        } else {
            o.ranges[0] = {std::min(o.ranges[0].first, begin), std::max(o.ranges[0].second, end)};
        }
        return;
    }
    if (write) {
        ++o.scene_writes;
        return;
    }
    ++o.scene_reads;
    if (o.write_gen == 0) {
        return;
    }
    u64 overlap = 0;
    bool hit = false;
    for (const auto& [b, e] : o.ranges) {
        const u64 lo = std::max(b, begin), hi = std::min(e, end);
        if (lo < hi || (whole && (b != e))) {
            hit = true;
            overlap += whole ? 0 : hi - lo;
        }
    }
    if (!hit) {
        return;
    }
    ++o.overlap_reads;
    o.overlap_bytes += overlap;
    o.reader_program = program;
    (gen == o.write_gen ? o.same_gen : o.older_gen)++;
    if (o.versioned_for != o.write_gen) { // what a copy per tick would move: each tick-write of this resource that an image reads, once
        o.versioned_for = o.write_gen;
        o.versioned_bytes += o.gen_written;
        c_own_versioned.fetch_add(o.gen_written, std::memory_order_relaxed);
        if (o.whole) {
            c_own_whole_versions.fetch_add(1, std::memory_order_relaxed);
        }
    }
}

void XCensusKind(int kind) {
    xcensus_kind.store(kind, std::memory_order_relaxed);
    if (kind >= 0 && xcensus_on.load(std::memory_order_relaxed)) {
        xcensus_images[kind].fetch_add(1, std::memory_order_relaxed);
    }
}

void XCensusNote(u64 key) {
    if (xcensus_on.load(std::memory_order_relaxed)) [[unlikely]] {
        if (const int kind = xcensus_kind.load(std::memory_order_relaxed); kind >= 0) {
            std::scoped_lock lock{xcensus_mutex};
            xcensus_counts[key][kind]++;
        }
    }
}

void XtickTag(u64 tag) {
    t_x_tag = tag;
    if (xcensus_on.load(std::memory_order_relaxed)) [[unlikely]] {
        if (const int kind = xcensus_kind.load(std::memory_order_relaxed); kind >= 0) {
            std::scoped_lock lock{xcensus_mutex};
            xcensus_counts[tag][kind]++;
        }
    }
}

void XtickThread(bool on, u64 gen) {
    t_x_override = on, t_x_gen = gen;
    t_x_scene = on ? 1 : -1; // pass workers run RenderScene's passes
}

void TwinRead(u32 site, u64 address, u64 size) {
    if (site < TwinSites && address != 0 && size != 0 && xtick_on.load(std::memory_order_relaxed)) {
        XRecord(site, address, size);
    }
    if (!twin_census.load(std::memory_order_relaxed) || address == 0 || size == 0 || site >= TwinSites) {
        return;
    }
    const u32 image = ImageHere();
    if (image > 1) {
        return;
    }
    u64 h = 0xcbf29ce484222325ull;
    const u8* p = reinterpret_cast<const u8*>(address);
    const u64 n = std::min<u64>(size, 65536);
    u64 k = 0;
    for (; k + 8 <= n; k += 8) {
        u64 w;
        std::memcpy(&w, p + k, 8);
        h = (h ^ w) * 0x100000001b3ull;
    }
    for (; k < n; ++k) {
        h = (h ^ p[k]) * 0x100000001b3ull;
    }
    const u64 key = (address * 0x9e3779b97f4a7c15ull) ^ (size << 40) ^ (u64{site} << 60);
    std::scoped_lock lock{twin_mutex};
    TwinPassStats& ps = twin_passes[(t_twin_dsv * 0x9e3779b97f4a7c15ull) ^ t_twin_rtv0];
    ps.dsv = t_twin_dsv, ps.rtv0 = t_twin_rtv0;
    ps.reads[image]++;
    if (ps.last_tick[image] != twin_tick) {
        ps.last_tick[image] = twin_tick, ps.ticks[image]++;
    }
    if (image == 0) {
        twin_first[key] = h;
        twin_hashes.insert(h ^ (u64{site} << 60));
        c_tw_first[site].fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const auto it = twin_first.find(key);
    if (it == twin_first.end()) {
        c_tw_missing[site].fetch_add(1, std::memory_order_relaxed);
        ps.missing++;
        if (twin_hashes.contains(h ^ (u64{site} << 60))) {
            ps.moved++;
            c_tw_moved[site].fetch_add(1, std::memory_order_relaxed); // same bytes at another address (ring slot per image)
        }
    } else if (it->second == h) {
        c_tw_same[site].fetch_add(1, std::memory_order_relaxed);
        ps.same++;
    } else {
        c_tw_differ[site].fetch_add(1, std::memory_order_relaxed);
        c_tw_bytes_differ[site].fetch_add(n, std::memory_order_relaxed);
    }
}

bool PublishIds() {
    return publish_ids.load(std::memory_order_relaxed);
}

bool Twin() {
    return twin_on.load(std::memory_order_relaxed);
}

void NoteTwin() {
    c_twins.fetch_add(1, std::memory_order_relaxed);
}

bool DropDepsOn() {
    return drop_count.load(std::memory_order_acquire) != 0;
}

bool DropDep(u64 task_vtable, u64 input_vtable) {
    const u32 n = drop_count.load(std::memory_order_acquire);
    for (u32 i = 0; i < n; ++i) {
        if (drop_deps[2 * i].load(std::memory_order_relaxed) == task_vtable && drop_deps[2 * i + 1].load(std::memory_order_relaxed) == input_vtable) {
            c_drop_used[i].fetch_add(1, std::memory_order_relaxed);
            return true;
        }
    }
    return false;
}

void NoteSchedPoll(u32 moved) {
    c_sched_polls.fetch_add(1, std::memory_order_relaxed);
    c_sched_moved.fetch_add(moved, std::memory_order_relaxed);
    if (moved > 1) {
        c_sched_multi.fetch_add(1, std::memory_order_relaxed);
    }
    if (moved == 0) {
        c_sched_idle.fetch_add(1, std::memory_order_relaxed);
    }
}

bool NoCsWaw() {
    return no_cs_waw.load(std::memory_order_relaxed);
}

bool NoCapture() {
    return no_capture.load(std::memory_order_relaxed);
}
bool ExtraBeforeFlip() {
    return extra_before.load(std::memory_order_relaxed);
}
bool ExtraOwn() {
    return extra_own.load(std::memory_order_relaxed);
}
bool ExtraAlways() {
    return extra_always.load(std::memory_order_relaxed);
}
bool SkinEarly() {
    return skin_early.load(std::memory_order_relaxed) != 0;
}

u32 RestBits() {
    return rest_bits.load(std::memory_order_relaxed);
}

bool NearBoyLamps(float place[3], float& radius) {
    return radius_lamps.load(std::memory_order_relaxed) && NearBoy(place, radius);
}
void BoyAt(float x, float y, float z) {
    render::leave_out::near.store(&NearBoyLamps, std::memory_order_relaxed);
    boy_x.store(x, std::memory_order_relaxed), boy_y.store(y, std::memory_order_relaxed), boy_z.store(z, std::memory_order_relaxed);
    boy_ns.store(std::chrono::steady_clock::now().time_since_epoch().count(), std::memory_order_release);
}
bool NearBoy(float place[3], float& radius) {
    radius = radius_m.load(std::memory_order_relaxed);
    if (!(radius > 0.0f)) return false;
    const s64 at = boy_ns.load(std::memory_order_acquire);
    if (at == 0 || std::chrono::steady_clock::now().time_since_epoch().count() - at > 1'000'000'000) return false;
    place[0] = boy_x.load(std::memory_order_relaxed), place[1] = boy_y.load(std::memory_order_relaxed), place[2] = boy_z.load(std::memory_order_relaxed);
    return true;
}
namespace {
/// Our own memory, read so that a bad address is an answer and not a fault
template <class T> bool Peek(u64 at, T& to) {
    iovec here{&to, sizeof(T)}, there{reinterpret_cast<void*>(at), sizeof(T)};
    return at > 0x10000 && process_vm_readv(getpid(), &here, 1, &there, 1, 0) == static_cast<ssize_t>(sizeof(T));
}
/// An engine object's name: id at + 0xc, text at [table 0x02716230 + 32 * id]
std::string NameOf(u64 object) {
    u32 id = 0;
    u64 text = 0;
    std::array<char, 96> t{};
    if (!Peek(object + 0xc, id) || id == 0 || id > 4'000'000) return {};
    if (!Peek(Core::NativeGuest::Global(0x02716230) + 32ull * id, text)) return {};
    for (std::size_t i = 0; i + 1 < t.size(); ++i) {
        if (!Peek(text + i, t[i]) || t[i] == 0) break;
        if (t[i] < 0x20 || t[i] > 0x7e) return {};
    }
    return t.data();
}
std::vector<std::string> NamesUp(u64 object) {
    std::vector<std::string> names;
    for (u32 i = 0; i < 12 && object != 0; ++i) {
        names.push_back(NameOf(object));
        if (names.back() == "_world" || !Peek(object + 0x38, object)) break;
    }
    return names;
}
} // namespace
bool HiddenByName(u64 component) {
    if (!hide_on.load(std::memory_order_relaxed) || component == 0) return false;
    {
        const std::shared_lock lock{hide_mutex};
        if (const auto it = hide_known.find(component); it != hide_known.end()) return it->second;
    }
    const std::unique_lock lock{hide_mutex};
    bool hidden = false;
    const std::vector<std::string> names = NamesUp(component);
    for (std::size_t from = 0; from < hide_word.size();) { // (words between commas: any of them)
        const std::size_t to = std::min(hide_word.find(',', from), hide_word.size());
        const std::string word = hide_word.substr(from, to - from);
        for (const std::string& n : names) hidden = hidden || (!word.empty() && Lower(n).find(word) != std::string::npos);
        from = to + 1;
    }
    return hide_known[component] = hidden;
}
bool CullListOn() {
    const s64 until = cull_list_until.load(std::memory_order_relaxed);
    return until != 0 && std::chrono::steady_clock::now().time_since_epoch().count() < until;
}
void CullListAdd(u32 pass, u32 layer, u64 view, u64 object, u64 component, CullWhy why) {
    const std::scoped_lock lock{cull_list_mutex};
    if (cull_list.contains({pass, view, object})) return;
    std::array<float, 8> box{};
    std::array<u32, 2> state{};
    u64 group = 0;
    const bool has_box = Peek(component + 0x170, box);
    (void)Peek(object + 0x30, state), (void)Peek(object + 0xa0, group);
    nlohmann::json row{{"pass", pass}, {"layer", layer}, {"view", view}, {"object", object}, {"why", static_cast<u32>(why)}, {"skinned", state[1] == 1}, {"group", group != 0}, {"names", NamesUp(component)}};
    if (has_box && std::all_of(box.begin(), box.end(), [](float f) { return std::isfinite(f); })) row["box"] = {box[0], box[1], box[2], box[4], box[5], box[6]};
    cull_list.emplace(std::tuple{pass, view, object}, std::move(row));
}
void CountRadius(u32 pass, bool left_out) {
    (left_out ? c_radius_out : c_radius_in)[std::min(pass, 3u)].fetch_add(1, std::memory_order_relaxed);
}
u32 TriangleRuns() {
    return triangle_runs.load(std::memory_order_relaxed);
}

u32 SkipShadows() {
    return skip_shadows.load(std::memory_order_relaxed);
}

void AtTaskStart(u32 id) {
    if (task_profiling.load(std::memory_order_relaxed)) {
        SlotPush(id);
    }
    if (id == id_phys_update.load(std::memory_order_relaxed)) {
        phys_active.store(true, std::memory_order_release);
        return;
    }
    const u64 offset = k7_offset_us.load(std::memory_order_relaxed);
    if (id != id_begin_rec.load(std::memory_order_relaxed) || (!k7_on.load(std::memory_order_relaxed) && offset == 0)) {
        return;
    }
    static thread_local int is_render = -1; // RenderDev_BeginRecording also runs on a worker for the query pass: only the render thread waits
    if (is_render < 0) {
        is_render = 0;
#ifdef _WIN32
        PWSTR desc = nullptr;
        if (SUCCEEDED(GetThreadDescription(GetCurrentThread(), &desc)) && desc != nullptr) {
            is_render = std::wstring_view{desc} == L"ps4render" ? 1 : 0;
            LocalFree(desc);
        }
#endif
    }
    if (is_render != 1) {
        return;
    }
    if (offset != 0) { // K7b: a fixed later start; the core is given away while waiting
        const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(offset);
        while (std::chrono::steady_clock::now() < until) {
            std::this_thread::yield();
        }
        c_k7_offsets.fetch_add(1, std::memory_order_relaxed);
        if (!k7_on.load(std::memory_order_relaxed)) {
            return;
        }
    }
    c_k7_gates.fetch_add(1, std::memory_order_relaxed);
    if (!phys_active.load(std::memory_order_acquire)) {
        return;
    }
    const auto t0 = std::chrono::steady_clock::now();
    const auto cap = t0 + std::chrono::microseconds(k7_cap_us.load(std::memory_order_relaxed));
    bool capped = false;
    while (phys_active.load(std::memory_order_acquire)) {
        if (std::chrono::steady_clock::now() >= cap) {
            capped = true;
            break;
        }
        _mm_pause();
    }
    c_k7_waits.fetch_add(1, std::memory_order_relaxed);
    c_k7_wait_us.fetch_add(static_cast<u64>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count()),
                           std::memory_order_relaxed);
    if (capped) {
        c_k7_capped.fetch_add(1, std::memory_order_relaxed);
    }
}

void AtTaskEnd(u32 id) {
    if (task_profiling.load(std::memory_order_relaxed)) {
        SlotPop();
    }
    if (id == id_phys_end.load(std::memory_order_relaxed)) {
        phys_active.store(false, std::memory_order_release);
    }
    if (id < MaxTaskIds) {
        if (const u32 us = task_us[id].load(std::memory_order_relaxed); us != 0) {
            BusyWaitUs(us);
            task_runs[id].fetch_add(1, std::memory_order_relaxed);
        }
    }
}

} // namespace Core::TestDelay

extern "C" void tlggpu_set_sema_reject(volatile u64* ctl) {
    Core::TestDelay::sema_reject_ctl = ctl;
}
extern "C" void tlggpu_set_sema_test(void (*meters)(u64* out, int n), volatile u64* spin_cycles) {
    Core::TestDelay::sema_meters_fn = meters;
    Core::TestDelay::sema_spin_cycles = spin_cycles;
}
