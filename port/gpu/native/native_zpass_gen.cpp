// SPDX-License-Identifier: GPL-2.0-or-later
// N6.3i: the cascade generator, see native_zpass_gen.h and documents/tlg/n6-pass-generator-design.md.
//
// N6.4 adds the instance group batches (views 0, 1, 2): FUN_01ee4e50 (the binding of the group and the upload of its data) is the engine's own function, called by the generator and
// announced to the update list by its hook; the draws are DrawIndexedIndirect through the draw hook; the clear after the batch is plain stores.
// What the engine's loop does for a pass without special batch entries (RenderDev_DrawZPass, ghidra 0x01c74a00), as native code:
//   prologue   ctx + 0x4480 = 4 (dirty bit ctx + 0x447c |= 1 when it changed), ctx + 0x68 = 0
//   per batch  ctx + 0x580, the index buffer view (ctx + 0x58, + 0x60 = 0x39), FUN_01c932d0 (ctx + 0x288 / 0x308 and the table at ctx + 0x6c0)
//   per prim   the material render object into the context (FUN_01c92b60, and its early copy of the resource slot), the resource set (FUN_01c92f30, the engine's own function, for the
//              materials that have one), the variant's shader pair with the engine's reference counting, the raster state object, the draw through the draw hook, the counters
//   epilogue   ctx + 0x980 = 0, ctx + 0x46c8 = the default raster state object
// The variant of a primitive (the engine searches its cache with a key built from the material, the mesh and the pass flags and stores the result behind the primitive record) is a
// function of fields of the snapshot (audit N6.3b, f). The generator learns key -> variant object from the passes the engine's loop runs (the first use of every key, the verify passes) and
// declines a pass that has a key it has not learned or that two variants answered for. Nothing the loop does is guessed: a pass the generator does not model is run by the loop.

#include "slot_replay.h"
#include "binding_trial.h"
#include <algorithm>
#include <optional>
#include <future>
#include <array>
#include <bit>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif
#include "wetness/live.h"
#include "native/native_shadow_census.h"
#include "native/shadow_live/capture.h"
#include "native/scene_replay/draw_tap.h"
#include "native/shadow_live/live.h"
#include "native/shadow_live/own.h"
#include "native/geometry_live/own.h"
#include "native/lighting_live/check.h"
#include "native/native_test_delay.h"
#include "native/native_linux.h" // Linux side of the Windows calls (empty on Windows)
#include <fmt/format.h>
#include <nlohmann/json.hpp>
#include "common/thread.h"
#include "common/logging/log.h"
#include "native/native_draw.h"
#include "shadow_live/serial.h"
#include "native/native_log.h"
#include "native/native_zpass_gen.h"
#include "native/shadow_live/packed_check.h"
#include "native/native_c8_view.h"
#include "native/native_c8_graph.h"
#include "native/native_c8_verify.h"
#include "native/native_vkb.h" // r3p11: QueueScope (the AO downstream check)
#include "native/native_job_gen.h"
#include "native/native_render_frame.h"
#include "native/native_pass_loops.h"
#include "native/native_scene_prepare.h"
#include "native/native_physics.h"
#include "native/native_physics_delay.h"
#include "native/native_physics_trico.h"
#include "native/native_render_scene.h"
#include "native/native_frame_start.h"
#include "native/native_begin_recording.h"
#include "native/native_post_effects.h"
#include "native/native_readbacks.h"
#include "native/native_animation.h"
#include "native/native_scripts.h"
#include "native/native_ai.h"
#include "native/native_frame.h"
#include "native/native_scene_prep.h"
#include "native/native_memory.h"
#include "native/native_loading.h"
#include "native/native_sound.h"
#include "native/native_world.h"
#include "native/native_site_gen.h"
#include "native/native_c8.h"
#include "native/native_guest.h"
#include "native/native_special_table.h"
#include "native/native_debug_server.h"
#include "native/native_vkb_aa.h"
#include "native/native_vkb_compute.h"
#include "native/native_vkb_graphics.h"
#include "native/native_vkb_objects.h"
#include "native/native_vkb_stream.h"
#include "native/native_m5_snapshots.h"
#include "native/frame_passes/particle_live.h"
#include "native/frame_passes/particle_trial.h"
#include "native/frame_passes/skin.h"
#include "native/frame_passes/fullscreen.h"
#include "native/frame_passes/particle_scene.h"
#include "native/frame_passes/particle_rows.h"
#include "native/shadps4/video_core/renderer_vulkan/vk_instance.h"
#include "native/vkb_core/vkb_device.h"
#include "render_gpu/timer.h"
#include "native/shadps4/core/guest_heap.h"
#include <chrono>
#include <condition_variable>
#include <deque>
#include <memory>

namespace Core::NativeZPassGen {
/// note 57: under the engine-to-Vulkan backend (TLG_VKB=1) the generators are off by default: the engine's own pass loops call the API, and our backend takes the
/// calls. Each switch's own =1 / =0 still wins.
inline bool GeneratorsDefaultOn() {
    static const bool on = [] {
        const char* vkb = std::getenv("TLG_VKB");
        return !(vkb != nullptr && vkb[0] == '1');
    }();
    return on;
}

namespace {

constexpr u64 ZPassBegin = 0x01c74a00, ZPassEnd = 0x01c76710; // DrawZPass and the next function (DrawGBufferPrimitives)
constexpr u64 GlobalDefaultKind = 0x069ae968;                 // DAT_069ae968: the material kind of the engine's default material
constexpr u64 GlobalContext = 0x069a1b40;                     // DAT_069a1b40: the render context object (its +0x38 holder has the default objects)
constexpr u64 FunctionBindResources = 0x01c92f30;             // FUN_01c92f30(renderDev + 0x2910, ctx, material, special)
constexpr size_t CtxBytes = 0x14000;
constexpr u32 DecalStageBytes = 0x1f0; // A7: the decal loop's constant block (renderDev + 0x3990 .. 0x3b80)
constexpr u32 OrMask = 0x80000000u; // arena entry size flag: the entry is an OR of bits (dirty bytes), compared as "these bits are set"

template <class T>
T R(u64 address) {
    Core::C8::View::NoteGuestRead(address, "zpg_R"); // C8 rev3: counted only inside a NoGuestReadScope (the spot view's builder and recorder)
    T value;
    std::memcpy(&value, reinterpret_cast<const void*>(address), sizeof(T));
    return value;
}
template <class T>
void W(u64 address, T value) {
    std::memcpy(reinterpret_cast<void*>(address), &value, sizeof(T));
}
u64 Global(u64 ghidra_address) {
    return NativeDraw::ImageBase() + (ghidra_address - 0x1000000);
}

/// Cost census of what the generators call (`TLG_GEN_CENSUS=1`, /zpassgen key `engine_call_census`): calls and wall time of every engine function the generators still call, and of the
/// parts of the generator itself, per call kind. The time of a call includes everything it calls.
enum class CallId : u32 {
    ResourceSet,       // FUN_01c92f30
    GroupBind,         // FUN_01ee4e50
    ForwardPrologue,   // FUN_01c710f0
    FindVariant,       // FUN_01c822c0
    HandleLookup,      // FUN_01c59060 (the G-buffer prologue's)
    SpecialToken,      // the special entry's virtual +0x48
    HandleFree,        // FUN_01e45a60
    DrawIssue,         // the draw hook (tag, the engine's draw function)
    MaterialBlock,     // FUN_01c92b60 as plain stores (with the reader lock)
    ShaderPair,        // SetShader x2
    PassDepth,         // a whole generated depth pass
    PassGBuffer,       // a whole generated G-buffer pass
    PassForward,       // a whole generated forward pass
    ScanDepth,
    ScanGBuffer,
    ScanForward,
    PassDecal,
    ScanDecal,
    DecalUpdate, // the decal loop's UpdateSubresource (context virtual + 0xd0)
    PassSkin,
    ScanSkin,
    SkinUpdate,
    PassWet,
    ScanWet,
    WetUpdate,
    PassInst,
    ScanInst,
    Count
};
constexpr const char* CallNames[static_cast<u32>(CallId::Count)] = {"FUN_01c92f30 resource set", "FUN_01ee4e50 instance group bind", "FUN_01c710f0 forward prologue", "FUN_01c822c0 variant find", "FUN_01c59060 handle lookup (G-buffer prologue)",
                                                                      "special entry virtual +0x48", "FUN_01e45a60 handle free", "draw issue (hook, tag, engine draw)", "FUN_01c92b60 material block (plain stores)",
                                                                      "shader pair (2 x SetShader)", "generated depth pass (whole)", "generated G-buffer pass (whole)", "generated forward pass (whole)", "scan, depth", "scan, G-buffer", "scan, forward", "generated decal pass (whole)", "scan, decal", "decal constant buffer update (UpdateSubresource)", "generated skinning loop (whole)", "scan, skinning", "skinning constant buffer update (UpdateSubresource)", "generated wet loop (whole)", "scan, wet", "wet constant buffer update (UpdateSubresource)", "generated instancing loop (whole)", "scan, instancing"};
struct CallCensus {
    std::atomic<u64> calls{0}, ticks{0};
};
bool CensusOn() {
    static const bool on = [] {
        const char* e = std::getenv("TLG_GEN_CENSUS");
        return e != nullptr && *e != 0 && *e != '0';
    }();
    return on;
}
std::array<CallCensus, static_cast<u32>(CallId::Count)>& Census() {
    static std::array<CallCensus, static_cast<u32>(CallId::Count)> census;
    return census;
}
u64 Ticks() { // C8 probe P1: Linux too (native_linux.h: the steady clock in ns, frequency 10^9), was 0 on Linux
    LARGE_INTEGER value;
    QueryPerformanceCounter(&value);
    return static_cast<u64>(value.QuadPart);
}
template <class F>
auto Timed(CallId id, F&& body) {
    if (!CensusOn()) {
        return body();
    }
    const u64 t0 = Ticks();
    struct Done {
        CallId id;
        u64 t0;
        ~Done() {
            auto& c = Census()[static_cast<u32>(id)];
            c.calls.fetch_add(1, std::memory_order_relaxed);
            c.ticks.fetch_add(Ticks() - t0, std::memory_order_relaxed);
        }
    } done{id, t0};
    return body();
}

struct Config {
    bool on{false};
    std::array<bool, 16> views{};
};
/// Parallel scene passes (2026-11-21, default under TLG_VKB): the shadow cascades (views 1 and 2) and the G-buffer passes are walked and drawn on worker threads
/// (parallel-passes-research.md). The generators run only for the passes the workers take: alone (on the engine's thread) they are slower than the engine's loop
/// (102.7 vs 110.5 fps). TLG_VKB_PAR_ZPASS=0 / TLG_VKB_PAR_GBUFFER=0 give a pass back to the engine's loop; the TLG_*_GEN switches still win when set.
/// Engine ownership plan A5 (2026-11-28, engine-ownership-plan.md): under TLG_VKB our pass loops (forward, decals, skinning, wet, instancing, Z views 0 / 5 / 6 / 7) replace the
/// engine's loops by default; each TLG_*_GEN=0 gives its loop back, TLG_LEGACY_ENGINE_PASS_LOOPS=1 gives all of them back.
bool OwnPassLoopsOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_LEGACY_ENGINE_PASS_LOOPS"); return !(e != nullptr && e[0] == '1'); }();
    return on;
}
bool VkbBackendOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB"); return e != nullptr && e[0] == '1'; }();
    return on;
}
bool ParZpassSwitch() {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_PAR_ZPASS"); return e != nullptr ? e[0] == '1' : VkbBackendOn(); }();
    return on;
}
/// The G-buffer passes on the workers: default again under TLG_VKB since 2026-11-27 (off 2026-11-23..27 for tabnul issue 130, black floors and rooms: pieces the
/// engine's loop creates at first use were left out (PR 14: such a pass stays on the engine's thread, the learn request kept per pass list), and the heap mover's
/// copies landed behind the worker pass (98552398: into the oldest open placeholder)). TLG_VKB_PAR_GBUFFER=0 turns it off.
bool ParGbufferSwitch() {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_PAR_GBUFFER"); return e != nullptr ? e[0] == '1' : VkbBackendOn(); }();
    return on;
}
const Config& Cfg() {
    static const Config config = [] {
        Config c;
        const char* e = std::getenv("TLG_ZPASS_GEN");
        // under TLG_VKB: on for the cascade workers (views 1 and 2); without TLG_VKB: default on since 2026-10-27 (the owner's play test); TLG_ZPASS_GEN=0 turns it off
        c.on = e != nullptr ? *e != '0' : (GeneratorsDefaultOn() || ParZpassSwitch() || OwnPassLoopsOn());
        const char* v = std::getenv("TLG_ZPASS_GEN_VIEWS");
        std::string list = v != nullptr && *v != 0 ? v : (VkbBackendOn() && !OwnPassLoopsOn() ? "1,2" : "0,1,2,5,6,7"); // A5: all Z views ours
        std::replace(list.begin(), list.end(), '+', ','); // (R7: '+' also separates, for env lists that split at commas)
        size_t at = 0;
        while (at < list.size()) {
            const size_t comma = list.find(',', at);
            const std::string item = list.substr(at, comma == std::string::npos ? std::string::npos : comma - at);
            const int view = std::atoi(item.c_str());
            if (view >= 0 && view < 16) {
                c.views[view] = true;
            }
            if (comma == std::string::npos) {
                break;
            }
            at = comma + 1;
        }
        return c;
    }();
    return config;
}

/// Everything about one batch that does not change inside a pass.
struct BatchLevel {
    u64 batch{};
    u64 value_580{}, view_58{}, pass_object_288{};
    bool bvar54{false};
    u32 table_count{0};
    std::array<u64, 16> table_entry{}; // the table entry object each value comes from
    std::array<std::pair<u32, u64>, 16> table{}; // (index j, value for ctx + 0x6c0 + 8 j), ascending j; the engine's loop fills them downwards, the values do not depend on each other
    u32 first_step{0}, step_count{0};
    // instance group batches (N6.4)
    u64 special{0};         // batch + 0x48, the special entry (class 0x26dbfc8: the vertex modifier entry)
    bool special_modifier{false}; // special + 0x40 != 0
    bool visibility{false}; // pass kind 3 with desc + 0x1d clear and batch flag 0x8: the primitive is skipped when the visibility cache says culled
    bool group{false};
    bool only_580{false};   // the loop writes ctx + 0x580 and nothing else for this batch (its group has no instances or no object)
    u64 inner{0};           // the mesh render data's inner object (first argument of FUN_01ee4e50)
    u64 group_object{0};
    u64 indirect_buffer{0}; // the argument buffer object of the group (group object + 0x110)
    // what FUN_01ee4e50 writes into the context (the verify run applies these; the generator calls the function)
    u64 g70{0}, g78{0}, g340{0};
    u32 g170{0}, g174{0};
    bool g340_set{false};
    u32 table_dwords{0};
    std::array<u64, 64> gtable{};
    bool main_any{false}, worker_any{false}; // P1: the batch has steps the engine's thread makes / the worker makes
};

struct Step {
    u32 index{};    // the primitive's index in its batch (the indirect arguments are addressed with it)
    u64 record{};   // the primitive record (0x38 bytes)
    u64 material{};
    u64 key{};
    u64 variant{};  // the variant object learned for the key
    u32 flag{};     // material + 0xd4 & 1
    u8 lane{0};     // P1: 0 the engine's thread draws it, 1 the worker, 2 the worker draws it and the engine's thread sets its state (the pass's last primitive: the context's end state)
};

struct Plan {
    bool scanned{false};
    std::vector<const char*> reasons;
    u32 view_type{0}, kind{0};
    u64 render_device{0}, ctx{0};
    u32 flag14{0}, flag1c{0};
    s32 indirect_mode{0};
    u64 visibility_owner{0}; // desc + 0x28: the object whose +0x790 is the id the cache is keyed with
    std::vector<BatchLevel> batches;
    std::vector<Step> steps;
    u32 group_batches{0}, group_batches_skipped{0};
    std::vector<u8> culled; // P1: per step, the visibility cache's answer read on the engine's thread when the pass was handed over
    bool Ok() const { return scanned && reasons.empty(); }
    void Decline(const char* reason) {
        for (const char* r : reasons) {
            if (r == reason) {
                return;
            }
        }
        reasons.push_back(reason);
    }
};

struct TableEntry {
    u64 variant{0};
    bool ambiguous{false};
};

struct ViewStats {
    u64 passes{}, generated{}, generated_draws{}, generated_batches{}, eligible{};
    u64 loop_passes{}, verify_passes{}, verify_clean{}, verify_mismatched{}, verify_draws{};
    u64 not_scanned{};
    bool disabled{false};
    std::map<std::string, u64> declines;
    std::map<u32, u64> kinds; // passes by desc + 0x10
    u64 group_batches{}, group_batches_skipped{}, verify_raced{};
};

struct State {
    std::mutex mutex;
    std::map<u32, ViewStats> views;
    std::unordered_map<u64, TableEntry> table;
    std::vector<u64> cache_seen;
    u64 table_resets{0}, learned{0}, conflicts{0}, learn_not_in_cache{0}, learn_faults{0}, scan_faults{0};
    std::map<std::string, u64> mismatch_kinds;
    std::map<std::string, u64> special_classes;
    std::map<std::string, u64> raced_words; // verify: words where the live value differed from the shadow read but equals what the object holds when compared
    std::vector<std::string> samples;
};
State& S() {
    static State state;
    return state;
}

// ------------------------------------------------------------------------------------------------------------------------------- the target of the generator

/// B4: the instancing scene block (the holder's `+ 0x10`, 0x5b0 bytes copied from the scene) of the pass being verified, and its source: the verify run re-reads the scene when a word differs
thread_local u64 g_inst_scene_block{0}, g_inst_scene_source{0};

struct Mark {
    size_t arena_end;
    u32 kind;
    u64 count, first, a3;
    u64 vertex_shader, pixel_shader;
    // A3 (FUN_01c92f30 natively): what the resource set before this draw left in the device (the matrices block and the constant buffer it fills), for the verify run
    bool rs_valid{false};
    u32 rs_n{0}, rs_size{0};
    std::array<u8, 112> rs_bytes{};
    // A3 (FUN_01ee4e50 natively): the uploader buffer the group bind filled: the node's buffer and the staged data it was filled from
    u64 gb_buffer{0}, gb_src{0};
    u32 gb_n{0};
    // A7: the decal loop's constant block (renderDev + 0x3990) at this draw, index into Target::stages
    s32 stage{-1};
    // B3: the constant blocks (live address, bytes) the skinning loop updated buffers from before this dispatch
    std::vector<std::pair<u64, std::vector<u8>>> blocks;
    // B3: dword 3 of the block at flag_block is a flag computed from the float at flag_source, which the engine's main thread changes: the verify run re-reads it
    u64 flag_source{0}, flag_block{0};
    // B5: the block of a wet force dispatch (system + 0x130): its colour lanes (bytes 0x40 .. 0x4f) come from system + 0x254 .. 0x258, which the game's thread writes
    u64 color_block{0};
    // B5: the block of a wet time step (system + 0x80): its second dword is the frame time (context global + 0x19c), which the main thread updates
    u64 time_block{0}, time_source{0};
    // B5: which wet block this dispatch consumed and what it is made from (the verify run builds it again when it compares): 1 step (system + 0x1c8, the frame time), 2 intersect, 3 force
    u32 wet_kind{0};
    u64 wet_system{0}, wet_object{0}, wet_water{0}, wet_block{0}, wet_context_global{0};
    // the call site (ghidra return address) the generator gives the dispatch; the verify run compares it with the loop's own (0: not set)
    u64 site{0};
};

/// Where the generator writes: the live device context, or a private copy of it that logs every write (the verify run).
struct Target {
    std::vector<ShadowOwn::BoundVersion>* versions{};
    std::vector<ShadowOwn::MissingDraw>* missing{};
    bool trace_sections{};
    u32 probe_indices{49320};
    u64 trace_packed_seq{~u64{0}}; // only the matched check's reference worker
    bool live{true};
    bool worker{false}; // P1: the worker's run (a private copy of the context; lanes 1 and 2; no engine-visible side effects but its draws)
    bool split{false};  // P1: the engine's thread's run of a handed-over pass (lanes 0 and 2's state)
    u32 refused{0};     // P1: worker draws not drawn (fetch shader missing, a binding it cannot make)
    bool step_failed{false}; // P1b: the worker could not make this primitive's binding (the draw is left out)
    u8* ring{nullptr};       // P1b: the worker's block of the frame ring (taken by the engine's thread at the hand-over), for the matrices and instance data
    u64 arena_size{0}, arena_used{0}, arena_need{0};
    u8* rs_clone{nullptr};    // P1b: the worker's own copy of the resource set's constant buffer object (renamed per primitive, as the engine renames its own)
    u8* group_clone{nullptr}; // P1b: the same for the instance group's buffer
    u8* rs_stage{nullptr};    // P1b: the worker's copy of the block at renderDev + 0x3790 (the matrices go in, the whole block goes to the ring)
    u32 rs_fail{0}, group_fail{0}, unlearned{0};
    const std::unordered_map<u64, std::pair<u64, u64>>* moved_check{nullptr}; // P2 census: per batch, the constants' address and the vertex view's memory at the hand-over
    u32 moved_cb{0}, moved_vb{0}, moved_checked{0};
    u8* base{nullptr};
    std::vector<u8> arena; // shadow: entries [u32 offset][u32 size][bytes]
    std::vector<Mark> marks;
    u64 batch_owner{0};                          // shadow: the batch whose level words (ctx + 0x580, 0x58, 0x288, 0x308) are being written
    std::unordered_map<size_t, u64> batch_owner_map;
    u64 indexed_site{0x01c76433}, indirect_site{0x01c7640f}, indexed_a4{1}; // the loop's call sites (ghidra return addresses) and the fifth argument of its indexed draw
    u64 table_entry{0};                          // shadow: the table entry object whose value is being written (ctx + 0x6c0 + 8 j)
    std::unordered_map<size_t, u64> table_owner; // shadow: arena position of an entry -> that table entry object
    u64 direct_object{0};                        // shadow: the engine object whose word (at direct_offset) the value being written was read from
    u32 direct_offset{0};
    std::unordered_map<size_t, std::pair<u64, u32>> direct_owner; // shadow: arena position of an entry -> (object, offset) it was read from
    u64 slot_material{0};                       // shadow: the material whose resource slot words are being written
    std::unordered_map<size_t, u64> slot_owner; // shadow: arena position of an entry -> that material
    s32 draws{0};
    s64 triangles{0};
    std::vector<std::array<u8, DecalStageBytes>> stages; // shadow (A7): the decal loop's constant block as the generator built it, one per updated primitive
    s32 stage_pending{-1};
    std::vector<std::pair<u64, std::vector<u8>>> blocks; // shadow (B3): blocks staged since the last dispatch
    bool rs_pending{false}; // shadow: the native resource set ran since the last draw
    u32 rs_n{0}, rs_size{0};
    std::array<u8, 112> rs_bytes{};
    u64 gb_buffer{0}, gb_src{0}; // shadow: the native group bind ran since the last draw
    u32 gb_n{0};
    // C8c spot verify (worker run only; null otherwise): the visibility answers read once for both sides (H7), and the reference observer: per issued worker draw,
    // its plan step (`c8_step`, set by Generate before the draw) and 1 when the reference sink `c8_ref` took a record for it
    const std::vector<u8>* use_culled{nullptr};
    Core::C8::PassRecord* c8_ref{nullptr};
    std::vector<std::pair<u32, u8>>* c8_issued{nullptr};
    u32 c8_step{0};
    void* c8_interleave{nullptr}; // C8c verify: the candidate's draws up to this step are described right after this reference draw (C8SpotInterleave)
    void (*c8_interleave_fn)(void*, u32){nullptr}; // C8d: the family's interleave (null: C8SpotInterleave)
    void (*c8_pre_draw_fn)(void*, u32){nullptr};   // C8d: called before the reference draw of step c8_step (right after its BindMaterial; null: none)
    // C8e (zpass, render thread; null otherwise): the family's draw hook, called by IssueDraw of a non-worker run with phase 0 before the draw (true: the hook
    // took it, nothing else is done for it) and phase 1 after the legacy draw (verify); `c8_z` its state. `c8_model_rs`: the dry decision run binds the
    // resource set as the native leaf does (TLG_GEN_NATIVE_LEAF >= 4's ResourceSetStep), so that its context holds what the live run's draws will read.
    // The engine leaf calls a live run made, and the native leaf binds (the family's adapters)
    void* c8_z{nullptr};
    bool (*c8_z_fn)(void*, Target&, u32 phase, u32 kind, u64 count, u64 first, u64 a3){nullptr};
    bool c8_model_rs{false};
    bool c8_unmodelled{false}; // C8g: the dry decision run met a leaf it cannot model (a resource set through a special entry, or a buffer of another shape)
    u32 engine_rs{0}, engine_group{0}, native_rs{0}, native_group{0};
    // C8 special entries (TLG_C8_SPECIAL=1): the native resource set leaf of a special-entry batch calls the entry's resource table virtual (+ 0x58) into its
    // own block (dry) or the staging block (live): `special_table` counts those calls (adapter); the dry run keeps the block it got (`rs_block`, the buffer's
    // whole size: the virtual may write past the material's matrices) for the leaf verify's compare
    u32 special_table{0}, special_table_native{0};
    bool rs_special{false};
    std::vector<u8> rs_block;
    // C8g (forward, render thread; null otherwise): the variant search of GenerateForward through the family (its port cache; FUN_01c822c0 on a miss, and
    // always in verify, as the reference); the engine leaf calls a run made (prologue, special entry token)
    u64 (*c8_find_variant)(void* state, u64 rd, u64 material, u32 flags, u32 mesh_word, u32* token){nullptr};
    void* c8_fv{nullptr};
    u32 engine_prologue{0}, engine_special{0};
    // C8 native leaves (TLG_C8_NATIVE_LEAVES=1; zpass / forward, render thread): `c8_native_leaves` (pilot's live run): the resource set, the group bind and the
    // forward prologue as the native leaves make them (ResourceSetStep's native branch, GroupBindNative, ForwardPrologueNative) whatever TLG_GEN_NATIVE_LEAF says;
    // a shape the leaf does not model still calls the engine (counted adapter). `c8_leaf_verify` (verify's live run, the engine leaves are the reference): each
    // engine leaf call is preceded by its native leaf over a copy of the context, and the context and device effects are compared after it (C8LeafVerify*).
    bool c8_native_leaves{false};
    bool c8_leaf_verify{false};
    u32 c8_leaf_seq{0};
    u32 native_prologue{0};
    u8* c8_prologue_out{nullptr}; // (dry ForwardPrologueNative: the 0x340 byte block it built)

    template <class T>
    T Get(u32 offset) const {
        T value;
        std::memcpy(&value, base + offset, sizeof(T));
        return value;
    }
    void Log(u32 offset, u32 size, const void* bytes) {
        const size_t at = arena.size();
        if (slot_material != 0) {
            slot_owner[at] = slot_material;
        }
        if (table_entry != 0) {
            table_owner[at] = table_entry;
        }
        if (direct_object != 0) {
            direct_owner[at] = {direct_object, direct_offset};
        }
        if (batch_owner != 0) {
            batch_owner_map[at] = batch_owner;
        }
        arena.resize(at + 8 + (size & ~OrMask));
        std::memcpy(arena.data() + at, &offset, 4);
        std::memcpy(arena.data() + at + 4, &size, 4);
        std::memcpy(arena.data() + at + 8, bytes, size & ~OrMask);
    }
    void Put(u32 offset, const void* bytes, u32 size) {
        std::memcpy(base + offset, bytes, size);
        if (!live) {
            Log(offset, size, bytes);
        }
    }
    template <class T>
    void Set(u32 offset, T value) {
        Put(offset, &value, sizeof(T));
    }
    void Or8(u32 offset, u8 bits) {
        base[offset] |= bits;
        if (!live) {
            Log(offset, 1 | OrMask, &bits);
        }
    }
};

void ReaderLock(u64 address) {
    // FUN_0120d030: increment the low half of the dword when the high half (the writer flag) is clear
    auto* word = reinterpret_cast<std::atomic<u32>*>(address);
    for (;;) {
        u32 expected = word->load(std::memory_order_relaxed) & 0xffff;
        if (word->compare_exchange_strong(expected, expected + 1, std::memory_order_acquire)) {
            return;
        }
        std::this_thread::yield();
    }
}
void ReaderUnlock(u64 address) {
    reinterpret_cast<std::atomic<u32>*>(address)->fetch_sub(1, std::memory_order_release);
}

using GuestBind = void(PS4_SYSV_ABI*)(u64, u64, u64, u64);
using GuestRelease = void(PS4_SYSV_ABI*)(u64);
using GuestGroupBind = void(PS4_SYSV_ABI*)(u64, u64, u64);
constexpr u64 FunctionGroupBind = 0x01ee4e50; // FUN_01ee4e50(inner, instance group object, view type)

/// The engine's reference counted shader slot (ctx + 0x4698 vertex, ctx + 0x4690 pixel): release the old object, store the new one, count it, set the dirty bit.
void SetShader(Target& t, u32 offset, u64 object, u8 dirty_bit) {
    const u64 current = t.Get<u64>(offset);
    if (current == object) {
        return;
    }
    if (t.live && !t.worker) { // (the worker's private context holds no references)
        if (current != 0) {
            auto* count = reinterpret_cast<std::atomic<s64>*>(current + 8);
            if (count->fetch_sub(1) == 1) {
                reinterpret_cast<GuestRelease>(R<u64>(R<u64>(current) + 0x10))(current);
            }
        }
        t.Set<u64>(offset, object);
        if (object != 0) {
            reinterpret_cast<std::atomic<s64>*>(object + 8)->fetch_add(1);
        }
    } else {
        t.Set<u64>(offset, object);
    }
    t.Or8(0x46a0, dirty_bit);
}

/// FUN_01c92b60 with the early copy of the resource slot the loop makes before the resource set: the material's render object into the context.
void CopyEarlyBlock(Target& t, u64 material) {
    const u64 object = R<u64>(material + 0x38);
    const u64 index_word = R<u64>(object + 0x440);
    const u64 index = (index_word & 0xffffffffull) * 0xb0;
    const u64 slot = R<u64>(object + 0xc0 + index);
    t.Put(0x980, reinterpret_cast<const void*>(object + 0x450), 8);
    if ((index_word >> 32) == 0) {
        t.Set<u64>(0x290, slot);
        t.Set<u64>(0x310, slot);
    } else {
        const u64 second = R<u64>(object + 0x2d0 + index);
        t.Set<u64>(0x290, slot);
        t.Set<u64>(0x298, second);
        t.Set<u64>(0x310, slot);
        t.Set<u64>(0x318, second);
    }
}

void BindMaterialImpl(Target& t, u64 material);
void BindMaterial(Target& t, u64 material) {
    if (!t.live) {
        BindMaterialImpl(t, material);
        return;
    }
    Timed(CallId::MaterialBlock, [&] { BindMaterialImpl(t, material); });
}
void BindMaterialImpl(Target& t, u64 material) {
    if (t.live) {
        ReaderLock(material + 0x1e0);
    }
    const u64 object = R<u64>(material + 0x38);
    t.Put(0x980, reinterpret_cast<const void*>(object + 0x450), 0x48);
    if (R<u32>(object + 0x444) != 0) {
        t.Put(0x9d0, reinterpret_cast<const void*>(object + 0x498), 0x48);
    }
    if (const u64 views = R<u64>(object + 0x4f0); views != 0) {
        t.Put(0x790, reinterpret_cast<const void*>(views), R<u32>(object + 0x4f8) * 8);
    }
    if (const u64 views = R<u64>(object + 0x4e0); views != 0) {
        t.Put(0xb38, reinterpret_cast<const void*>(views), R<u32>(object + 0x4e8) * 8);
    }
    const u64 index_word = R<u64>(object + 0x440);
    const u64 index = (index_word & 0xffffffffull) * 0xb0;
    const u64 slot = R<u64>(object + 0xc0 + index);
    if ((index_word >> 32) == 0) {
        t.Set<u64>(0x290, slot);
        t.Set<u64>(0x310, slot);
    } else {
        const u64 second = R<u64>(object + 0x2d0 + index);
        t.Set<u64>(0x290, slot);
        t.Set<u64>(0x298, second);
        t.Set<u64>(0x310, slot);
        t.Set<u64>(0x318, second);
    }
    if (t.live) {
        ReaderUnlock(material + 0x1e0);
    }
}

/// The key the engine's variant search is a function of, as far as the snapshot says (audit N6.3b and f), plus what the audit did not need to look at (bVar54).
u64 Mix(u64 h, u64 value) {
    return (h ^ value) * 0x100000001b3ull + 0x9E3779B97F4A7C15ull;
}

struct MatInfo {
    bool ok{false};
    const char* reason{nullptr};
    u32 flag{0};
    u64 hash{0};
};

MatInfo ReadMaterial(u64 material, u64 default_kind) {
    MatInfo info;
    if (R<u64>(material + 0x18) == default_kind) {
        info.reason = "material of the engine's default kind (the loop keeps the previous shaders)";
        return info;
    }
    const u64 object = R<u64>(material + 0x38);
    if (object == 0) {
        info.reason = "material without a render object";
        return info;
    }
    const u32 count_a = R<u32>(object + 0x4f8), count_b = R<u32>(object + 0x4e8);
    if ((R<u64>(object + 0x4f0) != 0 && (count_a == 0 || count_a > 62)) || (R<u64>(object + 0x4e0) != 0 && (count_b == 0 || count_b > 72))) {
        info.reason = "material with a shader resource count the engine asserts on";
        return info;
    }
    if ((R<u64>(object + 0x440) & 0xffffffffull) >= 64) {
        info.reason = "material with a constant buffer slot index out of range";
        return info;
    }
    (void)R<u64>(object + 0xc0 + (R<u64>(object + 0x440) & 0xffffffffull) * 0xb0);
    info.flag = R<u32>(material + 0xd4) & 1;
    u64 h = 0xcbf29ce484222325ull;
    for (const u32 offset : {0x24u, 0x28u, 0xd0u, 0xd4u, 0x158u, 0x15cu, 0x164u, 0x1bcu}) {
        h = Mix(h, R<u32>(material + offset));
    }
    // the variant search also reads two fields of the cached object behind the material (+0x48)
    if (const u64 cached = R<u64>(material + 0x48); cached != 0) {
        h = Mix(h, R<u32>(cached + 0x24));
        h = Mix(h, R<u32>(cached + 0x28));
    } else {
        h = Mix(h, 0xdeadbeefull);
    }
    info.hash = h;
    info.ok = true;
    return info;
}

void FillBatchLevel(BatchLevel& level, u64 batch, u64 default_object) {
    const u64 mesh = R<u64>(batch + 0x20);
    const u64 render_data = R<u64>(mesh + 0x38);
    const u64 inner = R<u64>(render_data + 0x20);
    level.batch = batch;
    level.inner = inner;
    level.value_580 = R<u64>(R<u64>(R<u64>(inner + 0x48) + 0x38) + 0x28);
    level.pass_object_288 = R<u64>(R<u64>(batch + 0x68) + 0x130);
    level.view_58 = 0;
    if (const u64 holder = R<u64>(inner + 0x50); holder != 0) {
        level.view_58 = R<u64>(R<u64>(holder + 0x38) + 0x20);
    }
    const u32 array_count = R<u32>(inner + 0x68);
    const u64 array = R<u64>(inner + 0x60);
    level.bvar54 = false;
    if (array_count != 0) {
        const u64 first = R<u64>(array);
        if (first != default_object && first != 0) {
            level.bvar54 = R<u64>(first + 0x38) != 0;
        }
    }
    const u32 entries = std::min<u32>(R<u32>(mesh + 0x68), 16);
    level.table_count = 0;
    for (u32 j = 0; j < entries; ++j) {
        if (j >= array_count) {
            continue;
        }
        const u64 entry = R<u64>(array + u64{j} * 8);
        if (entry == default_object || entry == 0) {
            continue;
        }
        const u64 holder = R<u64>(entry + 0x38);
        if (holder == 0) {
            continue;
        }
        level.table_entry[level.table_count] = entry;
        level.table[level.table_count++] = {j, R<u64>(holder + 0x28)};
    }
}

u64 StepKey(u64 material_hash, const Plan& plan, u16 batch_flags, bool bvar54, u16 mesh_word, u64 group_bits) {
    u64 h = material_hash;
    h = Mix(h, plan.view_type);
    h = Mix(h, plan.flag14);
    h = Mix(h, plan.flag1c);
    h = Mix(h, batch_flags & 0x10);
    h = Mix(h, bvar54 ? 1 : 0);
    h = Mix(h, mesh_word);
    h = Mix(h, group_bits);
    return h;
}

/// The visibility cache of pass kind 3 (the loop, after the raster state of a primitive of a batch with flag 0x8): the primitive's data object holds 8 hash chains at +0x68 keyed with the id
/// at owner + 0x790 (the node's first qword is the id in both halves). Returns 0 when there is no node, else the node.
u64 VisibilityNode(u64 owner, u64 record) {
    const u32 id = R<u32>(owner + 0x790);
    const u64 data = R<u64>(record + 0x28);
    for (u64 node = R<u64>(data + 0x68 + u64(id & 7) * 8); node != 0; node = R<u64>(node + 0x10)) {
        const u64 key = R<u64>(node);
        if (static_cast<u32>(key) == id && static_cast<u32>(key >> 32) == id) {
            return node;
        }
    }
    return 0;
}

/// True when the loop would not create a cache entry for the primitive: a node exists, or the list of the current slot is full (then it draws without one).
bool VisibilityKnown(const Plan& plan, u64 rd, u64 record) {
    if (VisibilityNode(plan.visibility_owner, record) != 0) {
        return true;
    }
    const u32 list = R<u32>(rd + 0x10978);
    return R<u32>(rd + 0x10988 + u64{list} * 0x18) > 0x7f;
}

// ------------------------------------------------------------------------------------------------------------------------------- scan (read only, guarded)

struct ScanArgs {
    Plan* plan;
    u64 render_device, desc;
    const std::unordered_map<u64, TableEntry>* table;
    bool worker{false}; // P1b: the worker's scan (the live context is the engine thread's: its shader references are not ours to release)
};

void ScanImpl(ScanArgs& args) {
    Plan& plan = *args.plan;
    const u64 rd = args.render_device, desc = args.desc;
    plan.render_device = rd;
    const u64 list = R<u64>(desc);
    const u64 view_word = R<u64>(desc + 8);
    plan.view_type = static_cast<u32>(view_word);
    plan.kind = R<u32>(desc + 0x10);
    const u32 mask = R<u32>(desc + 0x20);
    plan.flag14 = R<u8>(desc + 0x14);
    plan.flag1c = R<u8>(desc + 0x1c);
    const u8 flag_hi = static_cast<u8>(view_word >> 32);
    const u8 flag_cvar = static_cast<u8>(view_word >> 40);
    plan.ctx = R<u64>(rd + 0x2d8);
    plan.indirect_mode = R<s32>(rd + (plan.view_type == 0 ? 0x38e0 : 0x38e4));
    if (list == 0 || plan.ctx == 0) {
        plan.Decline("no list or no device context");
        return;
    }
    const u8 flag_1d = R<u8>(desc + 0x1d);
    if (plan.kind == 1 || plan.kind == 2 || plan.kind == 5) {
        plan.Decline("pass kind with queries or a target switch (desc + 0x10 in 1, 2, 5)");
    }
    if (R<u64>(rd + 0x8930) != 0) {
        plan.Decline("the engine's per draw register packet is on (renderDev + 0x8930)");
    }
    for (const u32 offset : {0x4698u, 0x4690u}) {
        if (args.worker) {
            break;
        }
        if (const u64 shader = R<u64>(plan.ctx + offset); shader != 0 && R<s64>(shader + 8) <= 1) {
            plan.Decline("the context holds a shader with a single reference (releasing it destroys it)");
        }
    }
    const u64 default_kind = R<u64>(Global(GlobalDefaultKind));
    const u64 context_global = R<u64>(Global(GlobalContext));
    const u64 default_object = R<u64>(R<u64>(context_global + 0x38) + 0x20);
    const u64 batch_array = R<u64>(list);
    const u32 batch_count = R<u32>(list + 8);
    if (batch_array == 0 || batch_count > 100000) {
        plan.Decline("batch list unreadable");
        return;
    }
    std::unordered_map<u64, MatInfo> materials;
    for (u32 b = 0; b < batch_count; ++b) {
        const u64 batch = R<u64>(batch_array + u64{b} * 8);
        if (batch == 0) {
            plan.Decline("null batch");
            continue;
        }
        const u16 batch_flags = R<u16>(batch + 0x66);
        if (flag_hi != 0 && (batch_flags & 2) != 0) {
            continue; // the loop skips the batch before it touches anything
        }
        const u64 mesh = R<u64>(batch + 0x20);
        if (mesh == 0) {
            continue;
        }
        const u64 group = R<u64>(batch + 0x38);
        const u64 render_data = R<u64>(mesh + 0x38);
        if (render_data == 0 || R<u64>(render_data + 0x20) == 0) {
            plan.Decline("mesh render data not created yet (the loop creates it at first use)");
            continue;
        }
        BatchLevel level;
        FillBatchLevel(level, batch, default_object);
        level.first_step = static_cast<u32>(plan.steps.size());
        if (group == 0 && flag_cvar != 0) {
            // pass flag byte 5: the loop draws only instance group batches; it has written ctx + 0x580 and leaves
            level.only_580 = true;
            plan.batches.push_back(level);
            continue;
        }
        u64 special_bits = 0;
        if (const u64 special = R<u64>(batch + 0x48); special != 0) {
            // the only class in use (live data): its virtuals are +0x48 (the token the variant key uses: the material's, or the VERTEX_MODIFIER token when special + 0x40 is set; a
            // reference counted handle, net zero over the loop's sequence), +0x50 (special + 0x40 != 0) and +0x58 (the resource table fill inside FUN_01c92f30, the engine's own)
            const u64 vtable = R<u64>(special);
            if (vtable - NativeDraw::ImageBase() + 0x1000000 != 0x26dbfc8) {
                S().special_classes[fmt::format("vtable {:#x}", vtable - NativeDraw::ImageBase() + 0x1000000)]++;
                plan.Decline("batch with a special entry of an unknown class");
                continue;
            }
            level.special = special;
            level.special_modifier = R<u64>(special + 0x40) != 0;
            special_bits = (1ull << 48) | (u64(level.special_modifier) << 49);
        }
        if (plan.kind == 3 && flag_1d == 0 && (batch_flags & 8) != 0) {
            level.visibility = true;
            plan.visibility_owner = R<u64>(desc + 0x28);
            if (plan.visibility_owner == 0) {
                plan.Decline("pass kind 3 without the visibility owner (desc + 0x28)");
                continue;
            }
        }
        u64 group_bits = special_bits;
        if (group != 0) {
            if (plan.indirect_mode == 0) {
                plan.Decline("instance group batch without the indirect mode (DrawIndexedInstanced is not hooked)");
                continue;
            }
            const u64 group_inner = R<u64>(group + 8);
            if (group_inner == 0) {
                if (flag_cvar != 0) {
                    level.only_580 = true;
                    plan.batches.push_back(level);
                } else {
                    plan.Decline("instance group without its inner object");
                }
                continue;
            }
            level.group = true;
            level.bvar54 = false; // the loop's flag for the batch of a group
            ++plan.group_batches;
            const u64 group_object = R<u64>(group_inner + 0x38);
            u32 instances = 0;
            if (group_object != 0) {
                instances = R<u32>(R<u64>(group_object + 0x28) + 0x48);
            }
            if (group_object == 0 || instances == 0) {
                level.only_580 = true; // the loop leaves such a batch after writing ctx + 0x580
                ++plan.group_batches_skipped;
                level.step_count = 0;
                plan.batches.push_back(level);
                continue;
            }
            level.group_object = group_object;
            level.indirect_buffer = R<u64>(group_object + 0x110);
            const u32 views_count = R<u32>(group_object + 0xe0);
            if (views_count > 45) {
                plan.Decline("instance group with more shader resource views than the engine accepts");
                continue;
            }
            // what FUN_01ee4e50 writes (read now for the verify run, and to find stale pointers under the guard)
            const s32 ring_index = R<s32>(group_object + 0x20);
            if (ring_index != 0 && ring_index != 1) {
                plan.Decline("instance group with a ring index outside 0 and 1");
                continue;
            }
            const u64 ring_entry = R<u64>(R<u64>(group_object + 0xb8) + u64(ring_index) * 8);
            const u64 view_object = R<u64>(R<u64>(level.inner + 0x48) + 0x38);
            level.g70 = R<u64>(view_object + 0x20);
            level.g78 = R<u64>(ring_entry + 0x20);
            level.g170 = R<u32>(view_object + 0x40);
            level.g174 = R<u32>(ring_entry + 0x40);
            if (const u64 uploader = R<u64>(group_object + 0xf0); uploader != 0) {
                level.g340 = R<u64>(R<u64>(uploader) + 0x10);
                level.g340_set = true;
            }
            level.gtable[0] = R<u64>(group_object + 0x1b0 + u64(plan.view_type) * 8);
            level.gtable[1] = R<u64>(group_object + 0x1f8 + u64(ring_index) * 8);
            level.gtable[2] = R<u64>(group_object + 0x1f8 + u64(1 - ring_index) * 8);
            const u64 views_array = R<u64>(group_object + 0xd8);
            for (u32 i = 0; i < views_count; ++i) {
                const u64 holder = R<u64>(views_array + u64{i} * 8);
                level.gtable[3 + i] = holder != 0 ? R<u64>(holder + 0x28) : 0;
            }
            if (NativePhysicsTrico::DbgViewCheckOn()) {
                NativePhysicsTrico::DbgNoteGroup(group_inner, group_object);
            }
            level.table_dwords = 3 + views_count;
            group_bits = (1ull << 40) | (u64(plan.indirect_mode != 0) << 32) | R<u32>(group_inner + 0x40);
        }
        const u16 mesh_word = R<u16>(mesh + 0x78);
        const u16 prim_count = R<u16>(batch + 100);
        const u64 prim_array = R<u64>(batch + 0x58);
        for (u32 p = 0; p < prim_count; ++p) {
            const u64 record = prim_array + u64{p} * 0x38;
            const u64 material = R<u64>(record + 0x18);
            auto found = materials.find(material);
            if (found == materials.end()) {
                found = materials.emplace(material, ReadMaterial(material, default_kind)).first;
            }
            const MatInfo& info = found->second;
            if (!info.ok) {
                // the flag of the material decides whether the loop looks at the primitive at all: read it for the mask test even for materials the generator cannot take
                if ((mask & (2 - (R<u32>(material + 0xd4) & 1))) != 0) {
                    plan.Decline(info.reason);
                }
                continue;
            }
            if ((mask & (2 - info.flag)) == 0) {
                continue;
            }
            if (R<u64>(record + 0x28) == 0) {
                plan.Decline("primitive record without its per primitive data");
                continue;
            }
            Step step;
            step.record = record;
            step.material = material;
            step.flag = info.flag;
            step.key = StepKey(info.hash, plan, batch_flags, level.bvar54, mesh_word, group_bits);
            step.index = p;
            if (level.visibility && !VisibilityKnown(plan, rd, record)) {
                plan.Decline("visibility cache entry missing (the loop creates it, with a query around the draw)");
            }
            const auto entry = args.table->find(step.key);
            if (entry == args.table->end()) {
                plan.Decline("variant key not learned yet (the loop picks the variant at first use)");
            } else if (entry->second.ambiguous) {
                plan.Decline("variant key with two different variants");
            } else {
                step.variant = entry->second.variant;
                if (R<u64>(step.variant + 8) == 0 || R<u64>(step.variant + 0x18) == 0) {
                    plan.Decline("variant without a shader pair");
                }
            }
            plan.steps.push_back(step);
        }
        level.step_count = static_cast<u32>(plan.steps.size()) - level.first_step;
        plan.batches.push_back(level);
    }
    plan.scanned = true;
}

// ------------------------------------------------------------------------------------------------------------------------------- the generator

/// Reuse census (`TLG_GEN_CENSUS=1`): how many draws find the device context, as far as the generators and the record builder look at it, exactly as the previous draw of the pass
/// left it (ctx bytes 0 to 0xd80, the shader pair, the raster state object); only the draw arguments differ then.
struct ReuseCensus {
    std::atomic<u64> draws{0}, same_as_previous{0}, same_as_one_of_last_8{0};
};
ReuseCensus& Reuse() {
    static ReuseCensus census;
    return census;
}
std::array<std::atomic<u64>, 0xd80 / 8> reuse_changed_words;
void CountReuse(const Target& t) {
    thread_local std::array<u64, 0xd80 / 8> previous{};
    for (u32 i = 0; i < 0xd80 / 8; ++i) {
        u64 word;
        std::memcpy(&word, t.base + i * 8, 8);
        if (word != previous[i]) {
            reuse_changed_words[i].fetch_add(1, std::memory_order_relaxed);
            previous[i] = word;
        }
    }
    thread_local std::array<u64, 8> recent{};
    thread_local u32 next = 0;
    thread_local u64 last = 0;
    u64 h = 0xcbf29ce484222325ull;
    for (u32 offset = 0; offset < 0xd80; offset += 8) {
        u64 word;
        std::memcpy(&word, t.base + offset, 8);
        h = (h ^ word) * 0x100000001b3ull;
    }
    for (const u32 offset : {0x4690u, 0x4698u, 0x46c8u}) {
        u64 word;
        std::memcpy(&word, t.base + offset, 8);
        h = (h ^ word) * 0x100000001b3ull;
    }
    auto& r = Reuse();
    r.draws.fetch_add(1, std::memory_order_relaxed);
    if (h == last) {
        r.same_as_previous.fetch_add(1, std::memory_order_relaxed);
    }
    bool seen = false;
    for (const u64 x : recent) {
        seen |= x == h;
    }
    if (seen) {
        r.same_as_one_of_last_8.fetch_add(1, std::memory_order_relaxed);
    }
    last = h;
    recent[next++ & 7] = h;
}

void C8SpotInterleave(void* state, u32 step); // (C8c verify, the spot section)
void IssueDraw(Target& t, u32 kind, u64 count, u64 first, u64 a3 = 0) {
    if (t.worker) {
        if (t.c8_pre_draw_fn != nullptr && t.c8_interleave != nullptr) {
            t.c8_pre_draw_fn(t.c8_interleave, t.c8_step); // (C8d: the candidate's material buffer read at the moment the reference read its own)
        }
        const size_t records = t.c8_ref != nullptr ? t.c8_ref->draws.size() : 0;
        if (!NativeDraw::IssueWorkerDraw(reinterpret_cast<u64>(t.base), kind == 0 ? 0u : 2u, count, first, a3)) {
            ++t.refused;
        }
        if (t.c8_issued != nullptr) {
            t.c8_issued->push_back({t.c8_step, static_cast<u8>(t.c8_ref != nullptr && t.c8_ref->draws.size() != records ? 1 : 0)}); // (C8c verify: the sink's record)
        }
        if (t.c8_interleave != nullptr) {
            if (t.c8_interleave_fn != nullptr) {
                t.c8_interleave_fn(t.c8_interleave, t.c8_step); // (C8d: the G-buffer's)
            } else {
                C8SpotInterleave(t.c8_interleave, t.c8_step);
            }
        }
        return;
    }
    if (t.c8_z_fn != nullptr && t.c8_z_fn(t.c8_z, t, 0, kind, count, first, a3)) {
        return; // (C8e: the Z pass family took the draw)
    }
    if (t.live && CensusOn()) {
        CountReuse(t);
    }
    if (t.live) {
        Timed(CallId::DrawIssue, [&] {
        if (kind == 0) {
            NativeDraw::IssueIndexedDraw(reinterpret_cast<u64>(t.base), count, first, t.indexed_site, t.indexed_a4, a3);
        } else {
            NativeDraw::IssueIndirectDraw(reinterpret_cast<u64>(t.base), count, first, t.indirect_site);
        }
        });
    } else {
        t.marks.push_back({t.arena.size(), kind, count, first, a3, t.Get<u64>(0x4698), t.Get<u64>(0x4690)});
        if (t.rs_pending) {
            Mark& m = t.marks.back();
            m.rs_valid = true;
            m.rs_n = t.rs_n;
            m.rs_size = t.rs_size;
            m.rs_bytes = t.rs_bytes;
            t.rs_pending = false;
        }
        if (t.gb_buffer != 0) {
            Mark& m = t.marks.back();
            m.gb_buffer = t.gb_buffer;
            m.gb_src = t.gb_src;
            m.gb_n = t.gb_n;
            t.gb_buffer = 0;
        }
    }
    if (t.c8_z_fn != nullptr) {
        (void)t.c8_z_fn(t.c8_z, t, 1, kind, count, first, a3); // (C8e verify: after the reference draw)
    }
}

u64 HandleLookup(u64 render_device, u64 object);
extern thread_local bool t_par_worker, t_par_lookup_failed;
void ResourceSetStep(Target& t, u64 rd, u64 material, u64 special, bool shadow_ok);
bool ParRealBuffers();
bool GroupBindNative(Target& t, const BatchLevel& level);
bool GroupBindWorker(Target& t, const BatchLevel& level);
void C8LeafVerifyGb(Target& t, const BatchLevel& level, u64 view_type);

void Generate(Target& t, const Plan& plan) {
    const u64 rd = plan.render_device;
    const bool pure_pass = std::none_of(plan.batches.begin(), plan.batches.end(), [](const BatchLevel& b) { return b.special != 0; });
    // prologue
    if (t.Get<u32>(0x4480) != 4) {
        t.Set<u32>(0x4480, 4);
        t.Or8(0x447c, 1);
    }
    t.Set<u64>(0x68, 0);
    bool raster_flag = false; // bVar15: which of the two raster state objects the last primitive asked for
    for (const BatchLevel& level : plan.batches) {
        if (t.worker && level.special != 0) {
            ++t.refused; // P1b: the vertex modifier entry binds through the engine's own function (it reads the global device): not on the worker (none in the cascades)
            continue;
        }
        if (t.split && !level.main_any) {
            continue; // P1: the worker makes all of it
        }
        t.batch_owner = level.batch;
        t.Set<u64>(0x580, level.value_580);
        t.batch_owner = 0;
        if (level.only_580) {
            continue;
        }
        if (level.group && t.worker) {
            if (!GroupBindWorker(t, level)) {
                ++t.group_fail;
                t.refused += level.step_count;
                continue;
            }
        } else if (level.group) {
            if (Timed(CallId::GroupBind, [&] { return GroupBindNative(t, level); })) {
                // done natively (the context words below the engine's function would have written, and the uploader)
            } else if (t.live && t.c8_leaf_verify && !t.worker) {
                ++t.engine_group; // (C8 native leaves, verify: the native group bind over a copy, then the engine's, compared)
                Timed(CallId::GroupBind, [&] { C8LeafVerifyGb(t, level, plan.view_type); });
            } else if (t.live) {
                ++t.engine_group; // (C8e: an adapter of a native Z instance)
                Timed(CallId::GroupBind, [&] { reinterpret_cast<GuestGroupBind>(Global(FunctionGroupBind))(level.inner, level.group_object, plan.view_type); });
            } else {
                t.Set<u64>(0x70, level.g70);
                t.Set<u64>(0x78, level.g78);
                t.Set<u32>(0x170, level.g170);
                t.Set<u32>(0x174, level.g174);
                t.Set<u64>(0x1f0, 0);
                if (level.g340_set) {
                    t.Set<u64>(0x340, level.g340);
                }
                t.Put(0x800, level.gtable.data(), level.table_dwords * 8);
            }
        }
        t.batch_owner = level.batch;
        t.Set<u64>(0x58, level.view_58);
        t.Set<u64>(0x60, 0x39);
        t.Set<u64>(0x288, level.pass_object_288);
        t.Set<u64>(0x308, level.pass_object_288);
        t.batch_owner = 0;
        for (u32 i = level.table_count; i-- > 0;) {
            t.table_entry = level.table_entry[i];
            t.Set<u64>(0x6c0 + level.table[i].first * 8, level.table[i].second);
            t.table_entry = 0;
        }
        for (u32 s = level.first_step; s < level.first_step + level.step_count; ++s) {
            const Step& step = plan.steps[s];
            if (t.split && step.lane == 1) {
                continue; // P1: the other thread's primitive
            }
            const bool packed_probe=t.trace_packed_seq!=~u64{0} && !level.group &&
                ((R<u32>(step.record+0x14)==t.probe_indices/3 && R<u32>(step.record+0x10)==0) ||
                 (t.trace_sections && R<u32>(step.record+0x14)==509 && R<u32>(step.record+0x10)==48));
            if (packed_probe) {
                std::fprintf(stderr,"packed-reference seq=%llu object=%llx key=%llx variant=%llx visibility=%d\n",
                    (unsigned long long)t.trace_packed_seq,(unsigned long long)R<u64>(level.batch+0x70),
                    (unsigned long long)step.key,(unsigned long long)step.variant,int(level.visibility));
            }
            if (t.worker && (step.variant == 0 || R<u64>(step.variant + 8) == 0 || R<u64>(step.variant + 0x18) == 0)) {
                if (t.missing && !level.group) {
                    const auto& d=t.missing->emplace_back(ShadowOwn::MissingDraw{
                        R<u64>(level.batch+0x70),R<u32>(step.record+0x10),R<u32>(step.record+0x14)*3u});
                    std::fprintf(stderr,"unlearned-draw light=%d seq=%llu object=%llx first=%u count=%u key=%llx\n",
                        int(t.probe_indices==990),(unsigned long long)t.trace_packed_seq,(unsigned long long)d.object,d.first,d.count,
                        (unsigned long long)step.key);
                }
                if (packed_probe) std::fprintf(stderr,"packed-reference seq=%llu skipped=unlearned\n",(unsigned long long)t.trace_packed_seq);
                ++t.unlearned; // P1b: the scan has no variant for it (first use: the engine's loop runs the next frame of this view and learns it)
                continue;
            }
            t.step_failed = false;
            t.slot_material = step.material;
            if (step.flag != 0) {
                CopyEarlyBlock(t, step.material);
                if (!level.bvar54) {
                    Timed(CallId::ResourceSet, [&] { ResourceSetStep(t, rd, step.material, level.special, pure_pass); });
                }
            }
            if (level.special != 0) {
                // the loop copies the material block first when its own conditions say so, then binds the resource set through the special entry (always), then the block again below
                const u64 cached = R<u64>(step.material + 0x48);
                const bool early = cached == 0 ? (R<u32>(step.material + 0x158) != 0 || (R<u8>(step.material + 0xd5) & 1) != 0)
                                               : ((R<u32>(cached + 0x24) != 0 && R<u32>(cached + 0x28) != 0) || (R<u8>(step.material + 0xd5) & 1) != 0);
                if (early) {
                    BindMaterial(t, step.material);
                }
                Timed(CallId::ResourceSet, [&] { ResourceSetStep(t, rd, step.material, level.special, pure_pass); });
            }
            BindMaterial(t, step.material);
            if (t.versions && !level.group) {
                t.versions->push_back({R<u64>(level.batch+0x70), step.material, t.Get<u64>(0x290),
                                       R<u32>(step.record+0x10), R<u32>(step.record+0x14)*3u});
            }
            t.slot_material = 0;
            if (t.live) {
                W<u64>(R<u64>(step.record + 0x28) + 0x48, step.variant); // the loop stores the variant it chose behind the primitive record
            }
            SetShader(t, 0x4698, R<u64>(step.variant + 8), 1);
            SetShader(t, 0x4690, R<u64>(step.variant + 0x18), 2);
            const u32 raster_bits = R<u32>(step.material + 0xd4) & 0x2e;
            const bool raster = raster_bits != 0;
            if (raster != raster_flag) {
                raster_flag = raster;
                const u64 object = R<u64>(rd + (raster ? 0x3bf8 : 0x3bf0));
                if (t.Get<u64>(0x46c8) != object) {
                    t.Set<u64>(0x46c8, object);
                    t.Set<u8>(0x46d8, 1);
                }
            }
            if (level.visibility) {
                if (t.use_culled != nullptr) {
                    if ((*t.use_culled)[s] != 0) {
                        continue; // C8c verify: the answer read once for the reference and the candidate (C8SpotVisibility)
                    }
                } else if (t.split) {
                    if (plan.culled[s] != 0) {
                        continue; // P1: the answer read when the pass was handed over
                    }
                } else if (const u64 node = VisibilityNode(plan.visibility_owner, step.record); node != 0 && R<s32>(node + 8) == 2) {
                    continue; // culled by the cache: the loop leaves the primitive after its state is set, before the draw and the counters
                }
            }
            if (t.split && step.lane == 2) {
                continue; // P1: the state only; the worker draws it (and the counters were added when the pass was handed over)
            }
            if (t.worker && t.step_failed) {
                ++t.refused;
                continue;
            }
            const s32 triangles = R<s32>(step.record + 0x14);
            if (t.live) {
                Core::Vkb::Graphics::SetStepHint(level.batch, step.material); // R7 step B
            }
            t.c8_step = s; // (C8c verify: the step the observer pairs this draw by)
            if (level.group) {
                IssueDraw(t, 1, level.indirect_buffer, (u64{step.index} * 9 + plan.view_type) * 0x18);
            } else {
                IssueDraw(t, 0, static_cast<u32>(triangles * 3), R<u32>(step.record + 0x10));
                if (packed_probe) std::fprintf(stderr,"packed-reference seq=%llu issued=1 object=%llx first=%u\n",(unsigned long long)t.trace_packed_seq,(unsigned long long)R<u64>(level.batch+0x70),R<u32>(step.record+0x10));
            }
            if (t.live) {
                Core::Vkb::Graphics::ClearStepHint();
            }
            if (t.worker) {
                ++t.draws; // P1b: added to the device's counters by the engine's thread at its next hand-over
                t.triangles += triangles;
            } else if (t.live) {
                W<s32>(rd + 0x10, R<s32>(rd + 0x10) + 1);
                W<s32>(rd + 0x14, R<s32>(rd + 0x14) + triangles);
            } else {
                ++t.draws;
                t.triangles += triangles;
            }
        }
        if (level.group) {
            // the end of an instanced batch clears the instance state
            const std::array<u8, 0x30> zeros{};
            t.Put(0x70, zeros.data(), 16);
            t.Set<u64>(0x170, 0);
            t.Set<u64>(0x1f0, 0);
            t.Set<u64>(0x340, 0);
            t.Put(0x800, zeros.data(), 0x30);
        }
    }
    // epilogue
    t.Set<u64>(0x980, 0);
    const u64 object = R<u64>(rd + 0x3bf0);
    if (t.Get<u64>(0x46c8) != object) {
        t.Set<u64>(0x46c8, object);
        t.Set<u8>(0x46d8, 1);
    }
}

// ------------------------------------------------------------------------------------------------------------------------------- learning

struct LearnArgs {
    const Plan* plan;
    State* state;
};

void LearnImpl(LearnArgs& args) {
    State& s = *args.state;
    std::unordered_set<u64> cache(s.cache_seen.begin(), s.cache_seen.end());
    for (const Step& step : args.plan->steps) {
        const u64 data = R<u64>(step.record + 0x28);
        const u64 variant = data != 0 ? R<u64>(data + 0x48) : 0;
        if (variant == 0) {
            continue;
        }
        if (cache.find(variant) == cache.end()) {
            ++s.learn_not_in_cache;
            continue;
        }
        const auto [it, fresh] = s.table.try_emplace(step.key, TableEntry{variant, false});
        if (fresh) {
            ++s.learned;
        } else if (it->second.variant != variant && !it->second.ambiguous) {
            it->second.ambiguous = true;
            ++s.conflicts;
        }
    }
}

struct CacheArgs {
    State* state;
    u64 render_device;
};
/// The engine's variant cache (renderDev + 0x1c60, count + 0x1c68) only grows: a learned object stays valid as long as the entries we saw are still there.
void CheckCacheImpl(CacheArgs& args) {
    State& s = *args.state;
    const u64 array = R<u64>(args.render_device + 0x1c60);
    const u32 count = R<u32>(args.render_device + 0x1c68);
    bool same = array != 0 && count >= s.cache_seen.size() && count < 100000;
    for (size_t i = 0; same && i < s.cache_seen.size(); ++i) {
        same = R<u64>(array + i * 8) == s.cache_seen[i];
    }
    if (!same) {
        if (!s.table.empty()) {
            ++s.table_resets;
        }
        s.table.clear();
        s.cache_seen.clear();
    }
    if (array != 0 && count < 100000) {
        s.cache_seen.resize(count);
        for (u32 i = 0; i < count; ++i) {
            s.cache_seen[i] = R<u64>(array + u64{i} * 8);
        }
    }
}

// ------------------------------------------------------------------------------------------------------------------------------- the G-buffer loop (N6.6)
// RenderDev_DrawGBufferPrimitives(renderDev, mode, list, args, flags, query mode, p7), ghidra 0x01c76710. What the live scenes ask of it (audit /gbuffer): mode 0, query mode 0, the
// flags 0x20; batches with and without an instance group, with and without a second render data (batch + 0x28); no special entries; every primitive has its variant cached behind its
// data (+0x40) and a negative +0x24. Everything else is declined. The variant is the cached one, so there is no key table here.

constexpr u64 GBufferBegin = 0x01c76710, GBufferEnd = 0x01c779a0; // DrawGBufferPrimitives and the next function (DrawForwardPass)
constexpr u64 GBufferIndexedSite = 0x01c777a1, GBufferIndirectSite = 0x01c77788;
constexpr u64 FunctionHandleLookup = 0x01c59060; // FUN_01c59060(render device, object) -> the object's render data or 0 (creates it at first use)

// FUN_01c59060 is the engine's own lookup of an object's render data (creates it at first use). Calling it also sets up what two site generators need (with a native answer they
// declined every pass, 2026-10-30), so it always runs. The native answer for the case "the object already has its render data" (three reads) was removed 2026-11-06: it was off by default.
struct LeafStats {
    std::atomic<u64> prologue_native{}, block_compared{}, block_differing{};
};
LeafStats& Leaf() {
    static LeafStats stats;
    return stats;
}
/// P2: on a pass worker the lookup takes only a texture the engine has made (RenderDev_GetGpuTexture makes a missing one: engine state of the engine's thread); else it
/// answers 0 and notes it (the caller leaves the primitive out; the engine's thread makes the texture at its own next use)
thread_local bool t_par_worker = false, t_par_lookup_failed = false;
/// C8 native leaves (TLG_C8_NATIVE_LEAVES=1, default off): see Target::c8_native_leaves. Read once.
/// C8 special entries (TLG_C8_SPECIAL=1; native plan/c8/c8m-special-entry-contract.md): a batch with the vertex modifier entry (batch + 0x48, class 0x26dbfc8)
/// is no longer declined by the zpass family, and the C8 resource set leaf (the dry decision, the native leaves, the leaf verify) models FUN_01c92f30 with the
/// entry: the entry's virtual + 0x58 fills the matrices block and the texture table (a counted adapter), the rest is the native leaf. Default off.
bool C8SpecialOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_C8_SPECIAL"); return e != nullptr && e[0] == '1'; }();
    return on;
}
constexpr u64 SpecialEntryClass = 0x26dbfc8; // (the vertex modifier entry's vtable, ghidra address)
thread_local u32 t_c8_special_dry_calls = 0; // (C8 special entries: the entry's virtual called by a dry run on this thread; the families' decisions note them)
/// C8r (native plan/c8/c8r-special-table-leaf.md): the entry's resource table virtual natively (SpecialTable::Body, native_special_table.h: 0x0198c800 and its
/// snapshot 0x01d894e0 read off the code; offline bit-exact against the engine's machine code, c8r-tools/st_test.cpp) with TLG_C8_NATIVE_LEAVES=1 and
/// TLG_C8_SPECIAL=1, when the entry's slot + 0x58 is that function. The leaf's remaining guest calls: FUN_01c59060 through HandleLookup (the lookup leaf's
/// rules), the libc pthread_self / mutex lock / unlock imports for the two recursive locks, and a last reference's delete (slot + 0x10 or 0x01cd54c0), as
/// every native engine-ownership leaf (native_guest.h).
constexpr u64 FunctionSpecialTable = 0x0198c800;
u64 HandleLookup(u64 render_device, u64 object);
struct C8SpecialEnv {
    u64 G(u64 g) { return Core::NativeGuest::Global(g); }
    u64 Lookup(u64 table, u64 object) { return HandleLookup(table, object); }
    u64 Tcb() { return Core::NativeGuest::GuestTcb(); }
    u64 Self() { return Core::NativeGuest::CallA(Core::NativeGuest::PthreadSelf); }
    void MutexLock(u64 m) { Core::NativeGuest::CallA(Core::NativeGuest::MutexLock, m); }
    void MutexUnlock(u64 m) { Core::NativeGuest::CallA(Core::NativeGuest::MutexUnlock, m); }
    void Release(u64 object) { Core::NativeGuest::Release(object); }
};
bool C8NativeLeavesOn();
bool C8SpecialTableNative(u64 special) {
    return C8NativeLeavesOn() && C8SpecialOn() && Core::NativeGuest::Vcall(special, 0x58) == Core::NativeGuest::Global(FunctionSpecialTable);
}
std::atomic<u64> c_special_table_native{0};
u32 C8SpecialTableCall(u64 special, u64 out, u64 material, u32 mode) {
    c_special_table_native.fetch_add(1, std::memory_order_relaxed);
    C8SpecialEnv env;
    return SpecialTable::Body(env, special, out, material, mode);
}
bool C8NativeLeavesOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_C8_NATIVE_LEAVES"); return e != nullptr && e[0] == '1'; }();
    return on;
}
/// C8 native leaves: the pilot's live run of a zpass / forward instance answers FUN_01c59060 natively for an object whose render data exists and has no
/// pending update (A3: "once object[7] is set: read it, call the pending-update virtual when (int)object[4] != 0, return the value read"), else the engine's
/// (counted: t_c8_lookup_engine). The verify run (t_c8_lookup_verify) calls the engine and compares the native answer with it where there is one.
thread_local bool t_c8_native_lookup = false, t_c8_lookup_verify = false;
thread_local u32 t_c8_lookup_native = 0, t_c8_lookup_engine = 0;
struct C8LeafVerifyStats {
    std::atomic<u64> rs_compared{}, rs_ctx_differs{}, rs_device_differs{}, rs_not_modelled{};
    std::atomic<u64> rs_special_compared{}, rs_special_table{}, rs_special_differs{};
    std::atomic<u64> table_compared{}, table_ret_differs{}, table_block_differs{}, table_tex_differs{}; // (C8r: the entry's virtual, native leaf against the engine's, per bind) // (C8 special entries: compared binds with the entry; of those, the entry's virtual answered; differing)
    std::atomic<u64> gb_compared{}, gb_ctx_differs{}, gb_device_differs{}, gb_not_modelled{};
    std::atomic<u64> pro_compared{}, pro_ctx_differs{}, pro_block_differs{}, pro_not_modelled{};
    std::atomic<u64> lookup_compared{}, lookup_differs{}, lookup_engine_only{};
    std::mutex mutex;
    std::map<std::string, u64> first_differs; // "<leaf>:<what>" -> calls (at most 64 keys)
};
C8LeafVerifyStats& C8LeafV() {
    static C8LeafVerifyStats stats;
    return stats;
}
u64 HandleLookup(u64 render_device, u64 object) {
    if (t_par_worker) {
        if (object == 0) {
            return 0;
        }
        const u64 texture = R<u64>(object + 0x38);
        if (R<s32>(object + 0x20) != 0 || texture == 0) {
            t_par_lookup_failed = true;
            return 0;
        }
        return texture;
    }
    if (t_c8_native_lookup || t_c8_lookup_verify) {
        const u64 native = object != 0 && R<s32>(object + 0x20) == 0 ? R<u64>(object + 0x38) : 0;
        if (t_c8_native_lookup) {
            if (native != 0) {
                ++t_c8_lookup_native;
                return native;
            }
            ++t_c8_lookup_engine;
        } else {
            const u64 engine = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64)>(Global(FunctionHandleLookup))(render_device, object);
            C8LeafVerifyStats& v = C8LeafV();
            if (native == 0) {
                v.lookup_engine_only.fetch_add(1, std::memory_order_relaxed);
            } else {
                v.lookup_compared.fetch_add(1, std::memory_order_relaxed);
                if (native != engine) {
                    v.lookup_differs.fetch_add(1, std::memory_order_relaxed);
                }
            }
            return engine;
        }
    }
    return reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64)>(Global(FunctionHandleLookup))(render_device, object);
}
constexpr u64 GlobalObjectTable = 0x0689eed8;    // DAT_0689eed8

struct GBatch {
    BatchLevel level;     // value_580, view_58, pass_object_288, the table; group fields (inner, group_object, g70.., gtable)
    u64 batch{};
    u32 flags_value{0};   // ((batch flags & 4) << 4) | the pass flags
    bool has_second{false};
    u64 v840{0};
    bool has_mesh{false};
    bool pair{false};     // no group: the first table entry is a valid object: ctx + 0x588 / 0x590
    u64 v588{0}, v590{0};
    u64 e588{0}, e590{0}; // the table entry objects the two values come from
    u64 v68_group{0};     // group: ctx + 0x68
    // mode 1 (TLG_GEN_MODE1=1; S6's view + 0x6b8 list; c8l-mode1-contract.md): the loop's other binding order (decompile L128-L199). The skinned stream
    // (batch + 0x40, its views object + 0x38 made by FUN_01c45170(.., 9, 1, 0, 0) at first use) joins the mesh's: either as stage-0 SRVs (the "pair" shape:
    // the mesh table's first entry valid: ctx + 0x580 / 0x588 / 0x590 / 0x598, ctx + 0x68 = 0) or as vertex buffers 0 / 1 (ctx + 0x70 / 0x78, strides
    // + 0x170 / 0x174, offsets + 0x1f0 = 0; ctx + 0x580 / 0x588; ctx + 0x68 left as it is). A batch without the skinned stream is left out (after its stencil
    // and second stream words). The instance group is not bound (every draw is DrawIndexedCommon), but the loop's group tail (ctx + 0x70 .. cleared) still
    // runs for a batch with one.
    u64 m1_588{0}, m1_598{0}; // the skinned views' + 0x28 (SRV), the mesh table's second entry value (pair)
    u64 m1_70{0}, m1_78{0};   // vertex buffers 0 (the mesh's views object + 0x20) and 1 (the skinned views' + 0x20)
    u32 m1_170{0}, m1_174{0}; // their strides (mesh views + 0x40, skinned views + 0x40)
    bool m1_tail{false};      // batch + 0x38 != 0: the group tail runs
};

struct GStep {
    u32 index{};
    u64 record{}, material{}, variant{};
};

struct GPlan {
    bool scanned{false};
    std::vector<const char*> reasons;
    u64 render_device{0}, ctx{0};
    u32 mode{0}, flags{0}, query_mode{0};
    s32 indirect_mode{0};
    u64 v_b60{0}, v_3c28{0}, v_68{0};
    std::vector<GBatch> batches;
    std::vector<GStep> steps;
    u32 group_batches{0};
    bool Ok() const { return scanned && reasons.empty(); }
    void Decline(const char* r) {
        for (const char* x : reasons) {
            if (x == r) {
                return;
            }
        }
        reasons.push_back(r);
    }
};

struct GScanArgs {
    GPlan* plan;
    u64 render_device, list, args;
    bool worker{false}; // P2: the live context's shaders are the engine thread's
};

/// W4 (c8l-mode1-contract.md): TLG_GEN_MODE1=1 lets the G-buffer generator take mode 1 lists (S6's view + 0x6b8, query mode 0) on the render thread. Default
/// off: such a list is declined ("mode 1 ...") and runs the engine's loop, as before. TLG_GEN_MODE1=check: on, and the port proof (GenMode1Proof) on sampled
/// lists: the engine's loop (R) against the generator (N), same frame, same targets, plus the context words both leave.
bool GenMode1Check() {
    static const bool on = [] {
        const char* e = std::getenv("TLG_GEN_MODE1");
        return e != nullptr && std::strcmp(e, "check") == 0;
    }();
    return on;
}
bool GenMode1On() {
    static const bool on = [] {
        const char* e = std::getenv("TLG_GEN_MODE1");
        return e != nullptr && (e[0] == '1' || std::strcmp(e, "check") == 0);
    }();
    return on;
}
struct GMode1Stats {
    std::atomic<u64> passes{0}, generated{0}, draws{0}, pair_batches{0}, vb_batches{0}, skipped_batches{0}, tail_batches{0};
    // the port proof (TLG_GEN_MODE1=check)
    std::atomic<u64> proof_seen{0}, proof_checks{0}, proof_skipped{0}, proof_ctx_equal{0}, proof_ctx_differs{0}, proof_full_differs{0}, proof_counters_differ{0};
    std::mutex mutex;
    std::map<u32, u64> proof_written_differs, proof_full_first_differs; // (mutex) first differing context offset -> checks (at most 64 offsets each)
};
constexpr u64 GenMode1ProofView = 0x206b8; // (the port proof's outcheck Meta.view: S6's list offset | 0x20000)
GMode1Stats& GM1() {
    static GMode1Stats stats;
    return stats;
}

void ScanGBuffer(GScanArgs& a) {
    GPlan& plan = *a.plan;
    const u64 rd = a.render_device;
    plan.render_device = rd;
    plan.ctx = R<u64>(rd + 0x2d8);
    plan.indirect_mode = R<s32>(rd + 0x38e0);
    if (plan.ctx == 0 || a.list == 0) {
        plan.Decline("no list or no device context");
        return;
    }
    if (plan.mode == 1 && !GenMode1On()) {
        plan.Decline("mode 1 (the other binding order, never seen)"); // (W4: TLG_GEN_MODE1=1 takes it; the reason's text kept for the reports' continuity)
    }
    if (plan.query_mode == 1 || plan.query_mode == 2 || plan.query_mode == 5) {
        plan.Decline("query mode 1, 2, 5 (queries or a target switch)");
    }
    for (const u32 offset : {0x4698u, 0x4690u}) {
        if (a.worker) {
            break;
        }
        if (const u64 shader = R<u64>(plan.ctx + offset); shader != 0 && R<s64>(shader + 8) <= 1) {
            plan.Decline("the context holds a shader with a single reference (releasing it destroys it)");
        }
    }
    plan.v_3c28 = R<u64>(rd + 0x3c28);
    plan.v_68 = R<u64>(rd + 0x3d90 + u64(plan.mode == 1) * 8);
    {
        const u64 table = R<u64>(Global(GlobalObjectTable));
        const u64 handle = R<u64>(R<u64>(a.args + 0x2d0) + 0x30);
        const u64 object = Timed(CallId::HandleLookup, [&] { return HandleLookup(table, handle); });
        plan.v_b60 = object != 0 ? R<u64>(object + 0x48) : 0;
    }
    const u64 context_global = R<u64>(Global(GlobalContext));
    const u64 default_object = R<u64>(R<u64>(context_global + 0x38) + 0x20);
    const u64 batch_array = R<u64>(a.list);
    const u32 batch_count = R<u32>(a.list + 8);
    if (batch_count != 0 && (batch_array == 0 || batch_count > 100000)) {
        plan.Decline("batch list unreadable");
        return;
    }
    for (u32 b = 0; b < batch_count; ++b) {
        const u64 batch = R<u64>(batch_array + u64{b} * 8);
        if (batch == 0) {
            plan.Decline("null batch");
            continue;
        }
        GBatch gb;
        gb.batch = batch;
        const u16 batch_flags = R<u16>(batch + 0x66);
        gb.flags_value = (u32{static_cast<u32>(batch_flags & 4)} << 4) | plan.flags;
        if (R<u64>(batch + 0x48) != 0) {
            plan.Decline("batch with a special entry");
            continue;
        }
        if (const u64 second = R<u64>(batch + 0x28); second != 0) {
            const u64 second_data = R<u64>(second + 0x38);
            if (second_data == 0 || R<u64>(second_data + 0x20) == 0) {
                plan.Decline("second render data not created yet");
                continue;
            }
            gb.has_second = true;
            gb.v840 = R<u64>(R<u64>(R<u64>(R<u64>(second_data + 0x20) + 0x48) + 0x38) + 0x28);
        }
        const u64 mesh = R<u64>(batch + 0x20);
        gb.has_mesh = mesh != 0;
        gb.level.first_step = static_cast<u32>(plan.steps.size());
        if (!gb.has_mesh) {
            plan.batches.push_back(gb);
            continue;
        }
        const u64 render_data = R<u64>(mesh + 0x38);
        if (render_data == 0 || R<u64>(render_data + 0x20) == 0) {
            plan.Decline("mesh render data not created yet (the loop creates it at first use)");
            continue;
        }
        FillBatchLevel(gb.level, batch, default_object);
        gb.level.first_step = static_cast<u32>(plan.steps.size());
        const u64 inner = gb.level.inner;
        if (plan.mode == 1) { // (W4: the loop's mode 1 binding order, decompile L128-L199; see GBatch)
            const u64 skin = R<u64>(batch + 0x40);
            if (skin == 0) {
                gb.has_mesh = false; // (the loop leaves the batch here: no level words, no group tail)
                plan.batches.push_back(gb);
                continue;
            }
            const u64 views = R<u64>(skin + 0x38);
            if (views == 0) {
                plan.Decline("mode 1: skinned stream views not created yet (the loop creates them at first use)");
                continue;
            }
            gb.m1_588 = R<u64>(views + 0x28);
            gb.m1_tail = R<u64>(batch + 0x38) != 0;
            bool pair = false;
            if (R<u32>(inner + 0x68) != 0) {
                const u64 array = R<u64>(inner + 0x60);
                const u64 first = R<u64>(array);
                if (first != default_object && first != 0 && R<u64>(first + 0x38) != 0) {
                    u64 second = R<u64>(array + 8);
                    if (second == default_object) {
                        second = 0;
                    }
                    if (second == 0 || R<u64>(second + 0x38) == 0) {
                        plan.Decline("mode 1: table with a valid first entry and no second one (the loop reads through a null pointer)");
                        continue;
                    }
                    pair = true;
                    gb.pair = true;
                    gb.v590 = R<u64>(R<u64>(first + 0x38) + 0x28);
                    gb.e590 = first;
                    gb.m1_598 = R<u64>(R<u64>(second + 0x38) + 0x28);
                    gb.e588 = second; // (mode 1: the entry + 0x598's value comes from)
                }
            }
            if (!pair) {
                const u64 mesh_views = R<u64>(R<u64>(inner + 0x48) + 0x38);
                gb.m1_70 = R<u64>(mesh_views + 0x20);
                gb.m1_170 = R<u32>(mesh_views + 0x40);
                gb.m1_78 = R<u64>(views + 0x20);
                gb.m1_174 = R<u32>(views + 0x40);
            }
        } else if (const u64 group = R<u64>(batch + 0x38); group == 0) {
            const u32 count = R<u32>(inner + 0x68);
            if (count != 0) {
                const u64 array = R<u64>(inner + 0x60);
                const u64 first = R<u64>(array);
                if (first != default_object && first != 0 && R<u64>(first + 0x38) != 0) {
                    gb.pair = true;
                    gb.v588 = R<u64>(R<u64>(first + 0x38) + 0x28);
                    gb.e588 = first;
                    u64 second_entry = R<u64>(array + 8);
                    if (second_entry == default_object) {
                        second_entry = 0;
                    }
                    if (second_entry == 0) {
                        plan.Decline("table with a valid first entry and no second one (the loop reads through a null pointer)");
                        continue;
                    }
                    gb.v590 = R<u64>(R<u64>(second_entry + 0x38) + 0x28);
                    gb.e590 = second_entry;
                }
            }
        } else {
            const u64 group_inner = R<u64>(group + 8);
            if (group_inner == 0) {
                plan.Decline("instance group without its inner object");
                continue;
            }
            if (plan.indirect_mode == 0) {
                plan.Decline("instance group batch without the indirect mode (DrawIndexedInstanced is not hooked)");
                continue;
            }
            const u64 group_object = R<u64>(group_inner + 0x38);
            u32 instances = 0;
            if (group_object != 0) {
                instances = R<u32>(R<u64>(group_object + 0x28) + 0x48);
            }
            gb.level.group = true;
            ++plan.group_batches;
            if (group_object == 0 || instances == 0) {
                gb.level.only_580 = true; // the loop leaves the batch after ctx + 0x580
                plan.batches.push_back(gb);
                continue;
            }
            gb.level.group_object = group_object;
            gb.level.indirect_buffer = R<u64>(group_object + 0x110);
            const u32 views_count = R<u32>(group_object + 0xe0);
            const s32 ring_index = R<s32>(group_object + 0x20);
            if (views_count > 45 || (ring_index != 0 && ring_index != 1)) {
                plan.Decline("instance group with an unusual view count or ring index");
                continue;
            }
            const u64 ring_entry = R<u64>(R<u64>(group_object + 0xb8) + u64(ring_index) * 8);
            const u64 view_object = R<u64>(R<u64>(inner + 0x48) + 0x38);
            gb.level.g70 = R<u64>(view_object + 0x20);
            gb.level.g78 = R<u64>(ring_entry + 0x20);
            gb.level.g170 = R<u32>(view_object + 0x40);
            gb.level.g174 = R<u32>(ring_entry + 0x40);
            if (const u64 uploader = R<u64>(group_object + 0xf0); uploader != 0) {
                gb.level.g340 = R<u64>(R<u64>(uploader) + 0x10);
                gb.level.g340_set = true;
            }
            gb.level.gtable[0] = R<u64>(group_object + 0x1b0); // view type 0
            gb.level.gtable[1] = R<u64>(group_object + 0x1f8 + u64(ring_index) * 8);
            gb.level.gtable[2] = R<u64>(group_object + 0x1f8 + u64(1 - ring_index) * 8);
            const u64 views_array = R<u64>(group_object + 0xd8);
            for (u32 i = 0; i < views_count; ++i) {
                const u64 holder = R<u64>(views_array + u64{i} * 8);
                gb.level.gtable[3 + i] = holder != 0 ? R<u64>(holder + 0x28) : 0;
            }
            if (NativePhysicsTrico::DbgViewCheckOn()) {
                NativePhysicsTrico::DbgNoteGroup(R<u64>(group + 8), group_object);
            }
            gb.level.table_dwords = 3 + views_count;
            gb.v68_group = plan.indirect_mode == 0 ? R<u64>(rd + 0x3da8) : R<u64>(rd + 0x3d90);
        }
        const u16 prim_count = R<u16>(batch + 100);
        const u64 prim_array = R<u64>(batch + 0x58);
        for (u32 p = 0; p < prim_count; ++p) {
            const u64 record = prim_array + u64{p} * 0x38;
            GStep step;
            step.index = p;
            step.record = record;
            step.material = R<u64>(record + 0x18);
            const u64 data = R<u64>(record + 0x28);
            if (data == 0 || R<s32>(record + 0x24) >= 0) {
                plan.Decline(data == 0 ? "primitive record without its per primitive data" : "primitive with a non-negative +0x24 (another draw path)");
                continue;
            }
            step.variant = R<u64>(data + 0x40);
            if (step.variant == 0 || R<u32>(record + 0x30) != 0) {
                plan.Decline("primitive without a cached variant (the loop creates it)");
                continue;
            }
            if (R<u64>(step.variant + 8) == 0 || R<u64>(step.variant + 0x18) == 0) {
                plan.Decline("variant without a shader pair");
                continue;
            }
            const u64 object = R<u64>(step.material + 0x38);
            if (object == 0) {
                plan.Decline("material without a render object");
                continue;
            }
            const u32 count_a = R<u32>(object + 0x4f8), count_b = R<u32>(object + 0x4e8);
            if ((R<u64>(object + 0x4f0) != 0 && (count_a == 0 || count_a > 62)) || (R<u64>(object + 0x4e0) != 0 && (count_b == 0 || count_b > 72)) || (R<u64>(object + 0x440) & 0xffffffffull) >= 64) {
                plan.Decline("material with a resource count or slot index the engine asserts on");
                continue;
            }
            plan.steps.push_back(step);
        }
        gb.level.step_count = static_cast<u32>(plan.steps.size()) - gb.level.first_step;
        plan.batches.push_back(gb);
    }
    plan.scanned = true;
}

void GenerateGBuffer(Target& t, const GPlan& plan, u32 pass_flags) {
    const u64 rd = plan.render_device;
    if (t.Get<u32>(0x4480) != 4) {
        t.Set<u32>(0x4480, 4);
        t.Or8(0x447c, 1);
    }
    t.Set<u64>(0x68, plan.v_68);
    t.Set<u64>(0xb60, plan.v_b60);
    bool raster_flag = false;
    u32 local_158 = 0, local_150 = pass_flags;
    for (const GBatch& gb : plan.batches) {
        const BatchLevel& level = gb.level;
        if (pass_flags != 0) {
            local_150 = local_158;
            if (local_158 != gb.flags_value) {
                t.Set<u64>(0x46e0, plan.v_3c28);
                t.Set<u32>(0x46e8, gb.flags_value);
                t.Set<u8>(0x46ec, 1);
                local_158 = gb.flags_value;
                local_150 = gb.flags_value;
            }
        }
        if (gb.has_second) {
            t.Set<u64>(0x840, gb.v840);
        }
        if (!gb.has_mesh) {
            continue;
        }
        if (plan.mode == 1) { // (W4: the loop's mode 1 binding order, in its write order; see GBatch)
            if (gb.pair) {
                t.batch_owner = level.batch;
                t.Set<u64>(0x580, level.value_580);
                t.batch_owner = 0;
                t.Set<u64>(0x588, gb.m1_588);
                t.table_entry = gb.e590;
                t.Set<u64>(0x590, gb.v590);
                t.table_entry = gb.e588;
                t.Set<u64>(0x598, gb.m1_598);
                t.table_entry = 0;
                t.Set<u64>(0x68, 0);
            } else {
                t.Set<u64>(0x70, gb.m1_70);
                t.Set<u64>(0x78, gb.m1_78);
                t.Set<u32>(0x170, gb.m1_170);
                t.Set<u32>(0x174, gb.m1_174);
                t.Set<u64>(0x1f0, 0);
                t.batch_owner = level.batch;
                t.Set<u64>(0x580, level.value_580);
                t.batch_owner = 0;
                t.Set<u64>(0x588, gb.m1_588);
            }
            t.batch_owner = level.batch;
            t.Set<u64>(0x58, level.view_58);
            t.batch_owner = 0;
            t.Set<u64>(0x60, 0x39);
        } else {
            t.batch_owner = level.batch;
            t.Set<u64>(0x580, level.value_580);
            t.batch_owner = 0;
        }
        if (plan.mode == 1) {
            // (bound above: no instance group bind in mode 1)
        } else if (!level.group) {
            t.Set<u64>(0x68, 0);
            t.batch_owner = level.batch;
            t.Set<u64>(0x58, level.view_58);
            t.batch_owner = 0;
            t.Set<u64>(0x60, 0x39);
            if (gb.pair) {
                t.Set<u64>(0x580, level.value_580);
                t.table_entry = gb.e588;
                t.Set<u64>(0x588, gb.v588);
                t.table_entry = gb.e590;
                t.Set<u64>(0x590, gb.v590);
                t.table_entry = 0;
            }
        } else {
            if (level.only_580) {
                continue;
            }
            if (t.worker && !ParRealBuffers()) {
                if (!GroupBindWorker(t, level)) {
                    ++t.group_fail;
                    t.refused += level.step_count;
                    continue;
                }
            } else if (Timed(CallId::GroupBind, [&] { return GroupBindNative(t, level); })) {
                // done natively
            } else if (t.live) {
                Timed(CallId::GroupBind, [&] { reinterpret_cast<GuestGroupBind>(Global(FunctionGroupBind))(level.inner, level.group_object, 0); });
            } else {
                t.Set<u64>(0x70, level.g70);
                t.Set<u64>(0x78, level.g78);
                t.Set<u32>(0x170, level.g170);
                t.Set<u32>(0x174, level.g174);
                t.Set<u64>(0x1f0, 0);
                if (level.g340_set) {
                    t.Set<u64>(0x340, level.g340);
                }
                t.Put(0x800, level.gtable.data(), level.table_dwords * 8);
            }
            t.Set<u64>(0x68, gb.v68_group);
            t.batch_owner = level.batch;
            t.Set<u64>(0x58, level.view_58);
            t.batch_owner = 0;
            t.Set<u64>(0x60, 0x39);
        }
        if (t.moved_check != nullptr) { // P2 census: did the engine's thread move this batch's data after the hand-over?
            if (const auto it = t.moved_check->find(level.batch); it != t.moved_check->end()) {
                ++t.moved_checked;
                const u64 obj = level.pass_object_288;
                const u64 cb = obj != 0 ? (u64{R<u32>(obj + 0x60)} | u64{R<u32>(obj + 0x64) & 0xffu} << 32) : 0;
                const u64 view = level.value_580;
                const u64 vb = view != 0 && R<u64>(view + 0x30) != 0 ? R<u64>(R<u64>(view + 0x30) + 0x30) : 0;
                t.moved_cb += cb != it->second.first;
                t.moved_vb += vb != it->second.second;
            }
        }
        // FUN_01c932d0
        t.batch_owner = level.batch;
        t.Set<u64>(0x288, level.pass_object_288);
        t.Set<u64>(0x308, level.pass_object_288);
        t.batch_owner = 0;
        for (u32 i = level.table_count; i-- > 0;) {
            t.table_entry = level.table_entry[i];
            t.Set<u64>(0x6c0 + level.table[i].first * 8, level.table[i].second);
            t.table_entry = 0;
        }
        for (u32 s = level.first_step; s < level.first_step + level.step_count; ++s) {
            const GStep& step = plan.steps[s];
            t.c8_step = s; // (C8d verify: the step the observer pairs this draw by)
            t.step_failed = false;
            Timed(CallId::ResourceSet, [&] { ResourceSetStep(t, rd, step.material, 0, true); });
            const bool raster = (R<u32>(step.material + 0xd4) & 0x26) != 0;
            if (raster != raster_flag) {
                raster_flag = raster;
                const u64 object = R<u64>(rd + (raster ? 0x3bf8 : 0x3bf0));
                if (t.Get<u64>(0x46c8) != object) {
                    t.Set<u64>(0x46c8, object);
                    t.Set<u8>(0x46d8, 1);
                }
            }
            SetShader(t, 0x4698, R<u64>(step.variant + 8), 1);
            SetShader(t, 0x4690, R<u64>(step.variant + 0x18), 2);
            t.slot_material = step.material;
            BindMaterial(t, step.material);
            t.slot_material = 0;
            const s32 triangles = R<s32>(step.record + 0x14);
            if (t.worker && t.step_failed) {
                ++t.refused;
                continue;
            }
            if (level.group) {
                IssueDraw(t, 1, level.indirect_buffer, u64{step.index} * 0xd8);
            } else {
                IssueDraw(t, 0, static_cast<u32>(triangles * 3), R<u32>(step.record + 0x10));
            }
            if (t.worker) {
                ++t.draws;
                t.triangles += triangles;
            } else if (t.live) {
                W<s32>(rd + 0x10, R<s32>(rd + 0x10) + 1);
                W<s32>(rd + 0x14, R<s32>(rd + 0x14) + triangles);
            } else {
                ++t.draws;
                t.triangles += triangles;
            }
        }
        if (level.group || gb.m1_tail) { // (W4: mode 1 runs the loop's group tail for a batch with a group too)
            const std::array<u8, 0x30> zeros{};
            t.Put(0x70, zeros.data(), 16);
            t.Set<u64>(0x170, 0);
            t.Set<u64>(0x1f0, 0);
            t.Set<u64>(0x340, 0);
            t.Put(0x800, zeros.data(), 0x30);
        }
    }
    // epilogue: memset(ctx + 0x580, 0, 0x400), memset(ctx + 0x980, 0, 0x400)
    {
        const std::array<u8, 0x400> zeros{};
        t.Put(0x580, zeros.data(), 0x400);
        t.Put(0x980, zeros.data(), 0x400);
    }
    const u64 object = R<u64>(rd + 0x3bf0);
    if (t.Get<u64>(0x46c8) != object) {
        t.Set<u64>(0x46c8, object);
        t.Set<u8>(0x46d8, 1);
    }
    t.Set<u64>(0x46e0, plan.v_3c28);
    t.Set<u32>(0x46e8, local_150);
    t.Set<u8>(0x46ec, 1);
}

struct GConfig {
    bool on{false};
};
const GConfig& GCfg() {
    static const GConfig config = [] {
        GConfig c;
        const char* e = std::getenv("TLG_GBUFFER_GEN");
        // under TLG_VKB: on for the G-buffer workers; without TLG_VKB: default on since 2026-10-27 (the owner's play test); TLG_GBUFFER_GEN=0 turns it off
        c.on = e != nullptr ? *e != '0' : (GeneratorsDefaultOn() || ParGbufferSwitch());
        return c;
    }();
    return config;
}

struct GStats {
    ViewStats v;
    std::map<u32, u64> arguments; // mode * 1000 + query mode -> passes
    u64 eligible{0};
};
GStats& GS() {
    static GStats stats;
    return stats;
}

// ------------------------------------------------------------------------------------------------------------------------------- the forward loop (N6.7)
// RenderDev_DrawForwardPass(renderDev, a1, a2, list, mode), ghidra 0x01c779a0. Batches with an instance group are skipped by the loop; the others are drawn plain. The variant of every
// primitive is found or created by the engine's own FUN_01c822c0 (called here, in both the live run and the verify run's shadow, so there is no key table). Live census: mode 0, no
// special entries, material + 0x158 == 0, the first table entry never a valid object.

constexpr u64 ForwardBegin = 0x01c779a0, ForwardEnd = 0x01c782a0;
constexpr u64 ForwardIndexedSite = 0x01c7819d;
constexpr u64 FunctionForwardPrologue = 0x01c710f0; // FUN_01c710f0(renderDev, a1, a2, mode)
constexpr u64 FunctionFindVariant = 0x01c822c0;     // FUN_01c822c0(renderDev + 1000, material, flags, 0, mesh word, &token, 0) -> variant or 0
std::atomic<u64> last_forward_ctx{0}; // study: the device context seen by the forward generator (the report lists its vtable)
// FUN_01c822c0: the engine's variant search (cache lists under its lock, creation). A native answer from `material + 0x1d0` was removed 2026-11-06 (off by default).
u64 FindVariant(u64 cache, u64 material, u32 flags, u32 flags2, u32 mesh_word, u32* token) {
    return reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u32, u32, u32, void*, u64)>(Global(FunctionFindVariant))(cache, material, flags, flags2, mesh_word, token, 0);
}
constexpr u64 FunctionHandleFree = 0x01e45a60;      // FUN_01e45a60(handle): the last reference went
constexpr u64 HandleRefTable = 0x02716240;          // DAT_02716240: 0x20 bytes per handle, the reference count first

void HandleRefInc(u64 handle) {
    reinterpret_cast<std::atomic<s32>*>(Global(HandleRefTable) + handle * 0x20)->fetch_add(1);
}
void HandleRefDec(u64 handle) {
    if (reinterpret_cast<std::atomic<s32>*>(Global(HandleRefTable) + handle * 0x20)->fetch_sub(1) == 1) {
        Timed(CallId::HandleFree, [&] { reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(FunctionHandleFree))(handle); });
    }
}

// A3: FUN_01c92f30(renderDev + 0x2910, ctx, material, special), the per primitive resource set, read off the decompilation (stages/a3-engine-functions.md). `TLG_GEN_NATIVE_LEAF=4`
// makes it natively for a primitive without a special entry, with the constant buffer of the matrices updated the way the context's UpdateSubresource (vtable + 0xd0,
// FUN_02480f90) does it for the dynamic buffer kind; any other shape runs the engine's function. In the verify run's shadow the effects on the device (the matrices block, the
// buffer's descriptor and ring block) cannot be applied: the shadow computes the expected bytes, the first draw after the call compares them with what the engine's loop left
// (`NoteLoopDraw`), and a pass with a special entry is not modelled in the shadow at all (as before).
constexpr u64 FunctionAllocFrameGarlic = 0x02476350; // JsDevice_AllocFrameGarlic(allocator, size, align)
constexpr u64 GlobalDeviceHolder = 0x06b03558;       // DAT_06b03558: holder of the frame allocator (+ 0x10238)
u64 RenderDataOf(u64 render_device, u64 object);
struct RsStatsT {
    std::atomic<u64> native{}, engine_special{}, engine_shape{}, compared{}, differing{};
};
RsStatsT& RsStats() {
    static RsStatsT stats;
    return stats;
}
bool NativeResourceSetOn() {
    static const bool on = [] {
        const char* e = std::getenv("TLG_GEN_NATIVE_LEAF");
        return e != nullptr && *e != 0 && std::atoi(e) >= 4;
    }();
    return on;
}
/// debug (TLG_VKB_PAR_REAL_BUFFERS=1, only with TLG_VKB_PAR_INLINE=1): the worker's matrices / instance data go into the engine's real buffer objects, as the serial path
bool ParRealBuffers() {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_PAR_REAL_BUFFERS"); return e != nullptr && e[0] == '1'; }();
    return on;
}
/// P1b: the worker's pieces of its ring block (256 byte aligned; null when the block is used up: the caller leaves the draw out)
constexpr u32 ParStageBytes = 4096;
constexpr u32 ParCloneBytes = 0x200;
u8* WorkerAlloc(Target& t, u64 size) {
    const u64 at = (t.arena_used + 255) & ~u64{255};
    t.arena_need = std::max(t.arena_need, at + size);
    if (t.ring == nullptr || at + size > t.arena_size) {
        t.arena_used = at + size;
        return nullptr;
    }
    t.arena_used = at + size;
    return t.ring + at;
}
/// What the context's UpdateSubresource of a dynamic buffer writes into the buffer object (the descriptor's address and size, the stamp, a new version)
void WriteRename(u64 object, u64 address, u32 size, u32 stamp) {
    const u64 holder = R<u64>(Global(GlobalDeviceHolder));
    W<u32>(object + 0x2c, stamp);
    W<u32>(object + 0x60, static_cast<u32>(address));
    W<u32>(object + 0x64, static_cast<u32>(address >> 32) & 0xfffu | 0x100000u);
    W<u32>(object + 0x6c, 0x20077facu);
    W<u32>(object + 0x68, (size + 0xfu) >> 4);
    W<s64>(object + 0x160, reinterpret_cast<std::atomic<s64>*>(holder + 0x302a0)->fetch_add(1));
}
void C8LeafVerifyRs(Target& t, u64 rd, u64 material, u64 special);
void ResourceSetStep(Target& t, u64 rd, u64 material, u64 special, bool shadow_ok) {
    const u64 rd2910 = rd + 0x2910;
    const auto engine = [&] {
        ++t.engine_rs; // (C8e: an adapter of a native Z instance)
        reinterpret_cast<GuestBind>(Global(FunctionBindResources))(rd2910, reinterpret_cast<u64>(t.base), material, special);
    };
    if (t.c8_leaf_verify && t.live && !t.worker && !NativeResourceSetOn()) {
        C8LeafVerifyRs(t, rd, material, special); // (C8 native leaves, verify: the native leaf over a copy, then the engine's, compared)
        return;
    }
    // C8 special entries: the C8 leaf (dry decision, native leaves, leaf verify's copy) models a special-entry bind of the known class; workers and
    // TLG_GEN_NATIVE_LEAF keep the engine's
    const bool special_native = special != 0 && C8SpecialOn() && !t.worker && ((t.c8_model_rs && !t.live) || t.c8_native_leaves) &&
                                R<u64>(special) - NativeDraw::ImageBase() + 0x1000000 == SpecialEntryClass;
    const bool native = ((NativeResourceSetOn() || t.worker || (t.c8_model_rs && !t.live) || t.c8_native_leaves) && special == 0) || special_native;
    if (!native) {
        if (special != 0 && NativeResourceSetOn()) {
            RsStats().engine_special.fetch_add(1, std::memory_order_relaxed);
        }
        if (t.worker) {
            t.step_failed = true;
            ++t.rs_fail;
            return;
        }
        if (t.live) {
            engine();
        } else if (t.c8_model_rs) {
            t.c8_unmodelled = true; // (C8g: the engine's bind with a special entry: the dry copy does not get its words)
        }
        return;
    }
    if (!t.live && !shadow_ok && !t.c8_model_rs) { // (C8g: the dry decision models every step's bind, also in a pass with a special entry: the shadow verify's
        return;                                     // rule is not the decision's; without it, every step of such a pass kept the copy's stale tables)
    }
    if (special == 0 && !(R<s32>(material + 0x1bc) != 0 || R<u64>(material + 0x48) != 0)) { // (with a special entry the function always binds)
        RsStats().native.fetch_add(1, std::memory_order_relaxed); // the engine's function does nothing for this material
        return;
    }
    const u64 buffer = R<u64>(rd2910 + 0xef0);
    if (buffer == 0 || R<s32>(buffer + 0x124) != 1 || (R<u8>(buffer + 0x188) & 4) == 0 || R<u32>(buffer + 0x180) < 112) {
        RsStats().engine_shape.fetch_add(1, std::memory_order_relaxed);
        if (t.worker) {
            t.step_failed = true;
            ++t.rs_fail;
            return;
        }
        if (t.live) {
            engine();
        } else if (t.c8_model_rs) {
            t.c8_unmodelled = true; // (C8g: the engine's bind of a buffer of another shape: not modelled)
        }
        return;
    }
    const u64 table = R<u64>(Global(GlobalObjectTable));
    const u64 list = R<u64>(R<u64>(Global(GlobalContext)) + 0x38);
    std::array<u64, 8> slot;
    slot.fill(RenderDataOf(table, R<u64>(list + 0x30)));
    u32 n = 0;
    std::array<u8, 112> matrices{};
    u32 mask = 0;
    bool from_special = false;
    if (special != 0) {
        // FUN_01c92f30 L46-47 (special entry): the entry's virtual + 0x58(entry, {block, texture table}, material, 0) fills the staging block (renderDev + 0x3790;
        // the dry run: its own copy of it) and the eight textures (pre-filled with the default, as the engine's local table); nonzero: the stage mask, and the
        // material's own matrices and textures are not read. Zero: the material's path below, as the engine's.
        thread_local std::vector<u8> own;
        u8* block = reinterpret_cast<u8*>(rd2910 + 0xe80);
        const u32 bytes = R<u32>(buffer + 0x180);
        if (!t.live) {
            own.assign(std::max<u32>(bytes, 0x1000), 0);
            std::memcpy(own.data(), block, bytes);
            block = own.data();
        }
        struct {
            u64 block, textures;
        } args{reinterpret_cast<u64>(block), reinterpret_cast<u64>(slot.data())};
        u32 r = 0;
        if (C8SpecialTableNative(special)) {
            ++t.special_table_native; // (C8r: the virtual's native leaf, bit-exact offline against the engine's code)
            r = C8SpecialTableCall(special, reinterpret_cast<u64>(&args), material, 0);
        } else {
            ++t.special_table;
            t_c8_special_dry_calls += t.live ? 0u : 1u;
            r = reinterpret_cast<u32(PS4_SYSV_ABI*)(u64, void*, u64, u64)>(R<u64>(R<u64>(special) + 0x58))(special, &args, material, 0);
        }
        if (r != 0) {
            from_special = true;
            mask = r;
            if (!t.live) {
                t.rs_special = true;
                t.rs_block.assign(block, block + bytes);
            }
        }
    }
    if (!from_special) {
        // the matrices: up to seven 16 byte entries from the material into the block at renderDev + 0x3790 (the shadow keeps its own copy)
        n = std::min<u32>(7, R<u32>(material + 0x180));
        if (n != 0) {
            std::memcpy(matrices.data(), reinterpret_cast<const void*>(R<u64>(material + 0x178)), n * 16);
        }
        // the textures: the material's list is read under its spin lock
        auto* lock = reinterpret_cast<std::atomic<s32>*>(material + 0x1a4);
        for (;;) {
            s32 expected = 0;
            if (lock->compare_exchange_strong(expected, 1)) {
                break;
            }
            std::this_thread::yield();
        }
        const u32 count = std::min<u32>(8, R<u32>(material + 0x198));
        const u64 entries = R<u64>(material + 400);
        for (u32 i = 0; i < count; ++i) {
            u64 data = RenderDataOf(table, R<u64>(entries + u64{i} * 8));
            if (data == 0) {
                data = RenderDataOf(table, R<u64>(list + 0x38));
            }
            slot[i] = data;
        }
        {
            s32 expected = 1;
            lock->compare_exchange_strong(expected, 0);
        }
        mask = R<u32>(material + 0x170);
    }
    if (t.worker && t_par_lookup_failed) {
        t_par_lookup_failed = false;
        t.step_failed = true;
        ++t.rs_fail;
        return;
    }
    if ((mask & 1) != 0) {
        for (u32 i = 0; i < 8; ++i) {
            t.Set<u64>(0xa40 + i * 8, slot[i]);
        }
    }
    if ((mask & 2) != 0) {
        for (u32 i = 0; i < 8; ++i) {
            t.Set<u64>(0x740 + i * 8, slot[i]);
        }
    }
    const u32 size = R<u32>(buffer + 0x180);
    static const bool real_rs = [] { const char* e = std::getenv("TLG_VKB_PAR_REAL_RS"); return e != nullptr && e[0] == '1'; }(); // debug, inline only
    if (t.worker && !ParRealBuffers() && !real_rs) {
        // P1b: the same into the worker's own copies: its staging block, a piece of its ring block, its copy of the buffer object (the engine's thread keeps renaming the real one)
        u8* block = size <= ParStageBytes && t.rs_clone != nullptr ? WorkerAlloc(t, size) : nullptr;
        if (block == nullptr) {
            t.step_failed = true;
            ++t.rs_fail;
            return;
        }
        if (n != 0) {
            std::memcpy(t.rs_stage, matrices.data(), n * 16);
        }
        std::memcpy(block, t.rs_stage, size);
        const u64 clone = reinterpret_cast<u64>(t.rs_clone);
        WriteRename(clone, reinterpret_cast<u64>(block), size, t.Get<u32>(0x47ac));
        t.Set<u64>(0x2e0, clone);
        t.Set<u64>(0x360, clone);
        RsStats().native.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (t.live) {
        // UpdateSubresource on the dynamic buffer: the whole block at renderDev + 0x3790 goes to a block of the frame ring, the buffer's descriptor points at it
        if (n != 0) {
            std::memcpy(reinterpret_cast<void*>(rd2910 + 0xe80), matrices.data(), n * 16);
        }
        W<u32>(buffer + 0x2c, t.Get<u32>(0x47ac));
        const u64 holder = R<u64>(Global(GlobalDeviceHolder));
        void* block = reinterpret_cast<void*>(reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64)>(Global(FunctionAllocFrameGarlic))(R<u64>(holder + 0x10238), size, 0x10));
        std::memcpy(block, reinterpret_cast<const void*>(rd2910 + 0xe80), size);
        const u64 address = reinterpret_cast<u64>(block);
        W<u32>(buffer + 0x60, static_cast<u32>(address));
        W<u32>(buffer + 0x64, static_cast<u32>(address >> 32) & 0xfffu | 0x100000u);
        W<u32>(buffer + 0x6c, 0x20077facu);
        W<u32>(buffer + 0x68, (size + 0xfu) >> 4);
        const s64 version = reinterpret_cast<std::atomic<s64>*>(holder + 0x302a0)->fetch_add(1);
        W<s64>(buffer + 0x160, version);
        ++t.native_rs;
    } else {
        t.rs_pending = true;
        t.rs_n = n;
        t.rs_size = size;
        t.rs_bytes = matrices;
    }
    t.Set<u64>(0x2e0, buffer);
    t.Set<u64>(0x360, buffer);
    RsStats().native.fetch_add(1, std::memory_order_relaxed);
}

// A3: FUN_01ee4e50(inner, group, view type), the instance group bind. The context words and the table are the values the scan already read (the shadow writes the same); what is
// left is the uploader: the staged instance data goes into the uploader's ring block, the node's buffer is updated like the context's UpdateSubresource does it for a dynamic
// buffer, and the double buffer index toggles. `TLG_GEN_NATIVE_LEAF=5`. A buffer of another shape runs the engine's function (returns false).
int LeafLevel() {
    static const int level = [] {
        const char* e = std::getenv("TLG_GEN_NATIVE_LEAF");
        return e != nullptr && *e != 0 ? std::atoi(e) : 0;
    }();
    return level;
}
struct GbStatsT {
    std::atomic<u64> native{}, engine_shape{}, compared{}, differing{};
};
GbStatsT& GbStats() {
    static GbStatsT stats;
    return stats;
}
bool GroupBindNative(Target& t, const BatchLevel& level) {
    if (LeafLevel() < 5 && !t.c8_native_leaves) {
        return false;
    }
    const u64 uploader = R<u64>(level.group_object + 0xf0);
    u64 node = 0, buffer = 0, value = 0, staged = 0;
    s32 staged_bytes = 0;
    if (uploader != 0) {
        node = R<u64>(uploader);
        buffer = R<u64>(node + 0x10);
        const s32 index = R<s32>(uploader + 0x28);
        value = R<u64>(uploader + 0x18 + static_cast<u64>(index & 1) * 8);
        staged = R<u64>(uploader + 8);
        staged_bytes = R<s32>(uploader + 0x10);
        if ((index != 0 && index != 1) || buffer == 0 || R<s32>(buffer + 0x124) != 1 || (R<u8>(buffer + 0x188) & 4) == 0 || R<u32>(buffer + 0x180) == 0 || staged_bytes < 0 ||
            level.g340 != buffer) {
            GbStats().engine_shape.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
    }
    t.Set<u64>(0x70, level.g70);
    t.Set<u64>(0x78, level.g78);
    t.Set<u32>(0x170, level.g170);
    t.Set<u32>(0x174, level.g174);
    t.Set<u64>(0x1f0, 0);
    if (uploader != 0) {
        if (t.live) {
            std::memcpy(reinterpret_cast<void*>(value), reinterpret_cast<const void*>(staged), static_cast<size_t>(staged_bytes));
            W<u64>(node, value);
            const u32 size = R<u32>(buffer + 0x180);
            W<u32>(buffer + 0x2c, t.Get<u32>(0x47ac));
            const u64 holder = R<u64>(Global(GlobalDeviceHolder));
            void* block = reinterpret_cast<void*>(reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64)>(Global(FunctionAllocFrameGarlic))(R<u64>(holder + 0x10238), size, 0x10));
            std::memcpy(block, reinterpret_cast<const void*>(value), size);
            const u64 address = reinterpret_cast<u64>(block);
            W<u32>(buffer + 0x60, static_cast<u32>(address));
            W<u32>(buffer + 0x64, static_cast<u32>(address >> 32) & 0xfffu | 0x100000u);
            W<u32>(buffer + 0x6c, 0x20077facu);
            W<u32>(buffer + 0x68, (size + 0xfu) >> 4);
            W<s64>(buffer + 0x160, reinterpret_cast<std::atomic<s64>*>(holder + 0x302a0)->fetch_add(1));
            W<u8>(uploader + 0x28, R<u8>(uploader + 0x28) ^ 1);
            ++t.native_group;
        } else {
            t.gb_buffer = buffer;
            t.gb_src = staged;
            t.gb_n = std::min<u32>(static_cast<u32>(staged_bytes), R<u32>(buffer + 0x180));
        }
        t.Set<u64>(0x340, level.g340);
    }
    t.Put(0x800, level.gtable.data(), level.table_dwords * 8);
    GbStats().native.fetch_add(1, std::memory_order_relaxed);
    return true;
}

/// P1b: FUN_01ee4e50 on the worker: the context words and the table as GroupBindNative writes them; the staged instance data goes straight into a piece of the worker's ring
/// block and the worker's copy of the node's buffer object points at it. The uploader's double buffer and node are the engine thread's (left as they are: they only stage CPU data).
bool GroupBindWorker(Target& t, const BatchLevel& level) {
    const u64 uploader = R<u64>(level.group_object + 0xf0);
    u64 buffer = 0, staged = 0, value = 0;
    s32 staged_bytes = 0;
    if (uploader != 0) {
        const u64 node = R<u64>(uploader);
        buffer = R<u64>(node + 0x10);
        const s32 index = R<s32>(uploader + 0x28);
        value = R<u64>(uploader + 0x18 + static_cast<u64>(index & 1) * 8);
        staged = R<u64>(uploader + 8);
        staged_bytes = R<s32>(uploader + 0x10);
        if ((index != 0 && index != 1) || buffer == 0 || R<s32>(buffer + 0x124) != 1 || (R<u8>(buffer + 0x188) & 4) == 0 || R<u32>(buffer + 0x180) == 0 || staged_bytes < 0 ||
            level.g340 != buffer || t.group_clone == nullptr) {
            return false;
        }
    }
    t.Set<u64>(0x70, level.g70);
    t.Set<u64>(0x78, level.g78);
    t.Set<u32>(0x170, level.g170);
    t.Set<u32>(0x174, level.g174);
    t.Set<u64>(0x1f0, 0);
    if (uploader != 0) {
        const u32 size = R<u32>(buffer + 0x180);
        u8* block = WorkerAlloc(t, size);
        if (block == nullptr) {
            return false;
        }
        const u32 from_staged = std::min<u32>(static_cast<u32>(staged_bytes), size);
        std::memcpy(block, reinterpret_cast<const void*>(staged), from_staged);
        if (from_staged < size && value != 0) {
            std::memcpy(block + from_staged, reinterpret_cast<const void*>(value + from_staged), size - from_staged); // (the rest of the engine's half, as its copy takes it)
        }
        std::memcpy(t.group_clone, reinterpret_cast<const void*>(buffer), ParCloneBytes);
        const u64 clone = reinterpret_cast<u64>(t.group_clone);
        WriteRename(clone, reinterpret_cast<u64>(block), size, t.Get<u32>(0x47ac));
        t.Set<u64>(0x340, clone);
    }
    t.Put(0x800, level.gtable.data(), level.table_dwords * 8);
    return true;
}

// A3: FUN_0198c730, the special entry's virtual +0x48 (forward pass): the handle token and its reference count. The case with the static VERTEX_MODIFIER handle already created
// is answered natively (`TLG_GEN_NATIVE_LEAF=5`); the first use (the function-static guard still clear) is the engine's.
bool SpecialTokenNative(u32* out, u64 special, u64 material);

// A3: FUN_01c710f0 and FUN_01c70cc0 (the forward prologue), read off the decompilation (documents/tlg/native plan/stages/a3-engine-functions.md). `TLG_GEN_NATIVE_LEAF=2`
// (the lookup too): the prologue is made natively, in the live run and in the verify run's shadow. The shadow cannot take a block from the frame ring: it builds the block in
// `Verify::forward_block` and the first draw of the engine's loop compares it with the block the engine's prologue put in the ring (`NoteLoopDraw`).
bool NativePrologueOn() {
    static const bool on = [] {
        const char* e = std::getenv("TLG_GEN_NATIVE_LEAF");
        return e != nullptr && *e != 0 && std::atoi(e) >= 2;
    }();
    return on;
}
u64 RenderDataOf(u64 render_device, u64 object) {
    const u64 data = object != 0 ? HandleLookup(render_device, object) : 0;
    return data != 0 ? R<u64>(data + 0x48) : 0;
}
/// FUN_01c70cc0(renderDev, ctx, 0, desc): ten render targets -> ctx + 0xac0 .. 0xb08.
void TargetSlotsNative(Target& t, u64 rd, u64 desc) {
    const u64 list = R<u64>(R<u64>(Global(GlobalContext)) + 0x38); // DAT_069a1b40 holds the pointer
    const u32 count = R<u32>(list + 0x88);
    const u64 array = R<u64>(list + 0x80);
    std::array<u64, 10> slot{};
    for (u32 i = 0; i < 10; ++i) {
        slot[i] = RenderDataOf(rd, i < count ? R<u64>(array + u64{i} * 8) : 0);
    }
    if (const u64 d = R<u64>(desc + 0x458); d != 0 && R<s32>(d + 0x270) == 3 && R<s32>(d + 0x258) == 7) {
        const u64 colour = R<u64>(d + 0x250), depth = R<u64>(d + 0x268);
        for (u32 i = 0; i < 7; ++i) {
            slot[i] = RenderDataOf(rd, R<u64>(colour + u64{i} * 8));
        }
        for (u32 i = 0; i < 3; ++i) {
            slot[7 + i] = RenderDataOf(rd, R<u64>(depth + u64{i} * 8));
        }
    }
    for (u32 i = 0; i < 10; ++i) {
        t.Set<u64>(0xac0 + i * 8, slot[i]);
    }
}
/// FUN_01c710f0(renderDev, a1, a2, mode).
void ForwardPrologueNative(Target& t, u64 rd, u64 a1, u64 a2, u32 mode) {
    Leaf().prologue_native.fetch_add(1, std::memory_order_relaxed);
    TargetSlotsNative(t, rd, a2);
    const u64 second = mode == 2 ? 1 : 0;
    t.Set<u64>(0xa80, R<u64>(R<u64>(R<u64>(a1 + 0x20) + 0x20) + 0x48));
    t.Set<u64>(0xa88, R<u64>(rd + 0x4448));
    t.Set<u64>(0xa90, R<u64>(rd + 0x4458));
    t.Set<u64>(0xa98, R<u64>(R<u64>(a1 + 0x38) + 0x18));
    t.Set<u64>(0xaa0, R<u64>(rd + 0x87e8 + second * 0x28));
    t.Set<u64>(0xaa8, R<u64>(rd + 0x4460 + second * 8));
    t.Set<u64>(0xab0, R<u64>(R<u64>(a1 + 0x38) + 0x38 + second * 8));
    const u64 target_desc = R<u64>(a2 + 0x448);
    const u64 object5 = R<u64>(target_desc + 0x240), object6 = R<u64>(target_desc + 0x248);
    const u64 data5 = RenderDataOf(rd, object5), data6 = RenderDataOf(rd, object6);
    std::array<u8, 0x340> local{};
    u8* block = local.data();
    if (t.live) {
        const u64 holder = R<u64>(Global(GlobalDeviceHolder));
        block = reinterpret_cast<u8*>(reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64)>(Global(FunctionAllocFrameGarlic))(R<u64>(holder + 0x10238), 0x340, 4));
    }
    std::memcpy(block, reinterpret_cast<const void*>(rd + 0x2910), 0x2b0);
    std::memcpy(block + 0x2b0, reinterpret_cast<const void*>(rd + 0x2dc0), 0x50);
    if (data5 != 0) {
        std::memcpy(block + 0x300, reinterpret_cast<const void*>(data5 + 0x58), 0x20);
    } else {
        std::memset(block + 0x300, 0, 0x20);
    }
    if (data6 != 0) {
        std::memcpy(block + 0x320, reinterpret_cast<const void*>(data6 + 0x58), 0x20);
    } else {
        std::memset(block + 0x320, 0, 0x20);
    }
    if (t.Get<u32>(0x13088) < 2) {
        t.Set<u32>(0x13088, 2);
    }
    if (t.Get<u32>(0x13060) < 2) {
        t.Set<u32>(0x13060, 2);
    }
    if (t.live) {
        t.Set<u64>(0x13070, reinterpret_cast<u64>(block));
        t.Set<u64>(0x13048, reinterpret_cast<u64>(block));
        ++t.native_prologue;
    } else if (t.c8_prologue_out != nullptr) {
        std::memcpy(t.c8_prologue_out, block, 0x340);
    }
    t.Set<u64>(0xa28, data5);
    t.Set<u64>(0xa30, data6);
    t.Set<u64>(0xbb0, 0);
    t.Set<u64>(0xbb8, R<u64>(rd + 0x87c0));
}

// ------------------------------------------------------------------------------------------------------------------------------- C8 native leaves: verify
// TLG_C8_NATIVE_LEAVES=1 with TLG_C8_MODE=verify|outcheck (zpass, forward): the verify run's live Generate / GenerateForward keeps the engine's leaves as the
// reference; before each one the native leaf runs over a copy of the context (dry: lookups by the worker rule, the ring blocks as expected bytes), and after it:
//   the context, every byte of the first 0x13100 (the forward prologue's two table pointers taken from the live side: the dry leaf has no ring block),
//   the device effects: resource set: the matrices at renderDev + 0x3790, CB 12's descriptor words (+0x60 / 0x64 / 0x68 / 0x6c), stamp, a new version, and
//   its ring block = the block at renderDev + 0x3790; group bind: the uploader's node and toggled index, the buffer's descriptor, stamp, version and its ring
//   block = the staged data over the uploader's half; forward prologue: its 0x340 byte block (ctx + 0x13070 = + 0x13048).
// A difference is counted (report "native_leaves" under /c8 zpass and forward) and enters the instance's records as a boundary entry (tag 0x3c, the reference
// carries the difference code, the candidate 0): the instance is a mismatch. A leaf the native side does not model (a special entry, another buffer shape, a
// texture not made yet) is counted not_modelled and not compared (the pilot calls the engine for it too, a counted adapter).
constexpr u32 C8LeafCtxBytes = 0x13100;
void C8LeafNote(Target& t, u32 leaf, u32 code);
u32 C8LeafCtxDiff(const u8* live, const u8* cand) {
    if (std::memcmp(live, cand, C8LeafCtxBytes) == 0) {
        return 0;
    }
    u32 at = 0;
    while (at + 4 <= C8LeafCtxBytes && std::memcmp(live + at, cand + at, 4) == 0) {
        at += 4;
    }
    return 0x80000000u | at;
}
void C8LeafDiffer(const char* leaf, const char* what, u32 at) {
    C8LeafVerifyStats& v = C8LeafV();
    const std::string key = fmt::format("{}:{}:{:#x}", leaf, what, at);
    std::scoped_lock lock{v.mutex};
    if (v.first_differs.size() < 64 || v.first_differs.contains(key)) {
        ++v.first_differs[key];
    }
}
/// The device side of a dynamic buffer the leaf renamed (UpdateSubresource's form): 0 as the native leaf writes it, else the first check that failed
u32 C8LeafBufferDiff(u64 buffer, u32 size, s64 version_before, u32 stamp, const void* expected) {
    if (buffer == 0) {
        return 1;
    }
    const u64 address = u64{R<u32>(buffer + 0x60)} | (u64{R<u32>(buffer + 0x64) & 0xfffu} << 32);
    if (R<u32>(buffer + 0x68) != (size + 0xfu) >> 4 || R<u32>(buffer + 0x6c) != 0x20077facu || (R<u32>(buffer + 0x64) & ~0xfffu) != 0x100000u) {
        return 2; // (the descriptor words)
    }
    if (R<u32>(buffer + 0x2c) != stamp) {
        return 3;
    }
    if (R<s64>(buffer + 0x160) == version_before) {
        return 4; // (no new version)
    }
    if (address == 0 || std::memcmp(reinterpret_cast<const void*>(address), expected, size) != 0) {
        return 5; // (the ring block's bytes)
    }
    return 0;
}
/// C8r leaf verify (verify's live run, TLG_C8_NATIVE_LEAVES=1 + TLG_C8_SPECIAL=1): the entry's virtual run twice from the same inputs, the native leaf and
/// the engine's, each into its own copy of the staging block and its own texture table (pre-filled with the default, as the bind does); the return value,
/// the block's first 0x50 bytes (what mode 0 writes) and the eight slots compared. The bind then calls the engine's a third time (the reference).
void C8LeafVerifyTable(u64 rd, u64 special, u64 material) {
    C8LeafVerifyStats& v = C8LeafV();
    const u64 rd2910 = rd + 0x2910;
    const u64 buffer = R<u64>(rd2910 + 0xef0);
    const u32 bytes = buffer != 0 ? std::min<u32>(R<u32>(buffer + 0x180), 0x1000) : 0x80;
    thread_local std::array<u8, 0x1000> block_n, block_e;
    std::memcpy(block_n.data(), reinterpret_cast<const void*>(rd2910 + 0xe80), bytes);
    std::memcpy(block_e.data(), reinterpret_cast<const void*>(rd2910 + 0xe80), bytes);
    const u64 table = R<u64>(Global(GlobalObjectTable));
    const u64 list = R<u64>(R<u64>(Global(GlobalContext)) + 0x38);
    std::array<u64, 8> tex_n, tex_e;
    tex_n.fill(RenderDataOf(table, R<u64>(list + 0x30)));
    tex_e = tex_n;
    struct {
        u64 block, textures;
    } out_n{reinterpret_cast<u64>(block_n.data()), reinterpret_cast<u64>(tex_n.data())}, out_e{reinterpret_cast<u64>(block_e.data()), reinterpret_cast<u64>(tex_e.data())};
    const u32 rn = C8SpecialTableCall(special, reinterpret_cast<u64>(&out_n), material, 0);
    const u32 re = reinterpret_cast<u32(PS4_SYSV_ABI*)(u64, void*, u64, u64)>(R<u64>(R<u64>(special) + 0x58))(special, &out_e, material, 0);
    v.table_compared.fetch_add(1, std::memory_order_relaxed);
    if (rn != re) {
        v.table_ret_differs.fetch_add(1, std::memory_order_relaxed);
        C8LeafDiffer("special_table", "ret", rn ^ re);
    }
    if (std::memcmp(block_n.data(), block_e.data(), std::min<u32>(bytes, 0x50)) != 0) {
        u32 at = 0;
        while (block_n[at] == block_e[at]) {
            ++at;
        }
        v.table_block_differs.fetch_add(1, std::memory_order_relaxed);
        C8LeafDiffer("special_table", "block", at);
    }
    if (tex_n != tex_e) {
        u32 at = 0;
        while (tex_n[at] == tex_e[at]) {
            ++at;
        }
        v.table_tex_differs.fetch_add(1, std::memory_order_relaxed);
        C8LeafDiffer("special_table", "slot", at);
    }
}
void C8LeafVerifyRs(Target& t, u64 rd, u64 material, u64 special) {
    C8LeafVerifyStats& v = C8LeafV();
    const u64 rd2910 = rd + 0x2910;
    thread_local std::vector<u8> copy;
    copy.assign(t.base, t.base + C8LeafCtxBytes);
    Target d;
    d.live = false;
    d.base = copy.data();
    d.c8_model_rs = true; // (ResourceSetStep's dry native branch; another shape sets c8_unmodelled)
    const bool was_worker = t_par_worker, was_failed = t_par_lookup_failed;
    t_par_worker = true;
    t_par_lookup_failed = false;
    ResourceSetStep(d, rd, material, special, true);
    const bool lookup_failed = t_par_lookup_failed;
    t_par_worker = was_worker;
    t_par_lookup_failed = was_failed;
    const u64 buffer = R<u64>(rd2910 + 0xef0);
    const s64 version_before = buffer != 0 ? R<s64>(buffer + 0x160) : 0;
    ++t.engine_rs;
    t.special_table += d.special_table; // (C8 special entries: the native leaf's call of the entry's virtual over the copy)
    if (special != 0 && C8SpecialTableNative(special)) {
        C8LeafVerifyTable(rd, special, material); // (C8r: the virtual itself, native against the engine's)
    }
    reinterpret_cast<GuestBind>(Global(FunctionBindResources))(rd2910, reinterpret_cast<u64>(t.base), material, special);
    if ((special != 0 && !C8SpecialOn()) || d.c8_unmodelled || lookup_failed) {
        v.rs_not_modelled.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    v.rs_compared.fetch_add(1, std::memory_order_relaxed);
    if (special != 0) {
        v.rs_special_compared.fetch_add(1, std::memory_order_relaxed);
        v.rs_special_table.fetch_add(d.rs_special ? 1 : 0, std::memory_order_relaxed);
    }
    u32 code = C8LeafCtxDiff(t.base, copy.data());
    if (code != 0) {
        v.rs_ctx_differs.fetch_add(1, std::memory_order_relaxed);
        C8LeafDiffer("resource_set", "ctx", code & 0x7fffffffu);
    } else if (d.rs_pending) {
        u32 dev = 0;
        if (d.rs_special && std::memcmp(d.rs_block.data(), reinterpret_cast<const void*>(rd2910 + 0xe80), d.rs_block.size()) != 0) {
            dev = 8; // (C8 special entries: the block the entry's virtual filled over the copy against the engine's)
        } else if (d.rs_n != 0 && std::memcmp(d.rs_bytes.data(), reinterpret_cast<const void*>(rd2910 + 0xe80), d.rs_n * 16) != 0) {
            dev = 6; // (the matrices block)
        } else if (R<u64>(rd2910 + 0xef0) != buffer) {
            dev = 7;
        } else {
            dev = C8LeafBufferDiff(buffer, d.rs_size, version_before, t.Get<u32>(0x47ac), reinterpret_cast<const void*>(rd2910 + 0xe80));
        }
        if (dev != 0) {
            code = 0x40000000u | dev;
            v.rs_device_differs.fetch_add(1, std::memory_order_relaxed);
            C8LeafDiffer("resource_set", "device", dev);
        }
    }
    if (special != 0 && code != 0) {
        v.rs_special_differs.fetch_add(1, std::memory_order_relaxed);
    }
    C8LeafNote(t, 1, code);
}
void C8LeafVerifyGb(Target& t, const BatchLevel& level, u64 view_type) {
    C8LeafVerifyStats& v = C8LeafV();
    thread_local std::vector<u8> copy, expected;
    copy.assign(t.base, t.base + C8LeafCtxBytes);
    Target d;
    d.live = false;
    d.base = copy.data();
    d.c8_native_leaves = true; // (GroupBindNative whatever TLG_GEN_NATIVE_LEAF says)
    bool modelled = GroupBindNative(d, level);
    const u64 uploader = R<u64>(level.group_object + 0xf0);
    u64 node = 0, buffer = 0, value = 0;
    s32 index = 0;
    u32 size = 0;
    s64 version_before = 0;
    if (modelled && uploader != 0) {
        node = R<u64>(uploader);
        buffer = R<u64>(node + 0x10);
        index = R<s32>(uploader + 0x28);
        value = R<u64>(uploader + 0x18 + static_cast<u64>(index & 1) * 8);
        size = R<u32>(buffer + 0x180);
        version_before = R<s64>(buffer + 0x160);
        const u64 staged = R<u64>(uploader + 8);
        const s32 staged_bytes = R<s32>(uploader + 0x10);
        if (value == 0 || (staged == 0 && staged_bytes != 0)) {
            modelled = false;
        } else {
            expected.assign(reinterpret_cast<const u8*>(value), reinterpret_cast<const u8*>(value) + size); // (the native leaf: staged -> the half, the half -> the ring)
            std::memcpy(expected.data(), reinterpret_cast<const void*>(staged), std::min<u32>(size, static_cast<u32>(staged_bytes)));
        }
    }
    reinterpret_cast<GuestGroupBind>(Global(FunctionGroupBind))(level.inner, level.group_object, view_type);
    if (!modelled) {
        v.gb_not_modelled.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    v.gb_compared.fetch_add(1, std::memory_order_relaxed);
    u32 code = C8LeafCtxDiff(t.base, copy.data());
    if (code != 0) {
        v.gb_ctx_differs.fetch_add(1, std::memory_order_relaxed);
        C8LeafDiffer("group_bind", "ctx", code & 0x7fffffffu);
    } else if (uploader != 0) {
        u32 dev = 0;
        if (R<u64>(node) != value) {
            dev = 6; // (the node's value)
        } else if (R<s32>(uploader + 0x28) != (index ^ 1)) {
            dev = 7; // (the double buffer index)
        } else if (R<u64>(node + 0x10) != buffer) {
            dev = 8;
        } else {
            dev = C8LeafBufferDiff(buffer, size, version_before, t.Get<u32>(0x47ac), expected.data());
        }
        if (dev != 0) {
            code = 0x40000000u | dev;
            v.gb_device_differs.fetch_add(1, std::memory_order_relaxed);
            C8LeafDiffer("group_bind", "device", dev);
        }
    }
    C8LeafNote(t, 2, code);
}
void C8LeafVerifyPrologue(Target& t, u64 rd, u64 a1, u64 a2, u32 mode) {
    C8LeafVerifyStats& v = C8LeafV();
    thread_local std::vector<u8> copy;
    copy.assign(t.base, t.base + C8LeafCtxBytes);
    std::array<u8, 0x340> block{};
    Target d;
    d.live = false;
    d.base = copy.data();
    d.c8_prologue_out = block.data();
    const bool was_worker = t_par_worker, was_failed = t_par_lookup_failed;
    t_par_worker = true;
    t_par_lookup_failed = false;
    ForwardPrologueNative(d, rd, a1, a2, mode);
    const bool lookup_failed = t_par_lookup_failed;
    t_par_worker = was_worker;
    t_par_lookup_failed = was_failed;
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Global(FunctionForwardPrologue))(rd, a1, a2, mode);
    if (lookup_failed) {
        v.pro_not_modelled.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    v.pro_compared.fetch_add(1, std::memory_order_relaxed);
    const u64 table = t.Get<u64>(0x13070);
    std::memcpy(copy.data() + 0x13070, t.base + 0x13070, 8); // (the ring block's address: the live side's)
    std::memcpy(copy.data() + 0x13048, t.base + 0x13048, 8);
    u32 code = C8LeafCtxDiff(t.base, copy.data());
    if (code != 0) {
        v.pro_ctx_differs.fetch_add(1, std::memory_order_relaxed);
        C8LeafDiffer("forward_prologue", "ctx", code & 0x7fffffffu);
    } else if (table == 0 || t.Get<u64>(0x13048) != table || std::memcmp(reinterpret_cast<const void*>(table), block.data(), block.size()) != 0) {
        code = 0x40000000u | (table == 0 || t.Get<u64>(0x13048) != table ? 1u : 5u);
        v.pro_block_differs.fetch_add(1, std::memory_order_relaxed);
        C8LeafDiffer("forward_prologue", "block", code & 0xffu);
    }
    C8LeafNote(t, 3, code);
}
nlohmann::json C8LeafReport() {
    C8LeafVerifyStats& v = C8LeafV();
    const auto g = [](const std::atomic<u64>& a) { return a.load(std::memory_order_relaxed); };
    nlohmann::json first = nlohmann::json::object();
    {
        std::scoped_lock lock{v.mutex};
        for (const auto& [k, n] : v.first_differs) {
            first[k] = n;
        }
    }
    return {{"switch_TLG_C8_NATIVE_LEAVES", C8NativeLeavesOn()}, {"switch_TLG_C8_SPECIAL", C8SpecialOn()},
            {"verify_resource_set_FUN_01c92f30", {{"compared", g(v.rs_compared)}, {"ctx_differs", g(v.rs_ctx_differs)}, {"device_differs", g(v.rs_device_differs)},
                                                   {"not_modelled", g(v.rs_not_modelled)}, {"special_compared", g(v.rs_special_compared)},
                                                   {"special_by_entry_table", g(v.rs_special_table)}, {"special_differs", g(v.rs_special_differs)}}},
            {"special_table_0198c800", {{"native_calls", c_special_table_native.load(std::memory_order_relaxed)}, {"verify_compared", g(v.table_compared)},
                                        {"verify_ret_differs", g(v.table_ret_differs)}, {"verify_block_differs", g(v.table_block_differs)},
                                        {"verify_slot_differs", g(v.table_tex_differs)}}},
            {"verify_group_bind_FUN_01ee4e50", {{"compared", g(v.gb_compared)}, {"ctx_differs", g(v.gb_ctx_differs)}, {"device_differs", g(v.gb_device_differs)},
                                                 {"not_modelled", g(v.gb_not_modelled)}}},
            {"verify_forward_prologue_FUN_01c710f0", {{"compared", g(v.pro_compared)}, {"ctx_differs", g(v.pro_ctx_differs)},
                                                       {"block_differs", g(v.pro_block_differs)}, {"not_modelled", g(v.pro_not_modelled)}}},
            {"verify_lookup_FUN_01c59060", {{"compared", g(v.lookup_compared)}, {"differs", g(v.lookup_differs)}, {"engine_only", g(v.lookup_engine_only)}}},
            {"first_differs", first}};
}

constexpr u64 GlobalModifierGuard = 0x06888938, GlobalModifierHandle = 0x06888940; // DAT_06888938 / DAT_06888940: the function-static VERTEX_MODIFIER handle
bool SpecialTokenNative(u32* out, u64 special, u64 material) {
    if (LeafLevel() < 5) {
        return false;
    }
    if (R<u64>(special + 0x40) == 0) {
        out[0] = R<u32>(material + 0x1bc);
    } else if (R<u8>(Global(GlobalModifierGuard)) != 0) {
        out[0] = R<u32>(Global(GlobalModifierHandle));
    } else {
        return false;
    }
    HandleRefInc(out[0]);
    return true;
}

struct FBatch {
    BatchLevel level;
    u64 batch{};
    bool has_second{false};
    u64 v840{0};
    bool valid_first{false}; // the mesh's first table entry is a valid object (the other branch of the loop)
    u64 view_g70{0};
    u32 view_g170{0};
    u32 mesh_word{0}, base_vertex{0};
    u32 variant_flags{0};
    u64 special{0}; // batch + 0x48 (class 0x26dbfc8)
};

struct FStep {
    u64 record{}, material{};
};

struct FPlan {
    bool scanned{false};
    std::vector<const char*> reasons;
    u64 render_device{0}, ctx{0}, a1{0}, a2{0};
    u32 mode{0};
    u64 v_3ca8{0}, v_3d90{0};
    std::vector<FBatch> batches;
    std::vector<FStep> steps;
    bool Ok() const { return scanned && reasons.empty(); }
    void Decline(const char* r) {
        for (const char* x : reasons) {
            if (x == r) {
                return;
            }
        }
        reasons.push_back(r);
    }
};

struct FScanArgs {
    FPlan* plan;
    u64 list;
};

void ScanForwardPass(FScanArgs& a) {
    FPlan& plan = *a.plan;
    const u64 rd = plan.render_device;
    plan.ctx = R<u64>(rd + 0x2d8);
    if (plan.ctx == 0 || a.list == 0) {
        plan.Decline("no list or no device context");
        return;
    }
    for (const u32 offset : {0x4698u, 0x4690u}) {
        if (const u64 shader = R<u64>(plan.ctx + offset); shader != 0 && R<s64>(shader + 8) <= 1) {
            plan.Decline("the context holds a shader with a single reference (releasing it destroys it)");
        }
    }
    plan.v_3ca8 = R<u64>(rd + 0x3ca8);
    plan.v_3d90 = R<u64>(rd + 0x3d90);
    const u32 base_flags = plan.mode == 2 ? 0x10000010u : 0x10000000u;
    const u64 context_global = R<u64>(Global(GlobalContext));
    const u64 default_object = R<u64>(R<u64>(context_global + 0x38) + 0x20);
    const u64 batch_array = R<u64>(a.list);
    const u32 batch_count = R<u32>(a.list + 8);
    if (batch_count != 0 && (batch_array == 0 || batch_count > 100000)) {
        plan.Decline("batch list unreadable");
        return;
    }
    for (u32 b = 0; b < batch_count; ++b) {
        const u64 batch = R<u64>(batch_array + u64{b} * 8);
        if (batch == 0) {
            plan.Decline("null batch");
            continue;
        }
        if (R<u64>(batch + 0x38) != 0) {
            continue; // the forward loop leaves batches with an instance group alone
        }
        const u64 mesh = R<u64>(batch + 0x20);
        if (mesh == 0) {
            continue;
        }
        FBatch fb;
        fb.batch = batch;
        fb.variant_flags = base_flags;
        if (const u64 special = R<u64>(batch + 0x48); special != 0) {
            if (R<u64>(special) - NativeDraw::ImageBase() + 0x1000000 != 0x26dbfc8) {
                plan.Decline("batch with a special entry of an unknown class");
                continue;
            }
            fb.special = special;
            fb.variant_flags |= 0x40;
        }
        const u64 render_data = R<u64>(mesh + 0x38);
        if (render_data == 0 || R<u64>(render_data + 0x20) == 0) {
            plan.Decline("mesh render data not created yet (the loop creates it at first use)");
            continue;
        }
        if (const u64 second = R<u64>(batch + 0x28); second != 0) {
            const u64 second_data = R<u64>(second + 0x38);
            if (second_data == 0 || R<u64>(second_data + 0x20) == 0) {
                plan.Decline("second render data not created yet");
                continue;
            }
            fb.has_second = true;
            fb.variant_flags |= 0x80000000u;
            fb.v840 = R<u64>(R<u64>(R<u64>(R<u64>(second_data + 0x20) + 0x48) + 0x38) + 0x28);
        }
        FillBatchLevel(fb.level, batch, default_object);
        const u64 inner = fb.level.inner;
        {
            const u32 count = R<u32>(inner + 0x68);
            const u64 first = count != 0 ? R<u64>(R<u64>(inner + 0x60)) : 0;
            fb.valid_first = count != 0 && first != default_object && first != 0 && R<u64>(first + 0x38) != 0;
            if (fb.valid_first) {
                fb.variant_flags |= 0x100;
            } else {
                const u64 view_object = R<u64>(R<u64>(inner + 0x48) + 0x38);
                fb.view_g70 = R<u64>(view_object + 0x20);
                fb.view_g170 = R<u32>(view_object + 0x40);
            }
        }
        fb.mesh_word = R<u32>(mesh + 0x78);
        fb.base_vertex = R<u32>(batch + 0x60);
        fb.level.first_step = static_cast<u32>(plan.steps.size());
        const u16 prim_count = R<u16>(batch + 100);
        const u64 prim_array = R<u64>(batch + 0x58);
        for (u32 p = 0; p < prim_count; ++p) {
            const u64 record = prim_array + u64{p} * 0x38;
            FStep step;
            step.record = record;
            step.material = R<u64>(record + 0x18);
            const u32 selector = R<u32>(step.material + 0x158);
            if (selector > 3) {
                plan.Decline("material + 0x158 above 3");
                continue;
            }
            const u64 object = R<u64>(step.material + 0x38);
            if (object == 0) {
                plan.Decline("material without a render object");
                continue;
            }
            const u32 count_a = R<u32>(object + 0x4f8), count_b = R<u32>(object + 0x4e8);
            if ((R<u64>(object + 0x4f0) != 0 && (count_a == 0 || count_a > 62)) || (R<u64>(object + 0x4e0) != 0 && (count_b == 0 || count_b > 72)) || (R<u64>(object + 0x440) & 0xffffffffull) >= 64) {
                plan.Decline("material with a resource count or slot index the engine asserts on");
                continue;
            }
            plan.steps.push_back(step);
        }
        fb.level.step_count = static_cast<u32>(plan.steps.size()) - fb.level.first_step;
        plan.batches.push_back(fb);
    }
    plan.scanned = true;
}

void GenerateForward(Target& t, const FPlan& plan) {
    const u64 rd = plan.render_device;
    const bool pure_pass = std::none_of(plan.batches.begin(), plan.batches.end(), [](const FBatch& b) { return b.special != 0; });
    if (t.Get<u32>(0x4480) != 4) {
        t.Set<u32>(0x4480, 4);
        t.Or8(0x447c, 1);
    }
    if ((NativePrologueOn() || (t.c8_model_rs && !t.live) || t.c8_native_leaves) && R<u64>(rd + 0x2d8) == plan.ctx) { // (C8g: the dry decision run models it natively)
        Timed(CallId::ForwardPrologue, [&] { ForwardPrologueNative(t, rd, plan.a1, plan.a2, plan.mode); });
    } else if (t.live && t.c8_leaf_verify && !t.worker && R<u64>(rd + 0x2d8) == plan.ctx) {
        ++t.engine_prologue; // (C8 native leaves, verify: the native prologue over a copy, then the engine's, compared)
        Timed(CallId::ForwardPrologue, [&] { C8LeafVerifyPrologue(t, rd, plan.a1, plan.a2, plan.mode); });
    } else if (t.live) {
        ++t.engine_prologue; // (C8g: an adapter of a native forward instance)
        Timed(CallId::ForwardPrologue, [&] { reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Global(FunctionForwardPrologue))(rd, plan.a1, plan.a2, plan.mode); });
    }
    const auto state_words = [&](u64 entry) {
        t.Set<u64>(0x46f0, entry);
        t.Set<u64>(0x46f8, 0x3f8000003f800000ull);
        t.Set<u64>(0x4700, 0x3f8000003f800000ull);
        t.Set<u32>(0x4708, 0xffffffffu);
        t.Set<u8>(0x470c, 1);
    };
    state_words(plan.v_3ca8);
    t.Set<u64>(0x68, 0);
    bool raster_flag = false;
    u32 last_state = 0;
    for (const FBatch& fb : plan.batches) {
        const BatchLevel& level = fb.level;
        if (fb.has_second) {
            t.Set<u64>(0x840, fb.v840);
        }
        t.batch_owner = level.batch;
        t.Set<u64>(0x580, level.value_580);
        if (!fb.valid_first) {
            t.Set<u64>(0x70, fb.view_g70);
            t.Set<u32>(0x170, fb.view_g170);
            t.Set<u32>(0x1f0, 0);
            t.Set<u64>(0x58, level.view_58);
            t.Set<u64>(0x60, 0x39);
            t.batch_owner = 0;
            t.Set<u64>(0x68, plan.v_3d90);
        } else {
            t.Set<u64>(0x68, 0);
            t.Set<u64>(0x58, level.view_58);
            t.batch_owner = 0;
            t.Set<u64>(0x60, 0x39);
        }
        t.batch_owner = level.batch;
        t.Set<u64>(0x288, level.pass_object_288);
        t.Set<u64>(0x308, level.pass_object_288);
        t.batch_owner = 0;
        for (u32 i = level.table_count; i-- > 0;) {
            t.table_entry = level.table_entry[i];
            t.Set<u64>(0x6c0 + level.table[i].first * 8, level.table[i].second);
            t.table_entry = 0;
        }
        for (u32 s = level.first_step; s < level.first_step + level.step_count; ++s) {
            const FStep& step = plan.steps[s];
            const u32 selector = R<u32>(step.material + 0x158);
            const bool cached_object = R<u64>(step.material + 0x48) != 0;
            u32 state = 0;
            if (selector == 3) {
                state = cached_object ? 0xf : 4;
            } else if (selector == 2) {
                state = cached_object ? 0xe : 3;
            } else if (selector == 1) {
                state = cached_object ? 0xd : 2;
            }
            if (state != last_state) {
                state_words(R<u64>(rd + 0x3ca8 + u64{state} * 8));
                last_state = state;
            }
            Timed(CallId::ResourceSet, [&] { ResourceSetStep(t, rd, step.material, fb.special, pure_pass); });
            // the handle sequence of the loop: the material's handle is counted, a special entry replaces it by the handle its virtual +0x48 returns (counted by the virtual), the variant search
            // gets the resulting handle
            u64 token = R<u32>(step.material + 0x1bc);
            HandleRefInc(token);
            if (fb.special != 0) {
                std::array<u32, 2> out{0, 0};
                Timed(CallId::SpecialToken, [&] {
                    if (!SpecialTokenNative(out.data(), fb.special, step.material)) {
                        ++t.engine_special; // (C8g: an adapter of a native forward instance)
                        reinterpret_cast<void(PS4_SYSV_ABI*)(void*, u64, u64)>(R<u64>(R<u64>(fb.special) + 0x48))(out.data(), fb.special, step.material);
                    }
                });
                u64 released = token;
                if (token != out[0]) {
                    HandleRefInc(out[0]);
                    if (token != 0) {
                        HandleRefDec(token);
                    }
                    released = out[0];
                    token = out[0];
                }
                if (released != 0) {
                    HandleRefDec(released);
                }
            }
            const bool raster = (R<u32>(step.material + 0xd4) & 0x26) != 0;
            if (raster != raster_flag) {
                raster_flag = raster;
                const u64 object = R<u64>(rd + (raster ? 0x3bf8 : 0x3bf0));
                if (t.Get<u64>(0x46c8) != object) {
                    t.Set<u64>(0x46c8, object);
                    t.Set<u8>(0x46d8, 1);
                }
            }
            HandleRefInc(token);
            std::array<s32, 2> token_slot{static_cast<s32>(token), 0};
            const u64 variant = t.c8_find_variant != nullptr // (C8g: the family's port cache)
                                    ? t.c8_find_variant(t.c8_fv, rd, step.material, fb.variant_flags, fb.mesh_word, reinterpret_cast<u32*>(token_slot.data()))
                                    : Timed(CallId::FindVariant, [&] { return FindVariant(rd + 1000, step.material, fb.variant_flags, 0, fb.mesh_word, reinterpret_cast<u32*>(token_slot.data())); });
            if (token != 0) {
                HandleRefDec(token);
            }
            if (variant != 0) {
                SetShader(t, 0x4698, R<u64>(variant + 8), 1);
                SetShader(t, 0x4690, R<u64>(variant + 0x18), 2);
                t.slot_material = step.material;
                BindMaterial(t, step.material);
                t.slot_material = 0;
                const s32 triangles = R<s32>(step.record + 0x14);
                t.c8_step = s; // (C8g verify: the step this draw pairs by)
                IssueDraw(t, 0, static_cast<u32>(triangles * 3), R<u32>(step.record + 0x10), (fb.variant_flags & 0x100) == 0 ? fb.base_vertex : 0);
                if (t.live) {
                    W<s32>(rd + 0x10, R<s32>(rd + 0x10) + 1);
                    W<s32>(rd + 0x14, R<s32>(rd + 0x14) + triangles);
                } else {
                    ++t.draws;
                    t.triangles += triangles;
                }
            }
            if (token != 0) {
                HandleRefDec(token);
            }
        }
    }
    {
        const std::array<u8, 0x400> zeros{};
        t.Put(0x980, zeros.data(), 0x400);
        t.Put(0x580, zeros.data(), 0x400);
    }
    const u64 object = R<u64>(rd + 0x3bf0);
    if (t.Get<u64>(0x46c8) != object) {
        t.Set<u64>(0x46c8, object);
        t.Set<u8>(0x46d8, 1);
    }
}

struct FConfig {
    bool on{false};
};
const FConfig& FCfg() {
    static const FConfig config = [] {
        FConfig c;
        const char* e = std::getenv("TLG_FORWARD_GEN");
        c.on = e != nullptr ? *e != '0' : (GeneratorsDefaultOn() || OwnPassLoopsOn()); // A5: on under TLG_VKB again (was off since note 57); TLG_FORWARD_GEN=0 turns it off
        return c;
    }();
    return config;
}

struct FStats {
    ViewStats v;
    u64 eligible{0};
};
FStats& FS() {
    static FStats stats;
    return stats;
}

// ------------------------------------------------------------------------------------------------------------------------------- the decal pass loop (A7)
// FUN_01c71680(renderDev, view, a3, a4, desc, flags, type, width, height) draws the decals of one view type: `desc + 0x480 + type * 0x18` batches (list at + 0x478), every primitive of a batch
// is one decal object (record + 0x18) drawn with an inlined `DrawIndexAuto`. The loop writes the pass constants once (the block at renderDev + 0x39f0 .. 0x3a3c and 0x3b40 .. 0x3b7c), then per
// primitive the block at renderDev + 0x3990 .. 0x3b3c from the decal object, updates the constant buffer at renderDev + 0x3b80 from the whole block (UpdateSubresource, the context's virtual +
// 0xd0), puts five render data views into the context (0xa38 .. 0xa58), asks the variant cache for the shader pair and draws. Decompiled in documents/tlg/native plan/stages/a7-decal-pass.md.
// The generator makes the same context writes (live: into the device context; verify: into the shadow copy, compared word by word at every draw), the same block (compared byte by byte at
// every draw against the block the engine's loop left) and the same draws. What stays the engine's: the handle lookups that create render data at first use (`FUN_01c59060`), the variant
// search, the buffer update (UpdateSubresource) and the index buffer call (`FUN_02488430`).
constexpr u64 DecalBegin = 0x01c71680, DecalEnd = 0x01c72a20; // the loop and the next function
constexpr u64 DecalDrawSite = 0x01c727a7;                     // the return address of its inlined PrepareDraw
constexpr u64 FunctionSetIndexBuffer = 0x02488430;            // FUN_02488430(ctx, index buffer): emits a SET_INDEX_BASE when the base changed (the loop passes 0)
constexpr u32 DecalStageBase = 0x3990;                        // renderDev + 0x3990 .. + 0x3b80: the constant block the buffer at renderDev + 0x3b80 is updated from

struct DStep {
    u64 record{}, decal{};
    u32 index{};
    const frame_passes::transparency::Packet* particle{}; // S21 only, owned by this camera
};
struct DBatch {
    u64 batch{};
    bool set_580{false};
    u64 value_580{};
    u32 first_step{0}, step_count{0};
};
/// C8c verify: what the reference run (GenerateDecal, live) issued, so that the candidate's draws can be paired with it by primitive. `captured`: the backend's reference
/// sink got a record for that draw (a draw the backend refused or took by another path has none: unresolved, never a match).
struct DRefObserver {
    const Core::C8::PassRecord* sink{nullptr};
    std::vector<u32> steps;    // plan.steps index of every issued draw, in order
    std::vector<u8> captured;  // per issued draw
};
struct DPlan {
    bool scanned{false};
    bool no_work{false}; // desc + 0x480 + type * 0x18 is zero: the function does nothing at all
    bool any_mesh{false};
    s32 c8_scope{-1};                  // C8: the decal family is selected (TLG_C8_MODE): the Core::C8::LegacyScope the original calls of this run count in (-1: none)
    DRefObserver* observer{nullptr};   // C8c verify: the reference run notes its issued draws here
    std::vector<const char*> reasons;
    u64 render_device{0}, ctx{0}, view{0}, a3{0}, a4{0}, desc{0};
    u32 flags{0}, width{0}, height{0};
    s32 type{0};
    std::vector<DBatch> batches;
    std::vector<DStep> steps;
    bool Ok() const { return scanned && reasons.empty(); }
    void Decline(const char* r) {
        for (const char* x : reasons) {
            if (x == r) {
                return;
            }
        }
        reasons.push_back(r);
    }
};

struct DScanArgs {
    DPlan* plan;
};

void ScanDecalPass(DScanArgs& a) {
    DPlan& plan = *a.plan;
    const u64 rd = plan.render_device;
    const u64 desc = plan.desc;
    if (plan.type < 0 || plan.type > 64) {
        plan.Decline("view type out of range");
        return;
    }
    const u64 list_count_at = desc + 0x480 + u64{static_cast<u32>(plan.type)} * 0x18, list_array_at = desc + 0x478 + u64{static_cast<u32>(plan.type)} * 0x18;
    const u32 count = R<u32>(list_count_at);
    if (count == 0) {
        plan.no_work = true;
        plan.scanned = true;
        return;
    }
    plan.ctx = R<u64>(rd + 0x2d8);
    if (plan.ctx == 0) {
        plan.Decline("no device context");
        return;
    }
    for (const u32 offset : {0x4698u, 0x4690u}) {
        if (const u64 shader = R<u64>(plan.ctx + offset); shader != 0 && R<s64>(shader + 8) <= 1) {
            plan.Decline("the context holds a shader with a single reference (releasing it destroys it)");
        }
    }
    if (!NativeDraw::InlineAutoDrawTagged(1)) {
        plan.Decline("native draw execution is off (the draw hook does not take the inlined auto draw)");
    }
    if (R<u64>(desc + 0x298) == 0 || R<u64>(desc + 0x448) == 0 || R<u64>(R<u64>(desc + 0x448) + 0x2b0) == 0) {
        plan.Decline("pass description without its constants object or target description");
        return;
    }
    const u64 array = R<u64>(list_array_at);
    if (array == 0 || count > 100000) {
        plan.Decline("batch list unreadable");
        return;
    }
    u64 last_mesh = 0;
    for (u32 b = 0; b < count; ++b) {
        const u64 batch = R<u64>(array + u64{b} * 8);
        if (batch == 0) {
            plan.Decline("null batch");
            continue;
        }
        const u64 mesh = R<u64>(batch + 0x20);
        DBatch db;
        db.batch = batch;
        bool enter = false;
        if (mesh == last_mesh) {
            if (mesh == 0) {
                plan.Decline("first batch without a mesh");
                continue;
            }
            enter = true;
        } else if (mesh != 0) {
            const u64 render_data = R<u64>(mesh + 0x38);
            if (render_data == 0) {
                plan.Decline("mesh render data not created yet (the loop creates it at first use)");
                continue;
            }
            const u64 inner = R<u64>(render_data + 0x20);
            if (inner == 0 || R<u64>(inner + 0x48) == 0 || R<u64>(R<u64>(inner + 0x48) + 0x38) == 0) {
                plan.Decline("mesh render data without its inner object");
                continue;
            }
            if (R<u64>(inner + 0x50) == 0) {
                db.set_580 = true;
                db.value_580 = R<u64>(R<u64>(R<u64>(inner + 0x48) + 0x38) + 0x28);
                last_mesh = mesh;
                enter = true;
            }
        }
        if (!enter) {
            continue; // the loop leaves the batch alone
        }
        db.first_step = static_cast<u32>(plan.steps.size());
        const u16 prim_count = R<u16>(batch + 100);
        const u64 prim_array = R<u64>(batch + 0x58);
        for (u32 p = 0; p < prim_count; ++p) {
            const u64 record = prim_array + u64{p} * 0x38;
            if (R<s32>(record + 0x14) == 0) {
                continue;
            }
            const u64 decal = R<u64>(record + 0x18);
            if (decal == 0) {
                continue;
            }
            if (R<u64>(decal + 0x1e8) == 0 || R<u64>(decal + 0x230) == 0 || R<u64>(decal + 0x248) == 0 || R<u64>(decal + 0x218) == 0 || (R<u32>(decal + 0x2b8) >= 2 && R<u64>(decal + 0x200) == 0)) {
                plan.Decline("decal object without one of its resource lists");
                continue;
            }
            plan.steps.push_back({record, decal, p});
        }
        db.step_count = static_cast<u32>(plan.steps.size()) - db.first_step;
        plan.batches.push_back(db);
    }
    plan.any_mesh = last_mesh != 0;
    plan.scanned = true;
}

/// The pass part of the decal loop's constant block (renderDev + 0x39f0 .. 0x3a3c and 0x3b40 .. 0x3b7f) into `stage`, the block's image at DecalStageBase. Shared by the
/// generator and the C8 producer, so that both make the same bytes.
void DecalPassBlock(u8* stage, const DPlan& plan) {
    const u64 desc = plan.desc;
    const auto put32 = [&](u32 offset, u32 value) { std::memcpy(stage + (offset - DecalStageBase), &value, 4); };
    const auto putf = [&](u32 offset, float value) { std::memcpy(stage + (offset - DecalStageBase), &value, 4); };
    const auto put_from = [&](u32 offset, u64 source, u32 bytes) { std::memcpy(stage + (offset - DecalStageBase), reinterpret_cast<const void*>(source), bytes); };
    const u64 constants = R<u64>(desc + 0x298);
    const float depth_a = R<float>(constants + 0x1f8), depth_b = R<float>(constants + 0x1fc);
    const std::array<u64, 6> q = {R<u64>(constants + 0x10), R<u64>(constants + 0x18), R<u64>(constants + 0x20), R<u64>(constants + 0x28), R<u64>(constants + 0x30), R<u64>(constants + 0x38)};
    const u32 one = 0x3f800000u;
    put32(0x39f0, static_cast<u32>(q[0]));
    put32(0x39f4, static_cast<u32>(q[0] >> 32));
    put32(0x39f8, static_cast<u32>(q[1]));
    put32(0x39fc, one);
    put32(0x3a00, static_cast<u32>(q[2]));
    put32(0x3a04, static_cast<u32>(q[2] >> 32));
    put32(0x3a08, static_cast<u32>(q[3]));
    put32(0x3a0c, one);
    put32(0x3a10, static_cast<u32>(q[4]));
    put32(0x3a14, static_cast<u32>(q[4] >> 32));
    put32(0x3a18, static_cast<u32>(q[5]));
    put32(0x3a1c, one);
    putf(0x3a20, depth_a);
    putf(0x3a24, depth_b);
    putf(0x3a28, 1.0f / depth_a);
    putf(0x3a2c, (depth_a - depth_b) / (depth_b * depth_a));
    put_from(0x3b40, desc + 0x210, 0x40);
    putf(0x3a30, static_cast<float>(plan.width));
    putf(0x3a34, static_cast<float>(plan.height));
    putf(0x3a38, 1.0f / static_cast<float>(plan.width));
    putf(0x3a3c, 1.0f / static_cast<float>(plan.height));
}

/// The primitive's part of the constant block (every other byte of renderDev + 0x3990 .. 0x3b3f): decal object `d`, primitive record `record`, its first image object, the
/// target set of the view and the 0x3a80 / 0x3a84 scale. With DecalPassBlock it writes every byte of the block.
void DecalStepBlock(u8* stage, u64 d, u32 first, u64 image_object, u64 target_set, float scale, u32 vertices) {
    const auto put32 = [&](u32 offset, u32 value) { std::memcpy(stage + (offset - DecalStageBase), &value, 4); };
    const auto putf = [&](u32 offset, float value) { std::memcpy(stage + (offset - DecalStageBase), &value, 4); };
    const auto put_from = [&](u32 offset, u64 source, u32 bytes) { std::memcpy(stage + (offset - DecalStageBase), reinterpret_cast<const void*>(source), bytes); };
    put_from(0x39c0, d + 0x110, 16);
    const u64 target_view = R<u64>(image_object + 0x68);
    const u32 size_a = target_view != 0 ? R<u32>(target_view + 0x10) : R<u32>(image_object + 0x84);
    const u32 size_b = target_view != 0 ? R<u32>(target_view + 0x14) : R<u32>(image_object + 0x88);
    putf(0x39d0, static_cast<float>(R<s32>(d + 0x2cc)));
    putf(0x39d4, static_cast<float>(size_a));
    putf(0x39d8, static_cast<float>(size_b));
    put32(0x39dc, 0);
    const float radius = R<float>(d + 0xa4);
    put32(0x3a40, R<u32>(d + 0x2c8));
    putf(0x3a44, static_cast<float>(vertices));
    putf(0x3a48, radius * radius);
    put32(0x3a4c, R<u32>(d + 0x5bc));
    put_from(0x3a50, d + 0x540, 16);
    put32(0x3a60, R<u32>(d + 0x5c0));
    put32(0x3a64, R<u32>(d + 0x5c4));
    put32(0x3a68, 0);
    put32(0x3a6c, 0);
    put_from(0x3a90, d + 0x2d0, 0x40);
    put32(0x3990, R<u32>(d + 0x29c));
    put32(0x3994, R<u32>(d + 0x284));
    put32(0x3998, R<u32>(d + 0x294));
    put32(0x399c, R<u32>(d + 0x298));
    const u64 holder = R<u64>(d + 0x1d8);
    const s32 holder_value = holder != 0 ? R<s32>(holder + 0x24) : 0;
    const u64 word_288 = R<u64>(d + 0x288);
    put32(0x39a0, static_cast<u32>(word_288));
    put32(0x39a4, static_cast<u32>(word_288 >> 32));
    putf(0x39a8, static_cast<float>(holder_value));
    put32(0x39ac, R<u32>(d + 0x2a0));
    put32(0x39b0, R<u32>(target_set + 0x2d4));
    put32(0x39b4, R<u32>(target_set + 0x2d8));
    put32(0x39b8, R<u32>(target_set + 0x2dc));
    put32(0x39bc, R<u32>(d + 0x290));
    put32(0x39e0, R<u32>(d + 0x278));
    put32(0x39e4, R<u32>(d + 0x27c));
    put32(0x39e8, R<u32>(d + 0x280));
    putf(0x39ec, static_cast<float>(first));
    put32(0x3a70, R<u32>(d + 0x260));
    put32(0x3a74, R<u32>(d + 0x264));
    put32(0x3a78, R<u32>(d + 0x270));
    put32(0x3a7c, R<u32>(d + 0x274));
    putf(0x3a80, scale * R<float>(d + 0x268));
    putf(0x3a84, scale * R<float>(d + 0x26c));
    put32(0x3a88, R<u32>(d + 0x2a8));
    put32(0x3a8c, R<u32>(d + 0x2a4));
    put32(0x3ad0, R<u32>(d + 0x550));
    put32(0x3ad4, R<u32>(d + 0x554));
    put32(0x3ad8, R<u32>(d + 0x558));
    put32(0x3adc, 0);
    put32(0x3ae0, R<u32>(d + 0x55c));
    put32(0x3ae4, R<u32>(d + 0x560));
    put32(0x3ae8, R<u32>(d + 0x564));
    put32(0x3aec, 0);
    put_from(0x3af0, d + 0x570, 0x40);
    put32(0x3b30, first);
    put32(0x3b34, 0);
    put32(0x3b38, 0);
    put32(0x3b3c, 0);
}

/// The vertex count of decal object `d`'s inlined auto draw
u32 DecalVertices(u64 d) {
    return R<u32>(d + (R<s32>(d + 0x2c4) != 0 ? 0x2c0 : 0x2b4));
}

void GenerateDecal(Target& t, const DPlan& plan) {
    const frame_passes::transparency::LearnRows learn{
        t.live && (plan.type==9 || plan.type==10) && Particles()!=ParticleMode::Off};
    const u64 rd = plan.render_device, desc = plan.desc;
    // C8: the original calls of a selected instance are counted where they are made (the bypassed sites of the native pass)
    const auto note = [&](Core::C8::LegacyKind kind) {
        if (plan.c8_scope >= 0 && t.live) {
            Core::C8::NoteLegacy(Core::C8::Pass::Decal, kind, 1, static_cast<Core::C8::LegacyScope>(plan.c8_scope));
        }
    };
    const bool wide_state = plan.type == 10 || plan.type == 7; // the loop's two state object families
    std::array<u8, DecalStageBytes> shadow_stage{};
    u8* stage = shadow_stage.data();
    if (t.live) {
        stage = reinterpret_cast<u8*>(rd + DecalStageBase);
    } else {
        std::memcpy(stage, reinterpret_cast<const void*>(rd + DecalStageBase), DecalStageBytes);
    }
    const auto raster_object = [&](u64 object) {
        if (t.Get<u64>(0x46c8) != object) {
            t.Set<u64>(0x46c8, object);
            t.Set<u8>(0x46d8, 1);
        }
    };
    const auto state_words = [&](u64 entry) {
        t.Set<u64>(0x46f0, entry);
        t.Set<u64>(0x46f8, 0x3f8000003f800000ull);
        t.Set<u64>(0x4700, 0x3f8000003f800000ull);
        t.Set<u32>(0x4708, 0xffffffffu);
        t.Set<u8>(0x470c, 1);
    };
    // ----- prologue
    raster_object(R<u64>(rd + 0x3bf8));
    state_words(R<u64>(rd + (wide_state ? 0x3cb0 : 0x3d30)));
    t.Set<u64>(0x46e0, R<u64>(rd + 0x3c40));
    t.Set<u32>(0x46e8, 0);
    t.Set<u8>(0x46ec, 1);
    t.Set<u64>(0x68, 0);
    const u64 object_list = R<u64>(R<u64>(Global(GlobalContext)) + 0x38);
    note(Core::C8::LegacyKind::HandleLookup);
    HandleLookup(rd, R<u64>(object_list + 0x50)); // the loop calls it for its side effect (the render data of the default object)
    u64 last_view_data = 0; // the render data the last view_of call read its view from (a word the engine's other threads can replace: tagged for the verify compare)
    const auto view_of = [&](u64 object) -> u64 {
        note(Core::C8::LegacyKind::HandleLookup);
        const u64 data = HandleLookup(rd, object);
        last_view_data = data;
        return data != 0 ? R<u64>(data + 0x48) : 0;
    };
    const u64 desc_targets = R<u64>(desc + 0x448);
    const u64 target_set = R<u64>(desc_targets + 0x2b0);
    const u64 w_988 = R<u64>(rd + 0x41b0);
    const u64 w_990 = R<u64>(R<u64>(R<u64>(plan.view + 0x40) + 0x90) + 0x48);
    const u64 w_998 = view_of(R<u64>(target_set + 0x140));
    const u64 w_9a0 = view_of(R<u64>(target_set + 0x148));
    u64 w_9c8 = 0;
    if (const u64 list = R<u64>(plan.view + 0x50); list != 0) {
        w_9c8 = R<u64>(R<u64>(list + 0x18 + u64{R<u32>(list + 0x14)} * 8) + 0x48);
    }
    const std::array<u64, 5> w_9d0 = {R<u64>(rd + 0x4448), R<u64>(rd + 0x4458), R<u64>(rd + 0x8898), R<u64>(rd + 0x88a0), R<u64>(rd + 0x4060)};
    const std::array<u64, 5> w_a10 = {R<u64>(rd + 0x87e8), R<u64>(rd + 0x4460), R<u64>(rd + 0x88a8), R<u64>(rd + 0x4080), R<u64>(R<u64>(R<u64>(rd + 0x3a8) + 0x50) + 0x48)};
    const std::array<u64, 4> w_9a8 = {R<u64>(rd + 0x4188), R<u64>(rd + 0x4190), R<u64>(rd + 0x4198), R<u64>(rd + 0x41a0)};
    // the pass constants
    DecalPassBlock(stage, plan);
    {
        const u64 buffer_a = R<u64>(rd + 0x3980), buffer_b = R<u64>(rd + 0x3b80);
        t.Set<u64>(0x2e0, buffer_a);
        t.Set<u64>(0x2e8, buffer_b);
        t.Set<u64>(0x360, buffer_a);
        t.Set<u64>(0x368, buffer_b);
    }
    const float scale = (plan.flags & 2) != 0 ? 1.0f : 0.0f;
    note(Core::C8::LegacyKind::ForwardPrologue); // (either form; the port's form makes its own lookups, not counted one by one)
    if (NativePrologueOn() && R<u64>(rd + 0x2d8) == plan.ctx) {
        Timed(CallId::ForwardPrologue, [&] { ForwardPrologueNative(t, rd, plan.view, desc, 0); });
    } else if (t.live) {
        Timed(CallId::ForwardPrologue, [&] { reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Global(FunctionForwardPrologue))(rd, plan.view, desc, 0); });
    }
    const u64 desc_targets_after = R<u64>(desc + 0x448);
    const u64 w_9f8 = R<u64>(desc_targets_after + 0x240) != 0 ? view_of(R<u64>(desc_targets_after + 0x240)) : 0;
    const u64 w_a00 = R<u64>(desc_targets_after + 0x248) != 0 ? view_of(R<u64>(desc_targets_after + 0x248)) : 0;
    t.Set<u64>(0x980, plan.a3);
    t.Set<u64>(0x988, w_988);
    t.Set<u64>(0x990, w_990);
    t.Set<u64>(0x998, w_998);
    t.Set<u64>(0x9a0, w_9a0);
    for (u32 i = 0; i < 4; ++i) {
        t.Set<u64>(0x9a8 + i * 8, w_9a8[i]);
    }
    t.Set<u64>(0x9c8, w_9c8);
    for (u32 i = 0; i < 5; ++i) {
        t.Set<u64>(0x9d0 + i * 8, w_9d0[i]);
    }
    t.Set<u64>(0x9f8, w_9f8);
    t.Set<u64>(0xa00, w_a00);
    t.Set<u64>(0xa08, plan.a4);
    for (u32 i = 0; i < 5; ++i) {
        t.Set<u64>(0xa10 + i * 8, w_a10[i]);
    }
    // ----- the batches
    u32 last_state = 1;
    for (const DBatch& db : plan.batches) {
        if (db.set_580) {
            t.batch_owner = db.batch;
            t.Set<u64>(0x580, db.value_580);
            t.batch_owner = 0;
        }
        for (u32 s = db.first_step; s < db.first_step + db.step_count; ++s) {
            const DStep& step = plan.steps[s];
            const u64 d = step.decal, record = step.record;
            const u64 p = step.index;
            const u64 image_object = R<u64>(R<u64>(d + 0x1e8) + p * 8);
            const u64 view_0 = view_of(image_object);
            const u64 data_0 = last_view_data;
            const u64 view_1 = view_of(R<u64>(R<u64>(d + 0x230) + p * 8));
            const u64 data_1 = last_view_data;
            const u64 view_2 = view_of(R<u64>(R<u64>(d + 0x248) + p * 8));
            const u64 data_2 = last_view_data;
            if (view_0 == 0) {
                continue;
            }
            u64 view_d = view_0, data_d = data_0;
            if (R<u32>(d + 0x2b8) >= 2) {
                const u64 object = R<u64>(R<u64>(d + 0x200) + p * 8);
                if (object == 0) {
                    continue;
                }
                view_d = view_of(object);
                data_d = last_view_data;
            }
            note(Core::C8::LegacyKind::HandleLookup);
            const u64 data_e = HandleLookup(rd, R<u64>(R<u64>(d + 0x218) + p * 8));
            if (data_e == 0) {
                continue;
            }
            const u64 view_e = R<u64>(data_e + 0x48);
            if (view_e == 0) {
                continue;
            }
            // the state object the primitive's flag byte selects
            const u32 flag_byte = R<u8>(record + 0x21);
            if (flag_byte != last_state) {
                u64 object;
                if (wide_state) {
                    object = (flag_byte & 1) != 0 ? R<u64>(rd + 0x3cb0) : (flag_byte & 2) != 0 ? R<u64>(rd + 0x3b90) : (flag_byte & 4) != 0 ? R<u64>(rd + 0x3b98) : R<u64>(rd + 0x3ca8);
                } else {
                    object = (flag_byte & 1) != 0 ? R<u64>(rd + 0x3d30) : (flag_byte & 2) != 0 ? R<u64>(rd + 0x3d38) : (flag_byte & 4) != 0 ? R<u64>(rd + 0x3d40) : R<u64>(rd + 0x3d48);
                }
                state_words(object);
                last_state = flag_byte;
            }
            // the constant block
            const u32 vertices = DecalVertices(d);
            DecalStepBlock(stage, d, R<u32>(record + 0x10), image_object, target_set, scale, vertices);
            if (t.live) {
                note(Core::C8::LegacyKind::UpdateSubresource);
                Timed(CallId::DecalUpdate, [&] {
                    ::Core::NativeDraw::UpdateSubresource(plan.ctx, R<u64>(rd + 0x3b80), rd + DecalStageBase); // (C8 JS leaves: UpdateSubresource; the switch off: the virtual as before)
                });
            } else {
                t.stages.push_back(shadow_stage);
                t.stage_pending = static_cast<s32>(t.stages.size()) - 1;
            }
            note(Core::C8::LegacyKind::CtxWrite); // the per-primitive context words (views, index words, topology, shaders, instances)
            t.direct_offset = 0x48;
            t.direct_object = data_0;
            t.Set<u64>(0xa38, view_0);
            t.direct_object = data_d;
            t.Set<u64>(0xa40, view_d);
            t.direct_object = data_e;
            t.Set<u64>(0xa48, view_e);
            t.direct_object = data_1;
            t.Set<u64>(0xa50, view_1);
            t.direct_object = data_2;
            t.Set<u64>(0xa58, view_2);
            t.direct_object = 0;
            t.Set<u64>(0x58, 0);
            t.Set<u64>(0x60, 0x39);
            if (t.Get<u32>(0x4480) != 5) {
                t.Set<u32>(0x4480, 5);
                t.Or8(0x447c, 1);
            }
            std::array<s32, 2> token{0, 0};
            note(Core::C8::LegacyKind::FindVariant);
            const u64 variant = Timed(CallId::FindVariant, [&] {
                return reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u32, u32, u32, void*, u64)>(Global(FunctionFindVariant))(rd + 1000, d, 0, 0, 0, token.data(), 0);
            });
            if (variant == 0) {
                continue;
            }
            SetShader(t, 0x4698, R<u64>(variant + 8), 1);
            SetShader(t, 0x4690, R<u64>(variant + 0x18), 2);
            const s32 instances = R<s32>(record + 0x14);
            if (t.Get<s32>(0x4724) != instances) {
                t.Set<s32>(0x4724, instances);
            }
            if (t.live) {
                note(Core::C8::LegacyKind::SetIndexBuffer);
                reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Global(FunctionSetIndexBuffer))(plan.ctx, 0);
            } else if (t.Get<u32>(0x278) != 0x200) {
                // FUN_02488430(ctx, 0): the index buffer base and type the loop last set go back to zero (the packets it emits are not modelled)
                if (t.Get<u64>(0x4470) != 0) {
                    t.Set<u64>(0x4470, 0);
                }
                if (t.Get<s32>(0x4478) != 0) {
                    t.Set<s32>(0x4478, 0);
                }
            }
            t.Set<u64>(0x479c, 0);
            if (t.live) {
                note(Core::C8::LegacyKind::InlineDrawHook);
                const size_t captured_before = plan.observer != nullptr && plan.observer->sink != nullptr ? plan.observer->sink->draws.size() : 0;
                Timed(CallId::DrawIssue, [&] { NativeDraw::IssueInlineAutoDraw(plan.ctx, vertices, DecalDrawSite); });
                if (plan.observer != nullptr) { // C8c verify: did the backend's reference sink get this draw
                    plan.observer->steps.push_back(s);
                    plan.observer->captured.push_back(plan.observer->sink != nullptr && plan.observer->sink->draws.size() > captured_before ? 1 : 0);
                }
            } else if (NativeDraw::InlineAutoDrawTagged(vertices)) {
                t.marks.push_back({t.arena.size(), 2, vertices, 0, static_cast<u64>(instances), t.Get<u64>(0x4698), t.Get<u64>(0x4690)});
                if (t.stage_pending >= 0) {
                    t.marks.back().stage = t.stage_pending;
                }
            }
            t.stage_pending = -1;
            if (t.live) {
                W<s32>(rd + 0x10, R<s32>(rd + 0x10) + 1);
                W<s32>(rd + 0x14, R<s32>(rd + 0x14) + instances * 2);
            } else {
                ++t.draws;
                t.triangles += instances * 2;
            }
        }
    }
    // ----- epilogue
    {
        const std::array<u8, 0x400> zeros{};
        t.Put(0x580, zeros.data(), 0x400);
        t.Put(0x980, zeros.data(), 0x400);
        if (plan.any_mesh) {
            t.Set<u64>(0x580, 0);
            t.Put(0x980, zeros.data(), 0xe0);
            raster_object(R<u64>(rd + 0x3bf0));
        }
    }
}

struct DConfig {
    bool on{false};
};
const DConfig& DCfg() {
    static const DConfig config = [] {
        DConfig c;
        const char* e = std::getenv("TLG_DECAL_GEN");
        c.on = e != nullptr ? *e != '0' : (GeneratorsDefaultOn() || OwnPassLoopsOn()); // A5: on under TLG_VKB again (was off since note 57); TLG_DECAL_GEN=0 turns it off
        return c;
    }();
    return config;
}

struct DStats {
    ViewStats v;
    u64 eligible{0};
    u64 loops_without_work{0};
};
DStats& DS() {
    static DStats stats;
    return stats;
}

// ------------------------------------------------------------------------------------------------------------------------------- C8b: the native decal producer
// native plan/c8/c8b-decal-contract.md (section 6: DecalPassDesc / DecalDrawDesc; section 4: side effects) and c8b-vkb-typed-entry.md (sections 5.4, 6, 13). Off unless
// TLG_C8_MODE=verify|pilot selects the decal family (TLG_C8_PASSES). The "decal" loop draws the view's transparent / effect lists, kinds 6 .. 11.
// At HandleDecal entry, before any side effect, the whole pass is described from what the loop reads: the scan's batches and primitives, the decal objects, the render
// device and view words, and a snapshot of the context words the pass inherits (targets, viewport, samplers, the constant buffer slots other than 12 / 13, the shader
// resource slots it does not write). One Core::Vkb::Graphics::DrawDesc per draw, in the loop's order. Render data the engine would make at first use, a special stage or a
// state the backend has no fixed state for make the whole pass fall back to GenerateDecal before anything happens.
//   verify: the reference (GenerateDecal, live) runs alone and draws; the backend's reference sink records its draws; then each candidate draw is described
//           (DescribeNative) and both pass records go to the checker under the same PassIdentity.
//   pilot:  every draw is checked (CanDrawNative); then the draws go through DrawNative in order, and what the loop leaves for the passes after it is applied once
//           (C8DecalBegin / C8DecalEnd, the explicit boundary).
// Temporary adapters (original calls the native pass still makes, counted in /zpassgen c8.decal_producer.adapters and in the family's legacy counters):
//   find_variant        FUN_01c822c0 once per decal object the port's variant cache does not know (during the build, never between draws)
//   default_lookup      FUN_01c59060 on the default object, once per pass (the loop calls it for its side effect only)
//   frame_ring          FUN_02476350, the forward prologue's 0x340-byte user table block, once per pass (the table words persist after the pass)
//   update_subresource  the context's virtual + 0xd0 once per pass with the last primitive's block, so that renderDev + 0x3b80 / 0x3990 read as the loop leaves them

constexpr u32 C8CbBytesMax = 0x400; // the byte width the producer accepts for the constant buffer at renderDev + 0x3b80

struct C8DecalDraw {
    Core::Vkb::Graphics::DrawDesc desc;
    u32 step{};       // plan.steps index
    u64 blend{};      // the blend state object of the draw
    u64 vs{}, ps{};
    u32 instances{};  // as the backend counts them (at least 1)
    s32 raw_instances{}; // record + 0x14 as the loop leaves it in ctx + 0x4724 (the engine counters add it unclamped)
};

struct C8FixedEntry {
    u64 blend{}, ps{};
    const VkbVulkan::FixedState* fixed{};
    std::array<u64, 24> key{};
};

/// The description of one pass (thread-local, capacities reused) and what the boundary applies after it.
struct C8DecalPass {
    const char* reason{nullptr};    // the build failed: the fallback reason (static storage)
    std::vector<C8DecalDraw> draws; // [0, count) are this pass's
    u32 count{0};
    std::vector<Core::Vkb::Graphics::SlotBinding> base; // the pass's slots, sorted (stage, kind, slot); the per-draw ones hold placeholders
    std::vector<C8FixedEntry> fixed;                     // per (blend, pixel shader)
    // The boundary: the loop's last values.
    bool updated{false};                     // a primitive reached the constant update (UpdateSubresource, index words, topology)
    bool drew{false};                        // a primitive got a variant (SetShader, instances, index buffer call)
    std::array<u8, DecalStageBytes> block{}; // renderDev + 0x3990 as the loop leaves it
    u32 cb_bytes{0};                         // the byte width of the buffer at renderDev + 0x3b80
    u64 last_vs{0}, last_ps{0};
    bool vs_changed{false}, ps_changed{false};
    s32 last_instances{0};
    u64 last_blend{0}, raster{0}, depth_stencil{0};
    std::array<u8, 0x340> fwd_block{};       // the forward prologue's user table block (renderDev + 0x2910, + 0x2dc0, the two target words)
};
thread_local C8DecalPass t_c8_decal;

struct C8VariantEntry {
    u64 id{};
    u32 gen{};
    u64 selection{}; ///< C8DecalSelection when cached: the material words the engine's variant search keys on
    u64 variant{}, vs{}, ps{};
    u32 vs_gen{}, ps_gen{};
};
struct C8DecalState {
    std::mutex mutex; // the variant cache
    std::unordered_map<u64, C8VariantEntry> variants;
    std::atomic<u64> seq{0};
    std::atomic<bool> disabled{false}; // a native draw failed inside a pass: the family stays on the original path until restart
    std::atomic<u64> built{0}, built_draws{0}, native_passes{0}, native_draws{0}, submit_failed{0};
    std::atomic<u64> partial_passes{0}, partial_rejected{0}, dropped_tolerated{0}, dropped_injected{0}; // rev3 PassTally (c8t-attribution.md)
    std::atomic<u64> cache_hits{0}, cache_misses{0}, cache_resets{0}, variant_null{0};
    std::atomic<u64> ref_issued{0}, ref_captured{0}, verify_described{0}, verify_describe_refused{0}, verify_unresolved_draws{0}, verify_variant_missing{0};
    std::atomic<u64> adapter_find_variant{0}, adapter_default_lookup{0}, adapter_frame_ring{0}, adapter_frame_ring_null{0}, adapter_update_subresource{0};
    std::array<std::atomic<u64>, 16> kind_views{}, kind_native{};
    std::atomic<u64> oc_seen{0}, oc_sampled{0}, oc_native_passes{0}, oc_native_draws{0}; // outcheck: verify instances seen, sampled, native passes drawn after the original
};
C8DecalState& C8D() {
    static C8DecalState state;
    return state;
}

/// The render data of `object` and its view (data + 0x48), when the engine has made it (the P2 worker rule: object + 0x20 clear and object + 0x38 set). False: the engine's
/// lookup (FUN_01c59060) would make it now. A null object has none (0, 0), as the lookup answers.
bool C8PeekView(u64 object, u64& data, u64& view) {
    data = view = 0;
    if (object == 0) {
        return true;
    }
    if (R<s32>(object + 0x20) != 0) {
        return false;
    }
    data = R<u64>(object + 0x38);
    if (data == 0) {
        return false;
    }
    view = R<u64>(data + 0x48);
    return true;
}

/// An engine object by pointer, id (+ 0x10, never reused) and pointer generation (Core::Vkb::ObjectPointerGen)
Core::Vkb::Graphics::ObjectRef C8Ref(u64 object) {
    if (object == 0) {
        return {};
    }
    return {.object = object, .id = R<u64>(object + 0x10), .pointer_gen = Core::Vkb::ObjectPointerGen(object)};
}

/// The material words RenderDev_GetShaderVariant (01c822c0, KB line pass) derives the variant identity from: class (vtable), blend mode + 0x15c, flag + 0x158,
/// shader id + 0x164, template + 0x48, and its per-material cached variant + 0x1d0. Verify found the same object selecting another pixel shader over time (320x180
/// ver180, 63 views): an entry holds only while these words are unchanged.
u64 C8DecalSelection(u64 d) {
    const std::array<u64, 6> w = {R<u64>(d), R<u32>(d + 0x15c), R<u32>(d + 0x158), R<u32>(d + 0x164), R<u64>(d + 0x48), R<u64>(d + 0x1d0)};
    return Core::C8::Hash64(w.data(), sizeof(w));
}

/// The decal object's shader pair from the port's cache (keyed by the object, its id at + 0x10 and its pointer generation; an entry also holds while both shaders' pointer
/// generations are unchanged). A miss asks the engine's variant cache once (FUN_01c822c0, the counted adapter). 0: no variant (the loop leaves the primitive out; not cached).
u64 C8DecalVariant(u64 rd, u64 d, u64& vs, u64& ps) {
    C8DecalState& c = C8D();
    const u64 id = R<u64>(d + 0x10);
    const u32 gen = Core::Vkb::ObjectPointerGen(d);
    const u64 selection = C8DecalSelection(d);
    {
        std::scoped_lock lock{c.mutex};
        if (const auto it = c.variants.find(d); it != c.variants.end()) {
            const C8VariantEntry& e = it->second;
            if (e.id == id && e.gen == gen && e.selection == selection && Core::Vkb::ObjectPointerGen(e.vs) == e.vs_gen && Core::Vkb::ObjectPointerGen(e.ps) == e.ps_gen) {
                vs = e.vs, ps = e.ps;
                c.cache_hits.fetch_add(1, std::memory_order_relaxed);
                return e.variant;
            }
        }
    }
    c.cache_misses.fetch_add(1, std::memory_order_relaxed);
    c.adapter_find_variant.fetch_add(1, std::memory_order_relaxed);
    Core::C8::NoteAdapter(Core::C8::Pass::Decal, Core::C8::AdapterKind::FindVariant); // (an adapter, not a leak: the legacy counters are the bypass gate)
    std::array<s32, 2> token{0, 0};
    const u64 variant = Timed(CallId::FindVariant, [&] {
        return reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u32, u32, u32, void*, u64)>(Global(FunctionFindVariant))(rd + 1000, d, 0, 0, 0, token.data(), 0);
    });
    if (variant == 0) {
        c.variant_null.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    vs = R<u64>(variant + 8), ps = R<u64>(variant + 0x18);
    if (vs == 0 || R<u64>(vs + 0x420) != 0) {
        return variant; // not cached: a pair without a plain vertex shader (still loading, or a special stage) is asked again next time, as the loop asks every draw
    }
    std::scoped_lock lock{c.mutex};
    if (c.variants.size() >= 4096) {
        c.variants.clear(); // (bounded: effect objects come and go with the stage)
        c.cache_resets.fetch_add(1, std::memory_order_relaxed);
    }
    // The selection words are read again after the search on purpose: FUN_01c822c0 may store its answer in the material (+ 0x1d0), and the next lookup's
    // pre-call words must equal what the entry holds. (The contract's "variant-list generation" (E5) is replaced by this selection hash.)
    c.variants[d] = {id, gen, C8DecalSelection(d), variant, vs, ps, Core::Vkb::ObjectPointerGen(vs), Core::Vkb::ObjectPointerGen(ps)};
    return variant;
}

const char* C8WhyName(Core::Vkb::Graphics::NativeWhy why) {
    static constexpr const char* names[] = {"vkb_not_ready",    "vkb_kind",       "vkb_no_fixed",  "vkb_variant_missing", "vkb_flat_stage", "vkb_record_stage",
                                            "vkb_attributes",   "vkb_slot_missing", "vkb_unsupported", "vkb_hand_over",     "vkb_object_stale",
                                            "vkb_fetch_missing", "vkb_flat_slot_missing", "vkb_flat_input"};
    const u32 i = static_cast<u32>(why);
    return i < std::size(names) ? names[i] : "vkb_refused";
}

/// C8b: the native description of the pass `plan` (scanned, Ok) into `out`. No side effect but the variant adapter on a cache miss. False: `out.reason`.
bool C8BuildDecalPass(const DPlan& plan, C8DecalPass& out) {
    namespace G = Core::Vkb::Graphics;
    const u64 rd = plan.render_device, ctx = plan.ctx, desc = plan.desc, env = plan.view; // (`view` is the environment target array E, contract section 1)
    out.reason = nullptr;
    out.count = 0;
    out.base.clear();
    out.fixed.clear();
    out.updated = out.drew = out.vs_changed = out.ps_changed = false;
    out.last_instances = 0;
    const auto fail = [&](const char* reason) {
        out.reason = reason;
        return false;
    };

    // ---- The inherited snapshot: context words the pass reads and does not write. TransparentListPass bound the targets (and, for the low / half kinds, the
    // viewport) right before the call; the rest was left by earlier passes. The candidate takes them here, once, as explicit inputs.
    std::array<std::array<u64, 128>, 2> srv{};
    std::array<std::array<u64, 16>, 2> sampler{}, cb{};
    for (u32 s = 0; s < 2; ++s) {
        for (u32 i = 0; i < 128; ++i) {
            srv[s][i] = R<u64>(ctx + 0x580 + s * 0x400 + i * 8);
        }
        for (u32 i = 0; i < 16; ++i) {
            sampler[s][i] = R<u64>(ctx + 0x1d80 + s * 0x80 + i * 8);
            cb[s][i] = R<u64>(ctx + 0x280 + s * 0x80 + i * 8);
        }
    }
    const u32 rtv_count = R<u32>(ctx + 0x4484);
    std::array<u64, 8> rtv{};
    for (u32 i = 0; i < 7; ++i) {
        rtv[i] = i < rtv_count ? R<u64>(ctx + 0x4488 + i * 8) : 0;
    }
    rtv[7] = R<u64>(ctx + 0x130e0); // target 7 (not written by the pass or its caller)
    const u64 dsv = R<u64>(ctx + 0x44d0);
    std::array<u32, 6> viewport{};
    for (u32 i = 0; i < 6; ++i) {
        viewport[i] = R<u32>(ctx + 0x44ec + i * 4);
    }
    // The backend draws vertex plus pixel pipelines only (DrawImplBody's special refusal): the loop's draws would not be drawn either
    if (R<u64>(ctx + 0x4680) != 0 || R<u64>(ctx + 0x4688) != 0 || R<u32>(ctx + 0x130c8) == 0x200) {
        return fail("special_stage");
    }

    // ---- The pass's pixel shader resource slots, as the loop and the forward prologue leave them before the first draw (read without making render data).
    bool missing = false;
    const auto view_of = [&](u64 object) -> u64 {
        u64 data = 0, view = 0;
        if (!C8PeekView(object, data, view)) {
            missing = true;
        }
        return view;
    };
    std::array<u64, 128>& ps_srv = srv[1];
    {
        // FUN_01c710f0 / FUN_01c70cc0 (ForwardPrologueNative, mode 0): slots 32 .. 38, 40 .. 49, 70, 71 (and 21 / 22, overwritten below)
        const u64 list = R<u64>(R<u64>(Global(GlobalContext)) + 0x38);
        const u32 n = R<u32>(list + 0x88);
        const u64 array = R<u64>(list + 0x80);
        std::array<u64, 10> slot{};
        for (u32 i = 0; i < 10; ++i) {
            slot[i] = view_of(i < n ? R<u64>(array + u64{i} * 8) : 0);
        }
        if (const u64 o = R<u64>(desc + 0x458); o != 0 && R<s32>(o + 0x270) == 3 && R<s32>(o + 0x258) == 7) {
            const u64 colour = R<u64>(o + 0x250), depth = R<u64>(o + 0x268);
            for (u32 i = 0; i < 7; ++i) {
                slot[i] = view_of(R<u64>(colour + u64{i} * 8));
            }
            for (u32 i = 0; i < 3; ++i) {
                slot[7 + i] = view_of(R<u64>(depth + u64{i} * 8));
            }
        }
        for (u32 i = 0; i < 10; ++i) {
            ps_srv[40 + i] = slot[i];
        }
        ps_srv[32] = R<u64>(R<u64>(R<u64>(env + 0x20) + 0x20) + 0x48);
        ps_srv[33] = R<u64>(rd + 0x4448);
        ps_srv[34] = R<u64>(rd + 0x4458);
        ps_srv[35] = R<u64>(R<u64>(env + 0x38) + 0x18);
        ps_srv[36] = R<u64>(rd + 0x87e8);
        ps_srv[37] = R<u64>(rd + 0x4460);
        ps_srv[38] = R<u64>(R<u64>(env + 0x38) + 0x38);
        const u64 target_desc = R<u64>(desc + 0x448);
        const u64 view5 = view_of(R<u64>(target_desc + 0x240)), view6 = view_of(R<u64>(target_desc + 0x248));
        std::memcpy(out.fwd_block.data(), reinterpret_cast<const void*>(rd + 0x2910), 0x2b0);
        std::memcpy(out.fwd_block.data() + 0x2b0, reinterpret_cast<const void*>(rd + 0x2dc0), 0x50);
        if (view5 != 0) {
            std::memcpy(out.fwd_block.data() + 0x300, reinterpret_cast<const void*>(view5 + 0x58), 0x20);
        } else {
            std::memset(out.fwd_block.data() + 0x300, 0, 0x20);
        }
        if (view6 != 0) {
            std::memcpy(out.fwd_block.data() + 0x320, reinterpret_cast<const void*>(view6 + 0x58), 0x20);
        } else {
            std::memset(out.fwd_block.data() + 0x320, 0, 0x20);
        }
        ps_srv[70] = 0;
        ps_srv[71] = R<u64>(rd + 0x87c0);
    }
    const u64 desc_targets = R<u64>(desc + 0x448);
    const u64 target_set = R<u64>(desc_targets + 0x2b0);
    ps_srv[0] = plan.a3;
    ps_srv[1] = R<u64>(rd + 0x41b0);
    ps_srv[2] = R<u64>(R<u64>(R<u64>(env + 0x40) + 0x90) + 0x48);
    ps_srv[3] = view_of(R<u64>(target_set + 0x140));
    ps_srv[4] = view_of(R<u64>(target_set + 0x148));
    for (u32 i = 0; i < 4; ++i) {
        ps_srv[5 + i] = R<u64>(rd + 0x4188 + i * 8);
    }
    ps_srv[9] = 0;
    if (const u64 list = R<u64>(env + 0x50); list != 0) {
        ps_srv[9] = R<u64>(R<u64>(list + 0x18 + u64{R<u32>(list + 0x14)} * 8) + 0x48);
    }
    const std::array<u64, 5> w_9d0 = {R<u64>(rd + 0x4448), R<u64>(rd + 0x4458), R<u64>(rd + 0x8898), R<u64>(rd + 0x88a0), R<u64>(rd + 0x4060)};
    const std::array<u64, 5> w_a10 = {R<u64>(rd + 0x87e8), R<u64>(rd + 0x4460), R<u64>(rd + 0x88a8), R<u64>(rd + 0x4080), R<u64>(R<u64>(R<u64>(rd + 0x3a8) + 0x50) + 0x48)};
    for (u32 i = 0; i < 5; ++i) {
        ps_srv[10 + i] = w_9d0[i];
        ps_srv[18 + i] = w_a10[i];
    }
    ps_srv[15] = R<u64>(desc_targets + 0x240) != 0 ? view_of(R<u64>(desc_targets + 0x240)) : 0;
    ps_srv[16] = R<u64>(desc_targets + 0x248) != 0 ? view_of(R<u64>(desc_targets + 0x248)) : 0;
    ps_srv[17] = plan.a4;
    if (missing) {
        return fail("render_data_missing");
    }

    // ---- The constant buffers: slot 12 the engine's (renderDev + 0x3980, bound where the engine renamed it: a counted legacy dependency), slot 13 the block, owned
    const u64 cb12 = R<u64>(rd + 0x3980), cb13 = R<u64>(rd + 0x3b80);
    if (cb13 == 0) {
        return fail("constant_buffer_missing");
    }
    out.cb_bytes = R<u32>(cb13 + 0x180);
    if (out.cb_bytes == 0 || out.cb_bytes > C8CbBytesMax) {
        return fail("constant_buffer_size");
    }

    // ---- The pass's slots, sorted by (stage, kind, slot). Zero shader resource and sampler slots are left out (the backend reads an unnamed one as empty, as a zero
    // context word); every constant buffer slot is named. The per-draw slots (vertex 0, pixel 23 .. 27) always have an entry, patched per draw.
    size_t at_vs0 = 0;
    std::array<size_t, 5> at_ps{};
    for (u8 s = 0; s < 2; ++s) {
        for (u32 i = 0; i < 128; ++i) {
            const bool per_draw = (s == 0 && i == 0) || (s == 1 && i >= 23 && i <= 27);
            if (per_draw) {
                (s == 0 ? at_vs0 : at_ps[i - 23]) = out.base.size();
            } else if (srv[s][i] == 0) {
                continue;
            }
            out.base.push_back({.stage = s, .kind = 1, .slot = static_cast<u8>(i), .object = per_draw ? G::ObjectRef{} : C8Ref(srv[s][i])});
        }
        for (u32 i = 0; i < 16; ++i) {
            if (sampler[s][i] != 0) {
                out.base.push_back({.stage = s, .kind = 2, .slot = static_cast<u8>(i), .object = C8Ref(sampler[s][i])});
            }
        }
        for (u32 i = 0; i < 16; ++i) {
            G::SlotBinding b{.stage = s, .kind = 3, .slot = static_cast<u8>(i)};
            if (i == 13) {
                b.cb.kind = G::ConstRange::Kind::Owned;
                b.cb.offset = 0;
                b.cb.size = out.cb_bytes;
            } else if (const u64 object = i == 12 ? cb12 : cb[s][i]; object != 0) {
                b.cb.kind = G::ConstRange::Kind::Engine;
                b.cb.buffer = C8Ref(object);
            }
            out.base.push_back(b);
        }
    }

    // ---- The draws, in the loop's order, with the loop's skip rules (contract section 6.2)
    const bool wide_state = plan.type == 10 || plan.type == 7;
    out.raster = R<u64>(rd + 0x3bf8);
    out.depth_stencil = R<u64>(rd + 0x3c40);
    u64 blend = R<u64>(rd + (wide_state ? 0x3cb0 : 0x3d30));
    u32 last_state = 1;
    const float scale = (plan.flags & 2) != 0 ? 1.0f : 0.0f;
    std::memcpy(out.block.data(), reinterpret_cast<const void*>(rd + DecalStageBase), DecalStageBytes); // (every byte is rewritten below once a primitive updates)
    DecalPassBlock(out.block.data(), plan);
    u64 vs_srv0 = srv[0][0];
    u64 cur_vs = R<u64>(ctx + 0x4698), cur_ps = R<u64>(ctx + 0x4690);
    out.last_vs = cur_vs, out.last_ps = cur_ps;
    for (const DBatch& db : plan.batches) {
        if (db.set_580) {
            vs_srv0 = db.value_580;
        }
        for (u32 s = db.first_step; s < db.first_step + db.step_count; ++s) {
            const DStep& step = plan.steps[s];
            const u64 d = step.decal, record = step.record;
            const u64 p = step.index;
            const u64 image_object = R<u64>(R<u64>(d + 0x1e8) + p * 8);
            const u64 view_0 = view_of(image_object);
            const u64 view_1 = view_of(R<u64>(R<u64>(d + 0x230) + p * 8));
            const u64 view_2 = view_of(R<u64>(R<u64>(d + 0x248) + p * 8));
            if (missing) {
                return fail("render_data_missing");
            }
            if (view_0 == 0) {
                continue;
            }
            u64 view_d = view_0;
            if (R<u32>(d + 0x2b8) >= 2) {
                const u64 object = R<u64>(R<u64>(d + 0x200) + p * 8);
                if (object == 0) {
                    continue;
                }
                view_d = view_of(object);
            }
            u64 data_e = 0, view_e = 0;
            if (!C8PeekView(R<u64>(R<u64>(d + 0x218) + p * 8), data_e, view_e) || missing) {
                return fail("render_data_missing");
            }
            if (data_e == 0 || view_e == 0) {
                continue;
            }
            const u32 flag_byte = step.particle ? step.particle->flags : R<u8>(record + 0x21);
            if (flag_byte != last_state) {
                if (wide_state) {
                    blend = (flag_byte & 1) != 0 ? R<u64>(rd + 0x3cb0) : (flag_byte & 2) != 0 ? R<u64>(rd + 0x3b90) : (flag_byte & 4) != 0 ? R<u64>(rd + 0x3b98) : R<u64>(rd + 0x3ca8);
                } else {
                    blend = (flag_byte & 1) != 0 ? R<u64>(rd + 0x3d30) : (flag_byte & 2) != 0 ? R<u64>(rd + 0x3d38) : (flag_byte & 4) != 0 ? R<u64>(rd + 0x3d40) : R<u64>(rd + 0x3d48);
                }
                last_state = flag_byte;
            }
            const u32 vertices = step.particle ? step.particle->vertices : DecalVertices(d);
            DecalStepBlock(out.block.data(), d, step.particle ? step.particle->firstParticle : R<u32>(record + 0x10), image_object, target_set, scale, vertices);
            out.updated = true;
            u64 vs = 0, ps = 0;
            if (C8DecalVariant(rd, d, vs, ps) == 0) {
                continue;
            }
            if (vs == 0 || R<u64>(vs + 0x420) != 0) {
                return fail("special_stage"); // (a vertex shader variant: the backend's special path)
            }
            out.drew = true;
            out.vs_changed = out.vs_changed || vs != cur_vs;
            out.ps_changed = out.ps_changed || ps != cur_ps;
            cur_vs = vs, cur_ps = ps;
            out.last_vs = vs, out.last_ps = ps;
            const s32 instances = step.particle ? static_cast<s32>(step.particle->instances) : R<s32>(record + 0x14);
            out.last_instances = instances;
            // the fixed state of (blend, pixel shader), once per pass
            const C8FixedEntry* fixed = nullptr;
            for (const C8FixedEntry& e : out.fixed) {
                if (e.blend == blend && e.ps == ps) {
                    fixed = &e;
                    break;
                }
            }
            if (fixed == nullptr) {
                Core::NativeDraw::FixedInputs in;
                in.blend = blend, in.raster = out.raster, in.depth_stencil = out.depth_stencil;
                in.dsv = dsv, in.ps = ps;
                in.topology = 5;
                in.target7 = rtv[7] != 0;
                in.stencil_ref = 0;
                in.blend_factor = {0x3f800000u, 0x3f800000u, 0x3f800000u, 0x3f800000u};
                in.viewport = viewport;
                C8FixedEntry e{.blend = blend, .ps = ps};
                e.fixed = Core::NativeDraw::FixedStateFrom(in, &e.key);
                if (e.fixed == nullptr) {
                    return fail("fixed_state_null");
                }
                out.fixed.push_back(e);
                fixed = &out.fixed.back();
            }
            // the draw
            if (out.count == out.draws.size()) {
                out.draws.emplace_back();
            }
            C8DecalDraw& dr = out.draws[out.count++];
            dr.step = s, dr.blend = blend, dr.vs = vs, dr.ps = ps;
            dr.instances = std::max(static_cast<u32>(instances), 1u);
            dr.raw_instances = instances;
            G::DrawDesc& dd = dr.desc;
            dd.Clear();
            dd.kind = 1;
            dd.count = vertices;
            dd.first = 0;
            dd.instances = dr.instances;
            dd.vs = C8Ref(vs);
            dd.ps = C8Ref(ps);
            dd.fetch = 0;
            dd.input_layout = 0;
            dd.fixed = fixed->fixed;
            dd.fixed_key = fixed->key;
            dd.rtv_count = rtv_count;
            for (u32 i = 0; i < 8; ++i) {
                dd.rtv[i] = C8Ref(rtv[i]);
            }
            dd.dsv = C8Ref(dsv);
            dd.slots.assign(out.base.begin(), out.base.end());
            dd.slots[at_vs0].object = C8Ref(vs_srv0);
            const std::array<u64, 5> views = {view_0, view_d, view_e, view_1, view_2}; // pixel slots 23 .. 27 (0xa38 .. 0xa58)
            for (u32 i = 0; i < 5; ++i) {
                dd.slots[at_ps[i]].object = C8Ref(views[i]);
            }
            // slot 13's bytes: the block in a private buffer (never written to renderDev + 0x3990 per draw); past 0x1f0 the bytes UpdateSubresource would also send
            dd.constants.resize(out.cb_bytes);
            std::memcpy(dd.constants.data(), out.block.data(), std::min<u32>(out.cb_bytes, DecalStageBytes));
            if (out.cb_bytes > DecalStageBytes) {
                std::memcpy(dd.constants.data() + DecalStageBytes, reinterpret_cast<const void*>(rd + DecalStageBase + DecalStageBytes), out.cb_bytes - DecalStageBytes);
            }
        }
    }
    out.last_blend = blend;
    C8D().built.fetch_add(1, std::memory_order_relaxed);
    C8D().built_draws.fetch_add(out.count, std::memory_order_relaxed);
    return true;
}

/// The boundary before the first native draw (once per pass). What the legacy path does at its first draw or in its prologue and the native draws do not:
///  - the in-place Map this thread has pending is taken (TakePendingDynamicMap, as the first captured draw would take it);
///  - the targets' usage flags and last-use stamps (ApplyTargetSideEffects at the first draw with new targets; idempotent, so applied unconditionally);
///  - the default object's lookup, which the loop makes for its side effect (adapter).
void C8DecalBegin(const DPlan& plan) {
    const u64 ctx = plan.ctx;
    Core::NativeDraw::FlushPendingMaps();
    const u32 stamp = R<u32>(ctx + 0x47ac);
    const u32 count = R<u32>(ctx + 0x4484);
    for (u32 slot = 0; slot < count && slot < 7; ++slot) {
        const u64 view = R<u64>(ctx + 0x4488 + slot * 8);
        if (view == 0) {
            continue;
        }
        if (const u64 resource = R<u64>(view + 0x30); resource != 0) {
            if (R<u32>(resource + 0x14c) == 1) {
                W<u32>(resource + 0x14c, 2);
            }
            W<u32>(resource + 0x134, R<u32>(resource + 0x134) | (0x40u << slot));
        }
        W<u32>(view + 0x2c, stamp);
    }
    if (const u64 dsv = R<u64>(ctx + 0x44d0); dsv != 0) {
        if (const u64 resource = R<u64>(dsv + 0x30); resource != 0) {
            W<u8>(resource + 0x135, R<u8>(resource + 0x135) | 0x40);
        }
        W<u32>(dsv + 0x2c, stamp);
    }
    const u64 object_list = R<u64>(R<u64>(Global(GlobalContext)) + 0x38);
    C8D().adapter_default_lookup.fetch_add(1, std::memory_order_relaxed);
    Core::C8::NoteAdapter(Core::C8::Pass::Decal, Core::C8::AdapterKind::DefaultLookup);
    HandleLookup(plan.render_device, R<u64>(object_list + 0x50));
}

/// What C8DecalEnd does outside the device context words: written in a live run, only reported in a dry run (verify).
struct C8BoundaryDevice {
    s32 rd10_add{0}, rd14_add{0};  // renderDev + 0x10 / + 0x14 (draws, 2 x instances)
    u32 stamp{0};                  // the last-use stamp (ctx + 0x47ac) put at + 0x2c of every object in `stamped`
    std::vector<u64> stamped;      // raster, depth-stencil, then each distinct vertex shader, pixel shader and blend object of the draws, in draw order
    u64 fwd_block_hash{0};         // the bytes of the user table block (ctx + 0x13048 / 0x13070 point at it)
};

/// The boundary after the native draws (once per pass): the state the loop leaves in the device context and the engine objects for the passes after it
/// (contract section 4, E1 .. E9). The draws themselves read none of it. `emitted`: the draws DrawNative took.
/// `t`: the target of the context words. Live: the device context. Dry (verify; `dry` true): a private copy of the context taken before the reference ran; the engine
/// calls (frame ring, UpdateSubresource), the device words and the object stamps are not made or written but reported in `dev`, and the table pointers are not
/// written (a fresh ring block has a fresh address: its content is reported instead).
void C8DecalEnd(const DPlan& plan, const C8DecalPass& pass, u32 emitted, Target& t, bool dry, C8BoundaryDevice& dev) {
    const u64 rd = plan.render_device, ctx = plan.ctx;
    dev = C8BoundaryDevice{};
    const auto raster_object = [&](u64 object) {
        if (t.Get<u64>(0x46c8) != object) {
            t.Set<u64>(0x46c8, object);
            t.Set<u8>(0x46d8, 1);
        }
    };
    // The prologue's state words. They persist: the epilogue does not reset blend, depth-stencil, the input layout or the constant buffer slots, and the composite and the
    // next Batch of TransparentListPass set only their own. Blend: the last state object the loop selected, with its factors and mask.
    raster_object(R<u64>(rd + 0x3bf8));
    t.Set<u64>(0x46f0, pass.last_blend);
    t.Set<u64>(0x46f8, 0x3f8000003f800000ull);
    t.Set<u64>(0x4700, 0x3f8000003f800000ull);
    t.Set<u32>(0x4708, 0xffffffffu);
    t.Set<u8>(0x470c, 1);
    t.Set<u64>(0x46e0, R<u64>(rd + 0x3c40));
    t.Set<u32>(0x46e8, 0);
    t.Set<u8>(0x46ec, 1);
    t.Set<u64>(0x68, 0);
    {
        const u64 buffer_a = R<u64>(rd + 0x3980), buffer_b = R<u64>(rd + 0x3b80);
        t.Set<u64>(0x2e0, buffer_a);
        t.Set<u64>(0x2e8, buffer_b);
        t.Set<u64>(0x360, buffer_a);
        t.Set<u64>(0x368, buffer_b);
    }
    // E8: the forward prologue's user tables (0x13048 pixel, 0x13070 vertex) and their capacities persist after the pass: a fresh frame-ring block with the same bytes
    // (adapter: the engine's frame allocator). Its shader resource slots are wiped by the epilogue and not written.
    {
        if (t.Get<u32>(0x13088) < 2) {
            t.Set<u32>(0x13088, 2);
        }
        if (t.Get<u32>(0x13060) < 2) {
            t.Set<u32>(0x13060, 2);
        }
        dev.fwd_block_hash = Core::C8::Hash64(pass.fwd_block.data(), pass.fwd_block.size());
        if (!dry) {
            const u64 holder = R<u64>(Global(GlobalDeviceHolder));
            u8* block = reinterpret_cast<u8*>(reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64)>(Global(FunctionAllocFrameGarlic))(R<u64>(holder + 0x10238), 0x340, 4));
            C8D().adapter_frame_ring.fetch_add(1, std::memory_order_relaxed);
            Core::C8::NoteAdapter(Core::C8::Pass::Decal, Core::C8::AdapterKind::FrameRing);
            if (block != nullptr) {
                std::memcpy(block, pass.fwd_block.data(), pass.fwd_block.size());
                t.Set<u64>(0x13070, reinterpret_cast<u64>(block));
                t.Set<u64>(0x13048, reinterpret_cast<u64>(block));
            } else {
                C8D().adapter_frame_ring_null.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
    // E6: renderDev + 0x3990 holds the last primitive's block and the buffer at renderDev + 0x3b80 was last updated from it: one update with the same bytes
    // (adapter). With no primitive updated the loop wrote only the pass part and made no update.
    if (!dry) {
        std::memcpy(reinterpret_cast<void*>(rd + DecalStageBase), pass.block.data(), DecalStageBytes);
    }
    if (pass.updated) {
        if (!dry) {
            C8D().adapter_update_subresource.fetch_add(1, std::memory_order_relaxed);
            Core::C8::NoteAdapter(Core::C8::Pass::Decal, Core::C8::AdapterKind::UpdateSubresource);
            Timed(CallId::DecalUpdate, [&] {
                ::Core::NativeDraw::UpdateSubresource(ctx, R<u64>(rd + 0x3b80), rd + DecalStageBase); // (C8 JS leaves: UpdateSubresource; the switch off: the virtual as before)
            });
        }
        // The per-primitive words the loop writes at every updated primitive (idempotent: their last value)
        t.Set<u64>(0x58, 0);
        t.Set<u64>(0x60, 0x39);
        if (t.Get<u32>(0x4480) != 5) {
            t.Set<u32>(0x4480, 5);
            t.Or8(0x447c, 1);
        }
    }
    if (pass.drew) {
        // E2: the shader pair of the last primitive with a variant, reference counted once (the pass's pair is released, the last one counted; a dry target counts
        // nothing); the dirty bits as the loop's SetShader calls left them
        SetShader(t, 0x4698, pass.last_vs, 1);
        SetShader(t, 0x4690, pass.last_ps, 2);
        t.Or8(0x46a0, static_cast<u8>((pass.vs_changed ? 1 : 0) | (pass.ps_changed ? 2 : 0)));
        if (t.Get<s32>(0x4724) != pass.last_instances) {
            t.Set<s32>(0x4724, pass.last_instances); // (left > 1 as the loop leaves it: the backend's R5 rule resets it for the next draw)
        }
        // E7: FUN_02488430(ctx, 0): the index buffer base and type back to zero; its SET_INDEX_BASE packet is not read under the backend and is not made
        if (t.Get<u32>(0x278) != 0x200) {
            if (t.Get<u64>(0x4470) != 0) {
                t.Set<u64>(0x4470, 0);
            }
            if (t.Get<s32>(0x4478) != 0) {
                t.Set<s32>(0x4478, 0);
            }
        }
        t.Set<u64>(0x479c, 0);
    }
    if (emitted != 0) {
        // E3: PrepareDrawSideEffects of the inline draws, once: 0x47a0, the first vertex shadows of the last vertex shader, the last-use stamps of every state object
        // and shader the pass drew with
        t.Set<u32>(0x47a0, 0);
        if (const u64 vs = t.Get<u64>(0x4698); vs != 0) {
            const u32 vertex_location = R<u8>(vs + 0x30 + 0xe8);
            const u32 instance_location = R<u8>(vs + 0x30 + 0xe9);
            if (vertex_location == 0) {
                t.Set<u32>(0x4764 + 2 * 4, 0);
            } else {
                t.Set<u32>(0x472c + 2 * 4, t.Get<u32>(0x479c));
                t.Set<u32>(0x4764 + 2 * 4, vertex_location);
            }
            if (instance_location == 0) {
                t.Set<u32>(0x4780 + 2 * 4, 0);
            } else {
                t.Set<u32>(0x4748 + 2 * 4, t.Get<u32>(0x47a0));
                t.Set<u32>(0x4780 + 2 * 4, instance_location);
            }
        }
        dev.stamp = t.Get<u32>(0x47ac);
        dev.stamped.reserve(8);
        const auto stamp_object = [&](u64 object) {
            if (object != 0 && std::find(dev.stamped.begin(), dev.stamped.end(), object) == dev.stamped.end()) {
                dev.stamped.push_back(object);
                if (!dry) {
                    W<u32>(object + 0x2c, dev.stamp);
                }
            }
        };
        stamp_object(pass.raster);
        stamp_object(pass.depth_stencil);
        u32 ctx_vertices = 0;
        s32 triangles = 0;
        for (u32 i = 0; i < emitted; ++i) {
            const C8DecalDraw& dr = pass.draws[i];
            stamp_object(dr.vs);
            stamp_object(dr.ps);
            stamp_object(dr.blend);
            ctx_vertices += static_cast<u32>(dr.raw_instances) * dr.desc.count; // (TakeDrawImpl: ctx + 0x38 += ctx + 0x4724 * count, unclamped)
            triangles += dr.raw_instances * 2;                                  // (the loop: renderDev + 0x14 += instances * 2)
        }
        // E1: the counters, with the sums of the emitted draws: the context's (ctx + 0x30 draws, + 0x38 instances x vertices) and the device's (+ 0x10, + 0x14)
        t.Set<u32>(0x30, t.Get<u32>(0x30) + emitted);
        t.Set<u32>(0x38, t.Get<u32>(0x38) + ctx_vertices);
        dev.rd10_add = static_cast<s32>(emitted);
        dev.rd14_add = triangles;
        if (!dry) {
            W<s32>(rd + 0x10, R<s32>(rd + 0x10) + dev.rd10_add);
            W<s32>(rd + 0x14, R<s32>(rd + 0x14) + dev.rd14_add);
        }
    }
    // E9: the epilogue: every shader resource slot of both stages zero (TransparentListPass's next Batch, the composite and FurShells set only their own), and the
    // raster state the loop leaves when a mesh entered
    {
        const std::array<u8, 0x400> zeros{};
        t.Put(0x580, zeros.data(), 0x400);
        t.Put(0x980, zeros.data(), 0x400);
        if (plan.any_mesh) {
            raster_object(R<u64>(rd + 0x3bf0));
        }
    }
}

/// C8c verify of the boundary: the device context words C8DecalEnd writes (and the counters it adds to), in a fixed order. Not compared (and why):
///  - the shader objects' reference counts (+ 8): the dry run cannot apply them without changing the engine's objects, and the loop's per-draw add / release pairs
///    are not observable afterwards; the slot words (0x4698 / 0x4690, the pointers) are compared;
///  - the table pointers 0x13048 / 0x13070: a fresh ring block per pass on each side (address-free rule); their equality and the block's bytes are compared;
///  - renderDev + 0x3b80's V# and generation (renamed by UpdateSubresource to a new ring address); the block's bytes at renderDev + 0x3990 are compared;
///  - the begin boundary's target flags and stamps (idempotent, and applied again by the next captured draw with new targets).
struct C8BoundaryWord {
    u32 offset, size;
};
constexpr std::array<C8BoundaryWord, 35> C8BoundaryWords = {{
    {0x46c8, 8}, {0x46d8, 1}, {0x46f0, 8}, {0x46f8, 8}, {0x4700, 8}, {0x4708, 4}, {0x470c, 1}, {0x46e0, 8}, {0x46e8, 4}, {0x46ec, 1}, {0x68, 8},   {0x2e0, 8},
    {0x2e8, 8},  {0x360, 8}, {0x368, 8},  {0x13060, 4}, {0x13088, 4}, {0x58, 8},  {0x60, 8},   {0x4480, 4}, {0x447c, 1}, {0x4698, 8}, {0x4690, 8}, {0x46a0, 1},
    {0x4724, 4}, {0x4470, 8}, {0x4478, 4}, {0x479c, 4}, {0x47a0, 4}, {0x4734, 4}, {0x476c, 4}, {0x4750, 4}, {0x4788, 4}, {0x30, 4},  {0x38, 4},
}};
constexpr u32 C8TagDevice = 0x80000000u, C8TagSpecial = 0x40000000u;

/// One boundary entry: the word's tag in the high half (context offset; | C8TagDevice for a render device word; | C8TagSpecial for a hash or a stamp), the low
/// 32 bits of a hash of its bytes (the value itself for words of 4 bytes or less)
Core::C8::SideEffect C8Effect(u32 tag, const void* bytes, u32 size) {
    u32 low = 0;
    if (size <= 4) {
        std::memcpy(&low, bytes, size);
    } else {
        low = static_cast<u32>(Core::C8::Hash64(bytes, size));
    }
    return {Core::C8::Effect::Other, (u64{tag} << 32) | low};
}

/// The boundary entries of one side. `words`: the context words after the pass (the live context for the reference, the dry copy for the candidate).
/// `block`: renderDev + 0x3990's bytes after the pass; `rd10_add` / `rd14_add`: the device counters' increase; `tables_hash`: the user table block's bytes,
/// `tables_same`: 0x13048 and 0x13070 hold the same block; `stamped` / `stamp_of`: the stamp each listed object holds after the pass.
template <class StampOf>
void C8BoundaryEffects(const u8* words, const u8* block, s32 rd10_add, s32 rd14_add, u64 tables_hash, bool tables_same, const std::vector<u64>& stamped,
                       StampOf&& stamp_of, std::vector<Core::C8::SideEffect>& out) {
    out.clear();
    for (const C8BoundaryWord& w : C8BoundaryWords) {
        out.push_back(C8Effect(w.offset, words + w.offset, w.size));
    }
    out.push_back(C8Effect(C8TagSpecial | 0x580, words + 0x580, 0x800)); // E9: both stages' shader resource tables
    out.push_back(C8Effect(C8TagDevice | 0x10, &rd10_add, 4));             // E1
    out.push_back(C8Effect(C8TagDevice | 0x14, &rd14_add, 4));
    out.push_back(C8Effect(C8TagDevice | DecalStageBase, block, DecalStageBytes)); // E6
    out.push_back(C8Effect(C8TagSpecial | 0x13048, &tables_hash, 8));               // E8
    const u32 same = tables_same ? 1 : 0;
    out.push_back(C8Effect(C8TagSpecial | 0x13070, &same, 4));
    for (u32 i = 0; i < stamped.size(); ++i) { // E3
        const u32 stamp = stamp_of(i);
        out.push_back(C8Effect(C8TagSpecial | 0x2c0000 | i, &stamp, 4));
    }
}

enum class C8PilotResult : u8 { Refused, Executed, Failed };

/// Pilot: the pass through the typed backend entry.
///  Refused (`why` set): a draw the backend would not take, found before any draw was issued; the caller runs the whole pass on the original path this frame.
///    (The begin boundary may have run: it is idempotent and the original path does the same.)
///  Executed: every draw issued and the end boundary applied.
///  Failed: the backend dropped or refused a draw after the first was issued; the rest are never issued, the end boundary is applied for the whole pass and the
///    family is switched off.
/// `emitted`: the draws the backend took.
/// rev3 (c8t-attribution.md, producer counter scheme): a pilot pass's per-draw results folded into the family's counters. Complete: a success. Anything else
/// is partial (never a success, never replayed); a mid-pass rejection counts as partial_rejected, not as a submit failure; only a real drop
/// (Graphics::PassTally::RealFailure) counts as submit_failed and switches the family off (tolerated and injected drops fail their own pass only).
template <class State>
C8PilotResult C8PilotFinish(State& st, const Core::Vkb::Graphics::PassTally& tally) {
    namespace G = Core::Vkb::Graphics;
    st.native_draws.fetch_add(tally.recorded, std::memory_order_relaxed);
    st.partial_rejected.fetch_add(tally.rejected_mid, std::memory_order_relaxed);
    st.dropped_tolerated.fetch_add(tally.dropped_tolerated, std::memory_order_relaxed);
    st.dropped_injected.fetch_add(tally.dropped_injected, std::memory_order_relaxed);
    if (tally.Of() != G::PassTally::Verdict::Complete) {
        st.partial_passes.fetch_add(1, std::memory_order_relaxed);
        if (tally.RealFailure()) {
            st.submit_failed.fetch_add(1, std::memory_order_relaxed);
            st.disabled.store(true, std::memory_order_relaxed);
        }
        return C8PilotResult::Failed;
    }
    st.native_passes.fetch_add(1, std::memory_order_relaxed);
    return C8PilotResult::Executed;
}

C8PilotResult C8DecalPilot(const DPlan& plan, const C8DecalPass& pass, const char*& why, u32& emitted) {
    namespace G = Core::Vkb::Graphics;
    emitted = 0;
    for (u32 i = 0; i < pass.count; ++i) {
        G::NativeWhy w{};
        if (!G::CanDrawNative(pass.draws[i].desc, &w)) {
            why = C8WhyName(w);
            return C8PilotResult::Refused;
        }
    }
    const u64 captured_before = Core::NativeDraw::ThreadCapturedDraws(); // capture-hook leak gate (must not move inside a native pass)
    C8DecalBegin(plan);
    const G::Site site{.ghidra = DecalDrawSite, .family = static_cast<u8>(Core::C8::Pass::Decal)};
    G::PassTally tally;
    for (u32 i = 0; i < pass.count; ++i) {
        const G::DrawResult res = G::DrawNativeEx(pass.draws[i].desc, site);
        if (res.outcome == G::DrawOutcome::Rejected && tally.Issued() == 0) {
            // refused before anything was issued (nothing was done): the original path takes the whole pass
            why = res.why == G::NativeWhy::Count ? "vkb_refused_at_draw" : C8WhyName(res.why);
            return C8PilotResult::Refused;
        }
        tally.Note(res);
        if (!res.Issued()) {
            break; // (a late rejection: partial)
        }
        ++emitted;
        if (res.outcome == G::DrawOutcome::Dropped) { // accepted, then dropped on THIS thread: the pass failed; nothing is re-issued
            break;
        }
    }
    C8BoundaryDevice dev;
    Target t;
    t.live = true;
    t.base = reinterpret_cast<u8*>(plan.ctx);
    C8DecalEnd(plan, pass, emitted, t, false, dev);
    if (const u64 leaked = Core::NativeDraw::ThreadCapturedDraws() - captured_before; leaked != 0) {
        // a draw went through the context capture hook inside the native pass: counted against the bypass gate (legacy_calls_on_native_instances)
        Core::C8::NoteLegacy(Core::C8::Pass::Decal, Core::C8::LegacyKind::Recapture, leaked, Core::C8::LegacyScope::NativeInstance);
    }
    return C8PilotFinish(C8D(), tally);
}

/// Outcheck (TLG_C8_MODE=outcheck): which verify instances are checked (the first 8, then 1 in TLG_C8_OUTCHECK_EVERY, default 32) and whether every 4th checked one is
/// a positive control (TLG_C8_OUTCHECK_CONTROL=1).
struct C8OutcheckConfig {
    u64 every{32};
    bool control{false};
    char control_kind{'1'}; ///< 1: flip the first draw's owned constant byte 0; 2: issue no native draw (N = the saved targets: caught iff the pass changes a pixel); 3: leave out the middle draw
    bool every_control{false}; ///< C8d (TLG_C8_OUTCHECK_CONTROL=4): kind 2 on every sampled G-buffer check (the other families: kind 2 on every fourth, as 2)
    /// C8d (TLG_C8_OUTCHECK_CONTROL=aa): the A/A control of the worker families (G-buffer, spot): the "native" step is the legacy run of the chunk / view again
    /// (C8OutcheckAA), reported under Meta.view | C8OutcheckAAView; any difference there is the outcheck's own (input moved between the two runs). The
    /// render-thread families (decal, Z views) are not changed by it (they run their native step, no control).
    bool aa{false};
    /// C8 rev3 (spot view outcheck, TLG_C8_OUTCHECK_CONTROL=swap): the swap-slot control: every fourth sampled check draws the plan into the OTHER atlas
    /// slot's depth view (drawn before that slot's own clear in A4h order), so the checked slot keeps its saved pre-state: caught iff the pass changes a texel
    bool swap{false};
    /// (r3p8, review H3) TLG_C8_OUTCHECK_CONTROL=material: the S1 view's N+1 material control (the alpha-tested casters bind the newer stored version)
    bool material{false};
};
constexpr u64 C8OutcheckAAView = 0x10000; // (an A/A check's Meta.view: the family's key | this)
const C8OutcheckConfig& C8OC() {
    static const C8OutcheckConfig cfg = [] {
        C8OutcheckConfig c;
        if (const char* e = std::getenv("TLG_C8_OUTCHECK_EVERY"); e != nullptr && e[0] != 0) {
            c.every = std::max<u64>(std::strtoull(e, nullptr, 10), 1);
        }
        const char* k = std::getenv("TLG_C8_OUTCHECK_CONTROL");
        c.control = k != nullptr && (k[0] == '1' || k[0] == '2' || k[0] == '3' || k[0] == '4');
        c.control_kind = c.control ? (k[0] == '4' ? '2' : k[0]) : '1';
        c.every_control = c.control && k[0] == '4';
        c.aa = k != nullptr && std::strcmp(k, "aa") == 0;
        c.swap = k != nullptr && std::strcmp(k, "swap") == 0;
        c.material = k != nullptr && std::strcmp(k, "material") == 0;
        Core::C8::SetOutcheckReport(&Core::Vkb::Stream::Outcheck::Report);
        return c;
    }();
    return cfg;
}

/// Outcheck, before the original pass of a sampled verify instance: the native pass must be possible as a whole (it replaces the original's output); its targets
/// (each distinct colour view the draws name, and the depth stencil view when a draw's fixed state may write it) are saved. Null: not checked (counted by reason).
Core::Vkb::Stream::Outcheck::Check* C8OutcheckBegin(const C8DecalPass& pass, const Core::C8::PassIdentity& id, bool& control) {
    namespace G = Core::Vkb::Graphics;
    namespace O = Core::Vkb::Stream::Outcheck;
    C8DecalState& c = C8D();
    const C8OutcheckConfig& cfg = C8OC();
    const u64 seen = c.oc_seen.fetch_add(1, std::memory_order_relaxed);
    if (seen >= 8 && seen % cfg.every != 0) {
        return nullptr;
    }
    if (pass.count == 0) {
        O::Skip("no_native_draws");
        return nullptr;
    }
    for (u32 i = 0; i < pass.count; ++i) {
        G::NativeWhy w{};
        if (!G::CanDrawNative(pass.draws[i].desc, &w)) {
            O::Skip(C8WhyName(w)); // (before the reference: a variant it has not made yet shows as vkb_variant_missing)
            return nullptr;
        }
    }
    std::array<O::Target, 9> targets{};
    u32 n = 0;
    const auto add = [&](const G::ObjectRef& r, bool depth) {
        if (r.object == 0) {
            return;
        }
        const u64 view_id = r.id != 0 ? r.id : R<u64>(r.object + 0x10);
        for (u32 i = 0; i < n; ++i) {
            if (targets[i].view_id == view_id) {
                return;
            }
        }
        targets[n++] = {.view_id = view_id, .depth = depth};
    };
    bool depth_written = false;
    for (u32 i = 0; i < pass.count; ++i) {
        const G::DrawDesc& dd = pass.draws[i].desc;
        for (u32 cb = 0; cb < 8 && n < 8; ++cb) {
            if (cb < dd.rtv_count || cb == 7) {
                add(dd.rtv[cb], false);
            }
        }
        depth_written = depth_written || (dd.fixed != nullptr && G::WritesDepthStencil(*dd.fixed));
    }
    if (depth_written) {
        add(pass.draws[0].desc.dsv, true); // (every draw of the pass has the pass's depth stencil view)
    }
    const u64 k = c.oc_sampled.fetch_add(1, std::memory_order_relaxed);
    control = cfg.control && k % 4 == 3;
    const O::Meta meta{.frame = Core::DebugServer::PresentCount(), .view = id.view, .seq = id.frame, .control = control};
    const char* why = nullptr;
    return O::Begin(std::span<const O::Target>{targets.data(), n}, meta, why);
}

/// Outcheck, after the original pass: its output to R and the saved targets back; then the native pass (DrawNative per draw; no C8DecalBegin / C8DecalEnd, the
/// original already applied the context boundary, and DrawNative writes no context word); then its output to N. A control flips the first draw's owned constant
/// byte 0 (as the checker's FlipConstByte) for its DrawNative only. A native draw refused or dropped: the targets get R back and the check is dropped.
void C8OutcheckNative(C8DecalPass& pass, Core::Vkb::Stream::Outcheck::Check* check, bool control) {
    namespace G = Core::Vkb::Graphics;
    namespace O = Core::Vkb::Stream::Outcheck;
    O::Reference(check);
    std::vector<u8>& flip = pass.draws[0].desc.constants;
    const char kind = C8OC().control_kind;
    const bool flipped = control && kind == '1' && !flip.empty();
    const u32 skip_from = control && kind == '2' ? 0u : control && kind == '3' ? pass.count / 2 : ~0u; // control: the draws left out
    const u32 skip_to = control && kind == '2' ? pass.count : control && kind == '3' ? pass.count / 2 + 1 : 0u;
    if (flipped) {
        flip[0] ^= 0x01;
    }
    const G::Site site{.ghidra = DecalDrawSite, .family = static_cast<u8>(Core::C8::Pass::Decal)};
    u32 emitted = 0;
    bool failed = false;
    for (u32 i = 0; i < pass.count; ++i) {
        if (i >= skip_from && i < skip_to) {
            continue;
        }
        if (!G::DrawNative(pass.draws[i].desc, site)) {
            failed = true;
            break;
        }
        ++emitted;
        if (G::LastDrawResult().outcome == G::DrawOutcome::Dropped) {
            failed = true;
            break;
        }
    }
    if (flipped) {
        flip[0] ^= 0x01; // (DrawNative copied the bytes: the description is the verify candidate's again)
    }
    C8D().oc_native_draws.fetch_add(emitted, std::memory_order_relaxed);
    if (failed) {
        O::Abort(check, emitted == 0 && skip_from != 0 ? "native_refused_at_draw" : "native_failed");
        return;
    }
    C8D().oc_native_passes.fetch_add(1, std::memory_order_relaxed);
    O::Finish(check);
}

/// Verify: the reference pass's records (from the backend's sink) and the candidate's (DescribeNative now, after the reference made any variant the backend lacked),
/// paired by primitive, plus both sides' boundary entries (`ref_effects`, `cand_effects`). Then both go to the checker.
///  - A reference draw the sink did not get drops the pair: unresolved (never a match).
///  - A candidate draw the backend would not describe: VariantMissing means the candidate's variant key differs from every variant the reference made (wrong fixed
///    state, targets or SRV classes): a placeholder record (no program keys, the state words with an unknown variant key) stands in for it, so the pair is a
///    mismatch; unless the reference also dropped that draw (unresolved). Any other refusal (ObjectStale, SlotMissing ...) is unresolved.
///  - A draw only one side has stays (missing / extra).
/// True: every candidate draw was described (the instance is eligible); false: the instance counts as a fallback (vkb_describe_refused).
bool C8DecalCompare(const C8DecalPass& cand, const Core::C8::PassRecord& ref, const DRefObserver& obs, const Core::C8::PassIdentity& id,
                    std::vector<Core::C8::SideEffect>&& ref_effects, std::vector<Core::C8::SideEffect>&& cand_effects) {
    namespace G = Core::Vkb::Graphics;
    C8DecalState& c = C8D();
    Core::C8::PassRecord ref_out, cand_out;
    ref_out.id = id;
    cand_out.id = id;
    ref_out.effects = std::move(ref_effects);
    cand_out.effects = std::move(cand_effects);
    const auto put = [](Core::C8::PassRecord& out, const Core::C8::DrawRecord& src) {
        Core::C8::DrawRecord& r = out.draws.emplace_back(src);
        r.epoch = out.id.epoch;
        r.frame = out.id.frame;
        r.view = out.id.view;
        r.pass_index = out.id.pass_index;
        r.ordinal = static_cast<u32>(out.draws.size() - 1);
    };
    thread_local Core::C8::DrawRecord described;
    bool unresolved = false, described_all = true;
    size_t i = 0, j = 0, k = 0; // i: the reference's issued draws, k: its records, j: the candidate's draws
    while (i < obs.steps.size() || j < cand.count) {
        const u32 rs = i < obs.steps.size() ? obs.steps[i] : ~0u;
        const u32 cs = j < cand.count ? cand.draws[j].step : ~0u;
        const bool take_ref = rs != ~0u && rs <= cs;
        const bool take_cand = cs != ~0u && cs <= rs;
        const Core::C8::DrawRecord* r = nullptr;
        bool ref_dropped = false; // issued, but the sink got no record
        if (take_ref) {
            if (obs.captured[i] != 0 && k < ref.draws.size()) {
                r = &ref.draws[k];
            }
            ref_dropped = obs.captured[i] == 0;
            k += obs.captured[i] != 0 ? 1 : 0;
            ++i;
        }
        bool have_cand = false, placeholder = false;
        if (take_cand) {
            const G::DrawDesc& dd = cand.draws[j].desc;
            described = Core::C8::DrawRecord{};
            have_cand = G::DescribeNative(dd, described);
            (have_cand ? c.verify_described : c.verify_describe_refused).fetch_add(1, std::memory_order_relaxed);
            if (!have_cand) {
                described_all = false;
                G::NativeWhy w{};
                if (!G::CanDrawNative(dd, &w) && w == G::NativeWhy::VariantMissing && !ref_dropped) {
                    described = Core::C8::DrawRecord{};
                    const std::array<u32, 8> words = {dd.kind, dd.count, dd.first, 0u, dd.instances, dd.rtv_count, 0xffffffffu, 0xffffffffu};
                    described.SetState(words.data(), static_cast<u32>(words.size()));
                    described.args = {dd.count, dd.instances, dd.first};
                    placeholder = true;
                    c.verify_variant_missing.fetch_add(1, std::memory_order_relaxed);
                }
            }
            ++j;
        }
        const bool cand_record = have_cand || placeholder;
        if (take_ref && take_cand && r != nullptr && cand_record) {
            put(ref_out, *r);
            put(cand_out, described);
        } else if (take_ref && !take_cand && r != nullptr) {
            put(ref_out, *r);
        } else if (take_cand && !take_ref && cand_record) {
            put(cand_out, described);
        } else {
            unresolved = true;
            c.verify_unresolved_draws.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (k != ref.draws.size()) {
        unresolved = true; // (records the observer did not see issued: not expected)
    }
    ref_out.unresolved = unresolved;
    cand_out.unresolved = unresolved;
    Core::C8::Submit(Core::C8::Side::Reference, std::move(ref_out));
    Core::C8::Submit(Core::C8::Side::Candidate, std::move(cand_out));
    return described_all;
}

nlohmann::json C8DecalReport() {
    C8DecalState& c = C8D();
    const auto v = [](const std::atomic<u64>& a) { return a.load(std::memory_order_relaxed); };
    nlohmann::json kinds = nlohmann::json::object();
    for (u32 k = 0; k < c.kind_views.size(); ++k) {
        if (v(c.kind_views[k]) != 0) {
            kinds[std::to_string(k)] = {{"views", v(c.kind_views[k])}, {"native_views", v(c.kind_native[k])}};
        }
    }
    size_t cached = 0;
    {
        std::scoped_lock lock{c.mutex};
        cached = c.variants.size();
    }
    return {{"disabled_by_submit_failure", c.disabled.load(std::memory_order_relaxed)},
            {"passes_built", v(c.built)},
            {"draws_built", v(c.built_draws)},
            {"pilot_passes_native", v(c.native_passes)},
            {"pilot_draws_native", v(c.native_draws)},
            {"pilot_submit_failed", v(c.submit_failed)},
            {"pilot_tally", {{"partial_passes", v(c.partial_passes)}, {"partial_rejected", v(c.partial_rejected)}, {"dropped_tolerated", v(c.dropped_tolerated)},
                             {"dropped_injected", v(c.dropped_injected)}}},
            {"variant_cache", {{"entries", cached}, {"hits", v(c.cache_hits)}, {"misses", v(c.cache_misses)}, {"resets", v(c.cache_resets)}, {"no_variant", v(c.variant_null)}}},
            {"verify", {{"reference_draws_issued", v(c.ref_issued)}, {"reference_draws_captured", v(c.ref_captured)}, {"candidate_draws_described", v(c.verify_described)},
                        {"candidate_draws_refused", v(c.verify_describe_refused)}, {"candidate_variant_missing_as_mismatch", v(c.verify_variant_missing)},
                        {"draws_unresolved", v(c.verify_unresolved_draws)}}},
            {"adapters", {{"find_variant", v(c.adapter_find_variant)}, {"default_lookup", v(c.adapter_default_lookup)}, {"frame_ring", v(c.adapter_frame_ring)},
                          {"frame_ring_null", v(c.adapter_frame_ring_null)}, {"update_subresource", v(c.adapter_update_subresource)}}},
            {"views_by_kind", kinds},
            {"outcheck", {{"verify_instances_seen", v(c.oc_seen)}, {"sampled", v(c.oc_sampled)}, {"native_passes", v(c.oc_native_passes)}, {"native_draws", v(c.oc_native_draws)}}}};
}

// ------------------------------------------------------------------------------------------------------------------------------- C8c: the spot shadow view
// C8c (native plan/c8/c8c-spotlight-contract.md; TLG_C8_MODE=verify|outcheck|pilot with TLG_C8_PASSES=spot): the spot atlas Z pass of slots 0 / 1 (views 1 / 2),
// which ParKick hands to a P1 worker, as explicit draws (Core::Vkb::Graphics::DrawDesc, kinds 0 indexed and 2 indirect). The per-instance decision (mode, live
// switch, identity) is made at ParKick on the render thread and carried in ParTask; the description, the reference, the compare, the native draws and the
// boundary run on the worker, inside the task's splice.
//   description  C8BuildSpotPass: from the scan's plan, the context snapshot (ps.snapshots[slot]), the render device snapshot and the resource set's buffer object
//                as the hand-over left them, following Generate's order and skip rules. The slot words the pass writes are kept in a private word image (never a
//                context); CB 12 (the resource set's matrices block) and the instance group's data are owned bytes; every other constant buffer is the engine's
//                (the frozen clones of the snapshot); the visibility cache's answers are read once (C8SpotVisibility) and shared with the reference (H7).
//   verify       the legacy Generate runs as today (it draws) with the reference sink set on this worker; its records, paired by issue order with the candidate's
//                DescribeNative records, and both sides' boundary entries go to the checker.
//   pilot        CanDrawNative on every draw (a refusal: the legacy Generate takes the whole view, before any job of the pass), then DrawNative in plan order and
//                the boundary (C8SpotEnd); the capture counter of this thread is the leak gate.
// Boundary entries (contract section 5.1): E1 draws and triangles for the device counters; E2 the last-use stamps (each distinct object, the snapshot's stamp);
// E3 the variant stored behind each primitive record; E6 the skip counts (unlearned, refused, resource set and group failures). Excluded: E4 (the arena size
// the next hand-over allocates: a sizing hint the native pass does not use; it stays as the legacy path learned it), E5 (the worker's clone renames: private),
// E7 (the splice's job order: not observable in a record; the draws' order is compared), E8 (the snapshot's end state: dead).
// Adapters (counted per pass at ParKick): group_publish (ParPublishGroups), frame_ring (ParSend's worker arena), atlas_clear, view_constants and
// decompress_depth (A4h's calls around the pass).

constexpr u64 SpotIndexedSite = 0x01c76433, SpotIndirectSite = 0x01c7640f; // the engine loop's draw sites (Target's defaults)

struct C8SpotDraw {
    Core::Vkb::Graphics::DrawDesc desc;
    u32 step{};
    s32 triangles{};
    u64 vs{}, ps{}, raster{};
    // where its owned bytes come from (verify re-reads them when the reference reads its own: C8SpotInterleave): CB 12's size (0: not owned; the bytes at 0);
    // the group's data at `group_at`: the staged bytes, then the engine half's tail (g_size 0: not owned)
    u32 cb12_size{0}, group_at{0};
    u64 g_staged{0}, g_value{0};
    u32 g_from{0}, g_size{0};
    u64 material{0}; // C8d: the step's material (its constant buffer slot words are read again at the draw: C8RereadMaterialCb)
    u64 record{0}, batch{0}; // C8d: the step's primitive record and batch (diagnostics)
    bool reread_swapped{false}; // C8d: the last C8RereadMaterialCb changed a slot
    bool reread_pre{false};     // C8d verify: read again before the reference draw (C8GbufPreDraw); the describe does not read it again
};
struct C8SpotRsEvent {
    u32 before_draw{}; // the draws described before it
    u64 material{};
    u32 n{};           // the matrices it copies into the staging block (16 bytes each)
};
struct C8SpotFixed {
    u64 raster{}, ps{};
    const VkbVulkan::FixedState* fixed{};
    std::array<u64, 24> key{};
};
/// The description of one spot pass (thread-local per worker, capacities reused) and its boundary
struct C8SpotPass {
    const char* reason{nullptr};
    std::vector<C8SpotDraw> draws; // [0, count)
    u32 count{0};
    std::vector<C8SpotFixed> fixed;
    std::vector<u64> stamped;                        // E2: distinct VS, PS, blend, raster, depth-stencil objects of the draws, in draw order
    std::vector<std::pair<u64, u64>> stores;         // E3: (record + 0x28's data object, variant), per step that reaches its shaders
    s64 triangles{0};                                // E1
    u32 refused{0}, unlearned{0}, rs_fail{0}, group_fail{0}; // E6, as Generate counts them on the worker
    u32 kind0{0}, kind2{0}, ps_null{0};              // census (stage 0)
    u32 stamp{0};                                    // the snapshot's ctx + 0x47ac
    u64 blend{0}, depth_stencil{0};                  // A4h's, for every draw of the pass
    std::unordered_map<u64, Core::Vkb::Graphics::ObjectRef> refs; // C8Ref memo (one pass)
    std::array<u8, ParStageBytes> stage0{};  // the staging block before the pass (verify replays the resource set's matrices over it)
    std::vector<C8SpotRsEvent> rs_events;    // each resource set update of the staging block, in order
};
thread_local C8SpotPass t_c8_spot;
thread_local std::vector<u8> t_c8_spot_culled;

struct C8SpotState {
    std::atomic<u64> seq{0};
    std::atomic<bool> disabled{false};
    std::atomic<u64> built{0}, built_draws{0}, build_faults{0}, native_passes{0}, native_draws{0}, submit_failed{0}, refused_pilot{0};
    std::atomic<u64> partial_passes{0}, partial_rejected{0}, dropped_tolerated{0}, dropped_injected{0}; // rev3 PassTally (c8t-attribution.md)
    std::atomic<u64> ref_issued{0}, ref_captured{0}, verify_described{0}, verify_describe_refused{0}, verify_unresolved_draws{0}, verify_variant_missing{0};
    std::atomic<u64> verify_arena_short{0}, verify_generate_faults{0};
    std::array<std::atomic<u64>, 16> kind_views{}, kind_native{};                 // coverage slot (atlas slot | cache bits << 2)
    std::array<std::atomic<u64>, 16> view_draws{}, view_triangles{}, view_tasks{}; // stage 0: every spot worker task (C8 on or off), by view
    std::array<std::atomic<u64>, 16> view_kind0{}, view_kind2{}, view_ps_null{};  // census from the described draws, by view
    std::array<std::array<std::atomic<u64>, static_cast<size_t>(Core::Vkb::Graphics::NativeWhy::Count)>, 16> refusals{}; // CanDrawNative refusals in verify, by view & 15
    std::atomic<u64> oc_seen{0}, oc_sampled{0}, oc_native_passes{0}, oc_native_draws{0};
    std::atomic<u64> pilot_retried_draws{0};
    std::atomic<u64> verify_engine_bytes_moved{0}, verify_engine_identity_differs{0}; // C8d: C8AdoptEngineRanges
    std::atomic<u64> material_cb_reread{0}; // C8d: draws whose material constant buffer object changed between the build and the draw / describe
    std::atomic<u64> verify_owned_moved{0}; // verify: candidate draws whose owned bytes changed between the build and the reference's read (re-read: C8SpotDescribeOne) // pilot: a draw DrawNative refused as ObjectStale mid-pass, taken after the refresh
    // ObjectStale references by scope (0 verify, 1 pilot, 2 outcheck) and binding class (C8SpotRefresh): the same object (id unchanged, generation taken again) or a
    // replaced one (the draw stays refused)
    std::array<std::array<std::atomic<u64>, 6>, 3> stale_refreshed{}, stale_replaced{};
};
C8SpotState& C8S() {
    static C8SpotState state;
    return state;
}

/// The coverage slot of a spot instance: atlas slot (0 .. 3) | the light view's cache bits (+ 0xa41 bits 0 / 1: the engine's cached spot shadow) << 2.
/// `scale`: data + 0xc (> 1: A4h draws border quads after the pass). Guarded (the pass record and the light view are the engine's).
u32 C8SpotKind(u64 desc, u32 view, float* scale, u32* cache_bits) {
    struct A {
        u64 desc;
        float scale;
        u32 bits;
    } a{desc, 0.0f, 0};
    (void)NativeDraw::GuardedCall(
        [](void* p) {
            auto* a = static_cast<A*>(p);
            const u64 light_view = R<u64>(a->desc + 0x28);
            if (light_view != 0) {
                a->bits = R<u8>(light_view + 0xa41) & 3u;
                if (const u64 data = R<u64>(light_view + 0x2c8); data != 0) {
                    a->scale = R<float>(data + 0xc);
                }
            }
        },
        &a);
    if (scale != nullptr) {
        *scale = a.scale;
    }
    if (cache_bits != nullptr) {
        *cache_bits = a.bits;
    }
    return ((view - 1) & 3u) | (a.bits << 2);
}

/// H7: the visibility cache's answer per step (1: culled, as Generate's worker branch reads it), read once for both sides of verify and for the candidate
void C8SpotVisibility(const Plan& plan, std::vector<u8>& culled) {
    culled.assign(plan.steps.size(), 0);
    for (const BatchLevel& level : plan.batches) {
        if (!level.visibility) {
            continue;
        }
        for (u32 s = level.first_step; s < level.first_step + level.step_count; ++s) {
            if (const u64 node = VisibilityNode(plan.visibility_owner, plan.steps[s].record); node != 0 && R<s32>(node + 8) == 2) {
                culled[s] = 1;
            }
        }
    }
}

struct C8SpotInputs {
    const u8* ctx{};       // the context snapshot (ParCtxBytes)
    const u8* rs_object{}; // the resource set's buffer object at the hand-over (0x200)
    const std::vector<u8>* culled{};
};

/// C8c: the spot pass `plan` (scanned on the worker, Ok) as explicit draws into `out`. Reads engine objects (guarded by the caller), takes the material reader lock
/// and the resource list spin lock as Generate does; writes nothing outside `out`. False: `out.reason`.
bool C8BuildSpotPass(const Plan& plan, const C8SpotInputs& in, C8SpotPass& out) {
    namespace G = Core::Vkb::Graphics;
    const u64 rd = plan.render_device; // (the render device snapshot)
    const u8* snap = in.ctx;
    const auto sw = [&](u32 offset) {
        u64 v;
        std::memcpy(&v, snap + offset, 8);
        return v;
    };
    const auto sw32 = [&](u32 offset) {
        u32 v;
        std::memcpy(&v, snap + offset, 4);
        return v;
    };
    out.reason = nullptr;
    out.count = 0;
    out.fixed.clear();
    out.stamped.clear();
    out.stores.clear();
    out.refs.clear();
    out.triangles = 0;
    out.refused = out.unlearned = out.rs_fail = out.group_fail = 0;
    out.kind0 = out.kind2 = out.ps_null = 0;
    out.stamp = sw32(0x47ac);
    const auto fail = [&](const char* reason) {
        out.reason = reason;
        return false;
    };
    const auto ref = [&](u64 object) -> G::ObjectRef {
        if (object == 0) {
            return {};
        }
        if (const auto it = out.refs.find(object); it != out.refs.end()) {
            return it->second;
        }
        const G::ObjectRef r = C8Ref(object);
        out.refs.emplace(object, r);
        return r;
    };
    if (sw(0x4680) != 0 || sw(0x4688) != 0 || sw32(0x130c8) == 0x200) {
        return fail("special_stage"); // (the backend draws vertex plus pixel pipelines only)
    }

    // ---- The slot words the pass writes (0 .. 0xd80: constant buffer and shader resource tables), in a private image seeded from the snapshot
    thread_local std::array<u8, 0xd80> words;
    std::memcpy(words.data(), snap, words.size());
    const auto put = [&](u32 offset, const void* bytes, u32 size) { std::memcpy(words.data() + offset, bytes, size); };
    const auto put64 = [&](u32 offset, u64 value) { std::memcpy(words.data() + offset, &value, 8); };
    const auto word = [&](u32 offset) {
        u64 v;
        std::memcpy(&v, words.data() + offset, 8);
        return v;
    };
    // the owned constant buffers: CB 12 (0x2e0 / 0x360, both stages) the resource set's block as its last update left it; 0x340 (stage 1 slot 8) the group's data
    thread_local std::vector<u8> cb12, cb_group;
    bool cb12_owned = false, group_owned = false;
    thread_local std::array<u8, ParStageBytes> stage; // the worker's staging block (rs_stage)
    stage.fill(0);
    const u64 rs_buffer_snap = R<u64>(rd + 0x2910 + 0xef0);
    const bool rs_clone_ok = rs_buffer_snap != 0; // (ParWork: no clone without the buffer at the hand-over)
    if (rs_clone_ok) {
        u32 size = 0;
        std::memcpy(&size, in.rs_object + 0x180, 4);
        std::memcpy(stage.data(), reinterpret_cast<const void*>(rd + 0x2910 + 0xe80), std::min<u32>(size, ParStageBytes));
    }
    out.stage0 = stage;
    out.rs_events.clear();
    u64 g_staged = 0, g_value = 0;
    u32 g_from = 0;

    // ---- The fixed inputs A4h left (blend, depth-stencil, factors, viewport, targets: the pass writes none of them)
    const u64 blend = sw(0x46f0), depth_stencil = sw(0x46e0), dsv = sw(0x44d0), target7 = sw(0x130e0);
    out.blend = blend, out.depth_stencil = depth_stencil;
    const u32 rtv_count = std::min<u32>(sw32(0x4484), 7);
    std::array<u32, 4> blend_factor{};
    std::array<u32, 6> viewport{};
    for (u32 i = 0; i < 4; ++i) {
        blend_factor[i] = sw32(0x46f8 + i * 4);
    }
    for (u32 i = 0; i < 6; ++i) {
        viewport[i] = sw32(0x44ec + i * 4);
    }
    const u8 stencil_ref = snap[0x46e8];
    std::array<u64, 2 * 16> sampler{};
    for (u32 s = 0; s < 2; ++s) {
        for (u32 i = 0; i < 16; ++i) {
            sampler[s * 16 + i] = sw(0x1d80 + s * 0x80 + i * 8);
        }
    }
    u64 raster_object = sw(0x46c8);
    bool raster_flag = false;
    u32 instance_word = sw32(0x4724); // ctx + 0x4724 as the worker's draws leave it in the snapshot (a kind 0 draw sets 1)
    const auto stamp_once = [&](u64 object) {
        if (object != 0 && std::find(out.stamped.begin(), out.stamped.end(), object) == out.stamped.end()) {
            out.stamped.push_back(object);
        }
    };

    // ---- Generate's order (worker run): batches, their words, the steps
    put64(0x68, 0); // (the prologue: no input layout; topology 4)
    const u64 object_list = R<u64>(R<u64>(Global(GlobalContext)) + 0x38);
    for (const BatchLevel& level : plan.batches) {
        if (level.special != 0) {
            ++out.refused; // (Generate: one per batch with a special entry)
            continue;
        }
        put64(0x580, level.value_580);
        if (level.only_580) {
            continue;
        }
        if (level.group) {
            // GroupBindWorker: the context words, the instance data (staged, then the engine half's tail), the group's table at 0x800
            const u64 uploader = R<u64>(level.group_object + 0xf0);
            bool ok = true;
            u64 buffer = 0, staged = 0, value = 0;
            s32 staged_bytes = 0;
            if (uploader != 0) {
                const u64 node = R<u64>(uploader);
                buffer = R<u64>(node + 0x10);
                const s32 index = R<s32>(uploader + 0x28);
                value = R<u64>(uploader + 0x18 + static_cast<u64>(index & 1) * 8);
                staged = R<u64>(uploader + 8);
                staged_bytes = R<s32>(uploader + 0x10);
                ok = !((index != 0 && index != 1) || buffer == 0 || R<s32>(buffer + 0x124) != 1 || (R<u8>(buffer + 0x188) & 4) == 0 || R<u32>(buffer + 0x180) == 0 ||
                       staged_bytes < 0 || level.g340 != buffer);
            }
            if (!ok) {
                ++out.group_fail;
                out.refused += level.step_count;
                continue;
            }
            put64(0x70, level.g70);
            put64(0x78, level.g78);
            put(0x170, &level.g170, 4);
            put(0x174, &level.g174, 4);
            put64(0x1f0, 0);
            if (uploader != 0) {
                const u32 size = R<u32>(buffer + 0x180);
                const u32 from_staged = std::min<u32>(static_cast<u32>(staged_bytes), size);
                cb_group.assign(size, 0);
                std::memcpy(cb_group.data(), reinterpret_cast<const void*>(staged), from_staged);
                if (from_staged < size && value != 0) {
                    std::memcpy(cb_group.data() + from_staged, reinterpret_cast<const void*>(value + from_staged), size - from_staged);
                }
                group_owned = true;
                g_staged = staged, g_value = value, g_from = from_staged;
                put64(0x340, level.g340);
            }
            put(0x800, level.gtable.data(), level.table_dwords * 8);
        }
        put64(0x58, level.view_58);
        put64(0x60, 0x39);
        put64(0x288, level.pass_object_288);
        put64(0x308, level.pass_object_288);
        for (u32 i = level.table_count; i-- > 0;) {
            put64(0x6c0 + level.table[i].first * 8, level.table[i].second);
        }
        for (u32 s = level.first_step; s < level.first_step + level.step_count; ++s) {
            const Step& step = plan.steps[s];
            if (step.variant == 0 || R<u64>(step.variant + 8) == 0 || R<u64>(step.variant + 0x18) == 0) {
                ++out.unlearned;
                continue;
            }
            bool step_failed = false;
            const u64 material = step.material;
            if (step.flag != 0 && !level.bvar54 && (R<s32>(material + 0x1bc) != 0 || R<u64>(material + 0x48) != 0)) {
                // ResourceSetStep's worker branch (FUN_01c92f30 natively): textures, the matrices into the staging block, the block as CB 12
                const u64 buffer = R<u64>(rd + 0x2910 + 0xef0);
                if (buffer == 0 || R<s32>(buffer + 0x124) != 1 || (R<u8>(buffer + 0x188) & 4) == 0 || R<u32>(buffer + 0x180) < 112) {
                    step_failed = true;
                    ++out.rs_fail;
                } else {
                    bool lookup_failed = false;
                    const auto render_data = [&](u64 object) -> u64 { // HandleLookup's worker rule (no creation), then + 0x48
                        if (object == 0) {
                            return 0;
                        }
                        const u64 texture = R<u64>(object + 0x38);
                        if (R<s32>(object + 0x20) != 0 || texture == 0) {
                            lookup_failed = true;
                            return 0;
                        }
                        return R<u64>(texture + 0x48);
                    };
                    std::array<u64, 8> slot;
                    slot.fill(render_data(R<u64>(object_list + 0x30)));
                    const u32 n = std::min<u32>(7, R<u32>(material + 0x180));
                    std::array<u8, 112> matrices{};
                    if (n != 0) {
                        std::memcpy(matrices.data(), reinterpret_cast<const void*>(R<u64>(material + 0x178)), n * 16);
                    }
                    auto* lock = reinterpret_cast<std::atomic<s32>*>(material + 0x1a4);
                    for (;;) {
                        s32 expected = 0;
                        if (lock->compare_exchange_strong(expected, 1)) {
                            break;
                        }
                        std::this_thread::yield();
                    }
                    const u32 count = std::min<u32>(8, R<u32>(material + 0x198));
                    const u64 entries = R<u64>(material + 400);
                    for (u32 i = 0; i < count; ++i) {
                        u64 data = render_data(R<u64>(entries + u64{i} * 8));
                        if (data == 0) {
                            data = render_data(R<u64>(object_list + 0x38));
                        }
                        slot[i] = data;
                    }
                    {
                        s32 expected = 1;
                        lock->compare_exchange_strong(expected, 0);
                    }
                    if (lookup_failed) {
                        step_failed = true;
                        ++out.rs_fail;
                    } else {
                        const u32 mask = R<u32>(material + 0x170);
                        if ((mask & 1) != 0) {
                            put(0xa40, slot.data(), 64);
                        }
                        if ((mask & 2) != 0) {
                            put(0x740, slot.data(), 64);
                        }
                        const u32 size = R<u32>(buffer + 0x180);
                        if (size > ParStageBytes || !rs_clone_ok) {
                            step_failed = true;
                            ++out.rs_fail;
                        } else {
                            if (n != 0) {
                                std::memcpy(stage.data(), matrices.data(), n * 16);
                            }
                            out.rs_events.push_back({out.count, material, n});
                            cb12.assign(stage.data(), stage.data() + size);
                            cb12_owned = true;
                            put64(0x2e0, buffer); // (the image's word: the slot is bound, its bytes are owned)
                            put64(0x360, buffer);
                        }
                    }
                }
            }
            // BindMaterial (the reader lock, as the worker's live run takes it)
            ReaderLock(material + 0x1e0);
            {
                const u64 object = R<u64>(material + 0x38);
                put(0x980, reinterpret_cast<const void*>(object + 0x450), 0x48);
                if (R<u32>(object + 0x444) != 0) {
                    put(0x9d0, reinterpret_cast<const void*>(object + 0x498), 0x48);
                }
                if (const u64 views = R<u64>(object + 0x4f0); views != 0) {
                    put(0x790, reinterpret_cast<const void*>(views), R<u32>(object + 0x4f8) * 8);
                }
                if (const u64 views = R<u64>(object + 0x4e0); views != 0) {
                    put(0xb38, reinterpret_cast<const void*>(views), R<u32>(object + 0x4e8) * 8);
                }
                const u64 index_word = R<u64>(object + 0x440);
                const u64 index = (index_word & 0xffffffffull) * 0xb0;
                const u64 slot = R<u64>(object + 0xc0 + index);
                put64(0x290, slot);
                put64(0x310, slot);
                if ((index_word >> 32) != 0) {
                    const u64 second = R<u64>(object + 0x2d0 + index);
                    put64(0x298, second);
                    put64(0x318, second);
                }
            }
            ReaderUnlock(material + 0x1e0);
            out.stores.push_back({R<u64>(step.record + 0x28), step.variant}); // E3 (Generate: before the shaders, whatever follows)
            const u64 vs = R<u64>(step.variant + 8), ps = R<u64>(step.variant + 0x18);
            const bool raster = (R<u32>(material + 0xd4) & 0x2e) != 0;
            if (raster != raster_flag) {
                raster_flag = raster;
                raster_object = R<u64>(rd + (raster ? 0x3bf8 : 0x3bf0));
            }
            if (level.visibility && (*in.culled)[s] != 0) {
                continue;
            }
            if (step_failed) {
                ++out.refused;
                continue;
            }
            if (vs == 0 || R<u64>(vs + 0x420) != 0) {
                return fail("special_stage"); // (a vertex shader variant: the backend's special path)
            }
            const s32 triangles = R<s32>(step.record + 0x14);
            // the fixed state of (raster, pixel shader), once per pass
            const C8SpotFixed* fixed = nullptr;
            for (const C8SpotFixed& e : out.fixed) {
                if (e.raster == raster_object && e.ps == ps) {
                    fixed = &e;
                    break;
                }
            }
            if (fixed == nullptr) {
                Core::NativeDraw::FixedInputs fi;
                fi.blend = blend, fi.raster = raster_object, fi.depth_stencil = depth_stencil;
                fi.dsv = dsv, fi.ps = ps;
                fi.topology = 4;
                fi.target7 = target7 != 0;
                fi.stencil_ref = stencil_ref;
                fi.blend_factor = blend_factor;
                fi.viewport = viewport;
                C8SpotFixed e{.raster = raster_object, .ps = ps};
                e.fixed = Core::NativeDraw::FixedStateFrom(fi, &e.key);
                if (e.fixed == nullptr) {
                    return fail("fixed_state_null");
                }
                out.fixed.push_back(e);
                fixed = &out.fixed.back();
            }
            if (out.count == out.draws.size()) {
                out.draws.emplace_back();
            }
            C8SpotDraw& dr = out.draws[out.count++];
            dr.step = s, dr.triangles = triangles, dr.vs = vs, dr.ps = ps, dr.raster = raster_object, dr.material = material;
            dr.reread_swapped = false, dr.reread_pre = false;
            G::DrawDesc& dd = dr.desc;
            dd.Clear();
            if (level.group) {
                dd.kind = 2;
                dd.args = ref(level.indirect_buffer);
                dd.args_offset = static_cast<u32>((u64{step.index} * 9 + plan.view_type) * 0x18);
                dd.instances = instance_word; // (P-A: Submit reads it into the job; the canonical record ignores it)
                ++out.kind2;
            } else {
                dd.kind = 0;
                dd.count = static_cast<u32>(triangles * 3);
                dd.first = R<u32>(step.record + 0x10);
                dd.base_vertex = 0;
                dd.instances = 1;
                instance_word = 1;
                ++out.kind0;
            }
            u32 index_format = 0, index_type = 0;
            std::memcpy(&index_format, words.data() + 0x60, 4);
            std::memcpy(&index_type, words.data() + 0x64, 4);
            dd.index = {.view = ref(word(0x58)), .format = index_format, .type = index_type};
            dd.vs = ref(vs);
            dd.ps = ref(ps);
            out.ps_null += ps == 0 ? 1 : 0;
            dd.fetch = 0, dd.input_layout = 0, dd.vertex_count = 0;
            dd.fixed = fixed->fixed;
            dd.fixed_key = fixed->key;
            dd.rtv_count = rtv_count;
            for (u32 i = 0; i < 7; ++i) {
                dd.rtv[i] = i < rtv_count ? ref(sw(0x4488 + i * 8)) : G::ObjectRef{};
            }
            dd.rtv[7] = ref(target7);
            dd.dsv = ref(dsv);
            // owned bytes: CB 12 at 0, the group's data after it (256-aligned)
            u32 group_at = 0;
            if (cb12_owned) {
                dd.constants.assign(cb12.begin(), cb12.end());
            }
            if (group_owned) {
                group_at = (static_cast<u32>(dd.constants.size()) + 255u) & ~255u;
                dd.constants.resize(group_at + cb_group.size());
                std::memcpy(dd.constants.data() + group_at, cb_group.data(), cb_group.size());
            }
            dr.cb12_size = cb12_owned ? static_cast<u32>(cb12.size()) : 0;
            dr.group_at = group_at;
            dr.g_size = group_owned ? static_cast<u32>(cb_group.size()) : 0;
            dr.g_staged = g_staged, dr.g_value = g_value, dr.g_from = g_from;
            // the slots, sorted by (stage, kind, slot): non-zero shader resources and samplers, and (C8i) every one the engine's masks name for a flat
            // stage's tables, empty ones as object 0; every constant buffer slot named (an owned one with its engine object, which a flat table reads)
            for (u8 st = 0; st < 2; ++st) {
                const u64 shader = st == 0 ? vs : ps;
                const std::array<u64, 2> srv_mask = shader != 0 ? Core::NativeDraw::UsedSlotsOf(shader, 19) : std::array<u64, 2>{};
                const u64 sampler_mask = shader != 0 ? Core::NativeDraw::UsedSlotsOf(shader, 21)[0] : 0;
                for (u32 i = 0; i < 128; ++i) {
                    const u64 object = word(0x580 + st * 0x400 + i * 8);
                    if (object != 0 || ((srv_mask[i >> 6] >> (i & 63)) & 1) != 0) {
                        dd.slots.push_back({.stage = st, .kind = 1, .slot = static_cast<u8>(i), .object = object != 0 ? ref(object) : G::ObjectRef{}});
                    }
                }
                for (u32 i = 0; i < 16; ++i) {
                    const u64 object = sampler[st * 16 + i];
                    if (object != 0 || ((sampler_mask >> i) & 1) != 0) {
                        dd.slots.push_back({.stage = st, .kind = 2, .slot = static_cast<u8>(i), .object = object != 0 ? ref(object) : G::ObjectRef{}});
                    }
                }
                for (u32 i = 0; i < 16; ++i) {
                    const u32 at = 0x280 + st * 0x80 + i * 8;
                    G::SlotBinding b{.stage = st, .kind = 3, .slot = static_cast<u8>(i)};
                    if ((at == 0x2e0 || at == 0x360) && cb12_owned) {
                        b.cb.kind = G::ConstRange::Kind::Owned;
                        b.cb.offset = 0;
                        b.cb.size = static_cast<u32>(cb12.size());
                        b.cb.buffer = ref(word(at));
                    } else if (at == 0x340 && group_owned) {
                        b.cb.kind = G::ConstRange::Kind::Owned;
                        b.cb.offset = group_at;
                        b.cb.size = static_cast<u32>(cb_group.size());
                        b.cb.buffer = ref(word(at));
                    } else if (const u64 object = word(at); object != 0) {
                        b.cb.kind = G::ConstRange::Kind::Engine;
                        b.cb.buffer = ref(object);
                    }
                    dd.slots.push_back(b);
                }
            }
            out.triangles += triangles;
            for (const u64 object : {vs, ps, blend, raster_object, depth_stencil}) {
                stamp_once(object);
            }
        }
        if (level.group) {
            const std::array<u8, 0x30> zeros{};
            put(0x70, zeros.data(), 16);
            put64(0x170, 0);
            put64(0x1f0, 0);
            put64(0x340, 0);
            group_owned = false;
            put(0x800, zeros.data(), 0x30);
        }
    }
    C8S().built.fetch_add(1, std::memory_order_relaxed);
    C8S().built_draws.fetch_add(out.count, std::memory_order_relaxed);
    return true;
}

/// The build under the fault guard (an engine object freed under the worker: the instance falls back). False: `out.reason` (set to "build_fault" on a fault).
bool C8BuildSpotGuarded(const Plan& plan, const C8SpotInputs& in, C8SpotPass& out) {
    struct A {
        const Plan* plan;
        const C8SpotInputs* in;
        C8SpotPass* out;
        bool ok;
    } a{&plan, &in, &out, false};
    if (!NativeDraw::GuardedCall([](void* p) { auto* a = static_cast<A*>(p); a->ok = C8BuildSpotPass(*a->plan, *a->in, *a->out); }, &a)) {
        C8S().build_faults.fetch_add(1, std::memory_order_relaxed);
        out.reason = "build_fault";
        return false;
    }
    return a.ok;
}

/// exp-shadow-scene census (read-only, TLG_SHADOW_CENSUS_DIR): the built spot pass as plain values
void C8SpotCensus(u32 view, u32 slot, u32 coverage_kind, const Plan& plan, u64 desc, const C8SpotPass& pass) {
    thread_local std::vector<Core::ShadowCensus::Draw> draws;
    draws.resize(pass.count);
    for (u32 i = 0; i < pass.count; ++i) {
        const C8SpotDraw& dr = pass.draws[i];
        const auto& dd = dr.desc;
        Core::ShadowCensus::Draw& c = draws[i];
        c = {};
        c.kind = dd.kind, c.count = dd.count, c.first = dd.first, c.instances = dd.instances, c.args_offset = dd.args_offset;
        c.args = dd.args.object, c.index_view = dd.index.view.object, c.index_format = dd.index.format, c.index_type = dd.index.type;
        c.vs = dd.vs.object, c.ps = dd.ps.object, c.fixed = dd.fixed;
        // (the C8c builder leaves its diagnostic record / batch empty: both from the plan)
        c.record = dr.step < plan.steps.size() ? plan.steps[dr.step].record : 0, c.batch = 0;
        for (const BatchLevel& level : plan.batches) {
            if (dr.step >= level.first_step && dr.step < level.first_step + level.step_count) {
                c.batch = level.batch;
                break;
            }
        }
        c.material = dr.material, c.triangles = dr.triangles;
        for (const auto& b : Core::Vkb::Graphics::SlotsOf(dd)) {
            if (b.stage == 0 && b.kind == 1) {
                c.srv0.emplace_back(b.slot, b.object.object);
            } else if (b.stage == 1 && b.kind == 1) {
                ++c.ps_srv;
            } else if (b.stage == 1 && b.kind == 2) {
                ++c.ps_samplers;
            }
        }
        if (dr.g_size != 0 && dr.group_at + dr.g_size <= dd.constants.size()) {
            c.group_data.assign(dd.constants.begin() + dr.group_at, dd.constants.begin() + dr.group_at + dr.g_size);
        }
    }
    Core::ShadowCensus::NoteSpot(view, slot, coverage_kind, plan.view_type, desc, draws);
}
/// exp-shadow-scene comparison (TLG_SHADOW_LIVE): the draws the legacy run above issued, named for our own drawing of the same view behind them.
/// `desc`: the hand-over's copy. The engine's own one is on its stack, at one address for every light: by now it may describe the next light's pass.
void C8SpotLive(const Plan& plan, u64 desc, u64 render_device, u64 context, const C8SpotPass& pass, const std::vector<std::pair<u32, u8>>& issued, bool faulted) {
    if (pass.count == 0) {
        return;
    }
    thread_local std::vector<u8> drawn;
    drawn.assign(plan.steps.size(), 0);
    for (const auto& [step, recorded] : issued) {
        if (step < drawn.size() && recorded != 0) { // (0: the backend took no record of it)
            drawn[step] = 1;
        }
    }
    std::vector<Core::ShadowLive::EngineDraw> draws;
    draws.reserve(pass.count);
    u32 not_issued = 0;
    for (u32 i = 0; i < pass.count; ++i) {
        const C8SpotDraw& dr = pass.draws[i];
        const auto& dd = dr.desc;
        if (dr.step >= plan.steps.size() || drawn[dr.step] == 0) {
            ++not_issued;
            continue;
        }
        Core::ShadowLive::EngineDraw d{.kind = dd.kind, .count = dd.count, .first = dd.first, .args_offset = dd.args_offset, .record = plan.steps[dr.step].record,
                                       .material = dr.material, .vs = dd.vs.object, .ps = dd.ps.object, .fixed = dd.fixed};
        for (const BatchLevel& level : plan.batches) {
            if (dr.step >= level.first_step && dr.step < level.first_step + level.step_count) {
                d.batch = level.batch;
                break;
            }
        }
        if (d.vs != 0) {
            d.constant_slots = static_cast<u32>(NativeDraw::UsedSlotsOf(d.vs, 22)[0]);
            const std::array<u64, 2> views = NativeDraw::UsedSlotsOf(d.vs, 19);
            for (const auto& b : Core::Vkb::Graphics::SlotsOf(dd)) {
                if (b.stage == 0 && b.kind == 1 && b.slot < 128 && (views[b.slot >> 6] >> (b.slot & 63) & 1) != 0) {
                    d.vertex_views.emplace_back(b.slot, b.object.object);
                }
            }
        }
        for (const auto& b : Core::Vkb::Graphics::SlotsOf(dd)) {
            if (b.kind == 3 && b.slot == 2 && b.cb.kind == Core::Vkb::Graphics::ConstRange::Kind::Engine && (d.material_buffer == 0 || b.stage == 1)) {
                d.material_buffer = b.cb.buffer.object;
            }
        }
        if (dr.cb12_size >= 0x1c && dd.constants.size() >= 0x1c) {
            std::memcpy(&d.slot12_z1, dd.constants.data() + 0x18, 4);
        }
        if (d.ps != 0) {
            const std::array<u64, 2> views = NativeDraw::UsedSlotsOf(d.ps, 19), samplers = NativeDraw::UsedSlotsOf(d.ps, 21);
            for (const auto& b : Core::Vkb::Graphics::SlotsOf(dd)) {
                const auto used = [&](const std::array<u64, 2>& mask) { return b.slot < 128 && (mask[b.slot >> 6] >> (b.slot & 63) & 1) != 0; };
                if (b.stage == 1 && b.kind == 1 && used(views) && b.slot < d.texture_slot) {
                    d.texture = b.object.object, d.texture_slot = b.slot;
                } else if (b.stage == 1 && b.kind == 2 && used(samplers) && d.sampler == 0) {
                    d.sampler = b.object.object, d.sampler_slot = b.slot;
                }
            }
        }
        draws.push_back(d);
    }
    struct Read {
        u64 desc{}, context{}, frame_view{};
        std::array<u64, 16> samplers{};
    } read{.desc = desc, .context = context};
    (void)NativeDraw::GuardedCall([](void* p) { auto* r = static_cast<Read*>(p); r->frame_view = R<u64>(r->desc + 0x28), r->samplers = R<std::array<u64, 16>>(r->context + 0x1e00); }, &read);
    if (Core::ShadowCapture::On()) {
        Core::ShadowCapture::NoteSpot(read.frame_view, plan.view_type, render_device + 0x2910, pass.draws[0].desc.dsv.id, read.samplers, draws, not_issued, faulted);
    }
    if (Core::ShadowLive::On()) {
        Core::ShadowLive::NoteSpot(read.frame_view, plan.view_type, render_device + 0x2910, pass.draws[0].desc.dsv.id, read.samplers, draws, pass.count, not_issued, faulted);
    }
}
bool C8SpotCan(Core::Vkb::Graphics::DrawDesc& dd, Core::Vkb::Graphics::NativeWhy& why, u32 scope);
bool C8RereadMaterialCb(C8SpotDraw& dr); // (C8d, below; unguarded engine reads as the in-step replay's: the build read the same material moments before)

/// Pilot (on the worker, inside the task's splice): every draw checked first; then DrawNative in plan order. Results as C8DecalPilot (Refused: nothing was issued;
/// the caller runs the legacy Generate for the whole view; Failed: the family is switched off, the rest of the pass is not drawn this frame).
/// `emitted` / `emitted_triangles`: what the backend took.
C8PilotResult C8SpotPilot(C8SpotPass& pass, const char*& why, u32& emitted, s64& emitted_triangles) {
    namespace G = Core::Vkb::Graphics;
    emitted = 0;
    emitted_triangles = 0;
    for (u32 i = 0; i < pass.count; ++i) {
        G::NativeWhy w{};
        if (!C8SpotCan(pass.draws[i].desc, w, 1)) {
            why = C8WhyName(w);
            return C8PilotResult::Refused;
        }
    }
    const u64 captured_before = Core::NativeDraw::ThreadCapturedDraws(); // the leak gate (advances in TakeDrawWorker too)
    G::PassTally tally;
    for (u32 i = 0; i < pass.count; ++i) {
        G::DrawDesc& dd = pass.draws[i].desc;
        if (C8RereadMaterialCb(pass.draws[i])) { // C8d: the material's buffer as at the legacy draw (its BindMaterial reads it right before)
            C8S().material_cb_reread.fetch_add(1, std::memory_order_relaxed);
        }
        const G::Site site{.ghidra = dd.kind == 0 ? SpotIndexedSite : SpotIndirectSite, .family = static_cast<u8>(Core::C8::Pass::Spot)};
        G::DrawResult res = G::DrawNativeEx(dd, site);
        if (res.outcome == G::DrawOutcome::Rejected && res.why == G::NativeWhy::ObjectStale) {
            // a generation bump between the check and this draw (another thread created or deleted an object at a colliding pointer): refreshed once, retried
            G::NativeWhy w = res.why;
            if (C8SpotCan(dd, w, 1)) {
                res = G::DrawNativeEx(dd, site);
                C8S().pilot_retried_draws.fetch_add(res.Issued() ? 1 : 0, std::memory_order_relaxed);
            }
        }
        if (res.outcome == G::DrawOutcome::Rejected && tally.Issued() == 0) {
            why = res.why == G::NativeWhy::Count ? "vkb_refused_at_draw" : C8WhyName(res.why);
            return C8PilotResult::Refused;
        }
        tally.Note(res);
        if (!res.Issued()) {
            break; // (a late rejection: partial_rejected)
        }
        ++emitted;
        emitted_triangles += pass.draws[i].triangles;
        if (res.outcome == G::DrawOutcome::Dropped) {
            break;
        }
    }
    if (const u64 leaked = Core::NativeDraw::ThreadCapturedDraws() - captured_before; leaked != 0) {
        Core::C8::NoteLegacy(Core::C8::Pass::Spot, Core::C8::LegacyKind::Recapture, leaked, Core::C8::LegacyScope::NativeInstance);
    }
    return C8PilotFinish(C8S(), tally);
}

/// Pilot boundary on the engine objects (E2, E3): the snapshot's stamp on each distinct object of the issued draws; the variant behind each primitive record that
/// reached its shaders (Generate's live write). E1 and E6 are the caller's (ParState). Guarded.
void C8SpotEnd(const C8SpotPass& pass, u32 emitted) {
    struct A {
        const C8SpotPass* pass;
        u32 emitted;
    } a{&pass, emitted};
    (void)NativeDraw::GuardedCall(
        [](void* p) {
            auto* a = static_cast<A*>(p);
            const C8SpotPass& pass = *a->pass;
            for (const auto& [data, variant] : pass.stores) {
                if (data != 0) {
                    W<u64>(data + 0x48, variant);
                }
            }
            // stamps: each distinct object of the emitted draws once (ExecSideEffects stamps VS, PS, blend, raster and depth-stencil per draw)
            std::vector<u64> objects;
            for (u32 i = 0; i < a->emitted; ++i) {
                const C8SpotDraw& d = pass.draws[i];
                for (const u64 object : {d.vs, d.ps, pass.blend, d.raster, pass.depth_stencil}) {
                    if (object != 0 && std::find(objects.begin(), objects.end(), object) == objects.end()) {
                        objects.push_back(object);
                    }
                }
            }
            for (const u64 object : objects) {
                W<u32>(object + 0x2c, pass.stamp);
            }
        },
        &a);
}

/// One side's spot boundary entries (tags as C8Effect; 0x5000xxxx: the spot family's own). `draws` / `triangles`: E1; `skips`: E6 (unlearned, refused, rs_fail,
/// group_fail); `stamped_ok`: per object of the candidate's E2 list, 1 when it holds the pass's stamp or a later one (another thread may stamp it later in the
/// frame; never an earlier one); `stores_hash` / `stores`: E3.
void C8SpotEffects(s64 draws, s64 triangles, const std::array<u32, 4>& skips, const std::vector<u8>& stamped_ok, u64 stores_hash, u32 stores,
                   std::vector<Core::C8::SideEffect>& out) {
    out.clear();
    const s32 d = static_cast<s32>(draws), t = static_cast<s32>(triangles);
    out.push_back(C8Effect(C8TagDevice | 0x10, &d, 4));
    out.push_back(C8Effect(C8TagDevice | 0x14, &t, 4));
    for (u32 i = 0; i < 4; ++i) {
        out.push_back(C8Effect(0x50060000u | i, &skips[i], 4));
    }
    for (u32 i = 0; i < stamped_ok.size(); ++i) {
        const u32 v = stamped_ok[i];
        out.push_back(C8Effect(C8TagSpecial | 0x2c0000 | i, &v, 4));
    }
    out.push_back(C8Effect(0x50030000u, &stores_hash, 8));
    out.push_back(C8Effect(0x50030001u, &stores, 4));
}

/// The object references of a description whose pointer generation moved since the build (ObjectStale). The generation is a hashed counter per pointer slot that
/// any engine object created or deleted at a pointer hashing to the same slot bumps (native_vkb_objects.h, 65536 slots): with a few hundred objects per spot pass
/// and the game creating and deleting objects on other threads during the pass, a bump on an unchanged object is expected. An object whose id (+ 0x10, never
/// reused) is still the one taken at the build is the same engine object (the legacy path reads the same pointer with no check at all): its generation is taken
/// again (`refreshed`). An id that changed is a replaced object: left stale, the draw stays refused (`replaced`). Per binding class (0 shaders, 1 targets,
/// 2 index / arguments / vertex buffers, 3 shader resources, 4 samplers, 5 constant buffers) into `refreshed` / `replaced`. True: something was refreshed.
bool C8SpotRefresh(Core::Vkb::Graphics::DrawDesc& dd, std::array<u32, 6>& refreshed, std::array<u32, 6>& replaced) {
    namespace G = Core::Vkb::Graphics;
    bool any = false;
    const auto one = [&](G::ObjectRef& r, u32 cls) {
        if (r.object == 0 || Core::Vkb::ObjectPointerGen(r.object) == r.pointer_gen) {
            return;
        }
        if (r.id != 0 && IsHeapPointer(r.object) && R<u64>(r.object + 0x10) == r.id) {
            r.pointer_gen = Core::Vkb::ObjectPointerGen(r.object);
            ++refreshed[cls];
            any = true;
        } else {
            ++replaced[cls];
        }
    };
    one(dd.vs, 0), one(dd.ps, 0);
    for (G::ObjectRef& r : dd.rtv) {
        one(r, 1);
    }
    one(dd.dsv, 1);
    one(dd.index.view, 2), one(dd.args, 2);
    for (u32 i = 0; i < static_cast<u32>(dd.vertex_count) && i < dd.vertex.size(); ++i) { // C8d (G-G3): vertex buffers (class 2; none in a spot draw)
        one(dd.vertex[i].buffer, 2);
    }
    for (G::SlotBinding& b : dd.slots) {
        if (b.kind == 3) {
            if (b.cb.kind == G::ConstRange::Kind::Engine) {
                one(b.cb.buffer, 5);
            }
        } else {
            one(b.object, b.kind == 2 ? 4 : 3);
        }
    }
    return any;
}

/// CanDrawNative, with one refresh of the references on ObjectStale (C8SpotRefresh; counted by `scope`: 0 verify, 1 pilot, 2 outcheck)
bool C8SpotCan(Core::Vkb::Graphics::DrawDesc& dd, Core::Vkb::Graphics::NativeWhy& why, u32 scope) {
    namespace G = Core::Vkb::Graphics;
    if (G::CanDrawNative(dd, &why)) {
        return true;
    }
    if (why != G::NativeWhy::ObjectStale) {
        return false;
    }
    std::array<u32, 6> refreshed{}, replaced{};
    const bool any = C8SpotRefresh(dd, refreshed, replaced);
    C8SpotState& c = C8S();
    for (u32 i = 0; i < 6; ++i) {
        c.stale_refreshed[scope][i].fetch_add(refreshed[i], std::memory_order_relaxed);
        c.stale_replaced[scope][i].fetch_add(replaced[i], std::memory_order_relaxed);
    }
    return any && G::CanDrawNative(dd, &why);
}

/// C8d: the material's constant buffer slots (CB 2 of both stages: ctx 0x290 / 0x310; CB 3: 0x298 / 0x318 with a second buffer) read again from the material
/// at the draw, as the legacy run's BindMaterial reads them right before its draw: the material's render object keeps three buffers per slot (0xb0 apart) and
/// an index (+ 0x440) the engine advances when it updates the material's constants, so the object the build read (before the whole pass) can be an older one
/// by the draw. Engine
/// ranges only (the build names them Engine). True: a slot changed (counted by the caller).
bool C8RereadMaterialCb(C8SpotDraw& dr) {
    namespace G = Core::Vkb::Graphics;
    if (dr.material == 0) {
        return false;
    }
    ReaderLock(dr.material + 0x1e0);
    const u64 object = R<u64>(dr.material + 0x38);
    const u64 index_word = R<u64>(object + 0x440);
    const u64 index = (index_word & 0xffffffffull) * 0xb0;
    const u64 slot = R<u64>(object + 0xc0 + index);
    const u64 second = (index_word >> 32) != 0 ? R<u64>(object + 0x2d0 + index) : 0;
    ReaderUnlock(dr.material + 0x1e0);
    bool changed = false;
    for (G::SlotBinding& b : dr.desc.slots) {
        if (b.kind != 3 || b.cb.kind != G::ConstRange::Kind::Engine || b.stage > 1 || (b.slot != 2 && b.slot != 3)) {
            continue;
        }
        const u64 now = b.slot == 2 ? slot : second;
        if (now == 0 || now == b.cb.buffer.object) {
            continue; // (no second buffer now: the slot keeps the word the build gave it)
        }
        b.cb.buffer = C8Ref(now);
        changed = true;
    }
    dr.reread_swapped = changed;
    return changed;
}

/// C8d verify (spot and G-buffer): the engine-owned constant ranges of a described candidate draw (ConstRange Engine: the canonical record reads their bytes
/// through the engine object's data address when it is made) taken from the reference's record of the same step, so both sides' bytes come from one capture.
/// Only a range whose engine object is the one the reference's context names in that slot right after its draw (same object, same size word, same range
/// position) is taken; owned ranges (CB 12, group data) are never touched. `ref_ctx`: the worker's context right after the reference draw. Per range taken
/// with different bytes: `moved` (the race measured: another thread renamed or rewrote the buffer between the two reads); an engine slot whose object differs
/// from the reference's: `differs` (left as it is: a mismatch).
std::string Hex64(u64 v) {
    return fmt::format("{:#x}", v);
}
/// One engine constant buffer slot whose object differed between the candidate and the reference's context (the /c8 samples)
struct C8CbSample {
    bool set{false};
    u32 step{}, stage{}, slot{};
    u64 cand{}, cand_id{}, ref{}, ref_id{}, material{}, index_word{};
    std::array<u64, 3> buffers{};
};
/// The material's buffers for constant buffer slot 2 (+ 0xc0) or 3 (+ 0x2d0): 0xb0 apart, the render object's index (+ 0x440, low half) selecting one; the
/// slot 2 table ends where slot 3's begins (0xc0 + 3 * 0xb0 = 0x2d0), so three of each (the index seen up to 2)
std::array<u64, 3> C8MaterialBuffers(u64 material, u32 slot, u64* index_word) {
    if (material == 0 || (slot != 2 && slot != 3)) {
        return {};
    }
    const u64 object = R<u64>(material + 0x38);
    const u64 at = slot == 2 ? 0xc0 : 0x2d0;
    if (index_word != nullptr) {
        *index_word = R<u64>(object + 0x440);
    }
    return {R<u64>(object + at), R<u64>(object + at + 0xb0), R<u64>(object + at + 0x160)};
}
void C8AdoptEngineRanges(const Core::Vkb::Graphics::DrawDesc& dd, Core::C8::DrawRecord& cand, Core::C8::DrawRecord& ref, const u8* ref_ctx, u32& moved,
                         u32& differs, u64 material, u32 step, C8CbSample* sample = nullptr) {
    namespace G = Core::Vkb::Graphics;
    using Core::C8::BindKind;
    if (ref_ctx == nullptr || cand.range_count == 0 || cand.range_count != ref.range_count) {
        return;
    }
    u32 r = 0, rr = 0;
    const u32 binds = std::min<u32>(cand.binding_count, Core::C8::MaxBindings), ref_binds = std::min<u32>(ref.binding_count, Core::C8::MaxBindings);
    for (u32 i = 0; i < binds && r < cand.range_count; ++i) {
        const Core::C8::Binding& b = cand.bindings[i];
        if (b.kind != static_cast<u8>(BindKind::UniformBuffer)) {
            continue;
        }
        while (rr < ref_binds && ref.bindings[rr].kind != static_cast<u8>(BindKind::UniformBuffer)) {
            ++rr;
        }
        const bool same_slot = rr < ref_binds && ref.bindings[rr].slot == b.slot && ref.bindings[rr].size == b.size;
        ++rr;
        const u32 range = r++;
        if (!same_slot) {
            continue;
        }
        const u8 stage = static_cast<u8>(b.slot >> 8), slot = static_cast<u8>(b.slot & 0xff);
        const G::SlotBinding* sb = nullptr;
        for (const G::SlotBinding& x : dd.slots) {
            if (x.kind == 3 && x.stage == stage && x.slot == slot) {
                sb = &x;
                break;
            }
        }
        if (sb == nullptr || sb->cb.kind != G::ConstRange::Kind::Engine || slot >= 16 || stage >= 2) {
            continue;
        }
        u64 bound;
        std::memcpy(&bound, ref_ctx + 0x280 + stage * 0x80 + slot * 8, 8);
        // identity: each side's object id mixed into its range hash (a different object is a difference, equal bytes or not)
        const u64 cand_id = sb->cb.buffer.id != 0 ? sb->cb.buffer.id : (IsHeapPointer(sb->cb.buffer.object) ? R<u64>(sb->cb.buffer.object + 0x10) : 0);
        const u64 ref_id = bound != 0 && IsHeapPointer(bound) ? R<u64>(bound + 0x10) : 0;
        if (bound != sb->cb.buffer.object) {
            ++differs; // (strict: a different object is a mismatch, whatever the bytes)
            if (sample != nullptr && !sample->set) {
                u64 index_word = 0;
                const std::array<u64, 3> buffers = C8MaterialBuffers(material, slot, &index_word);
                *sample = {.set = true, .step = step, .stage = stage, .slot = slot, .cand = sb->cb.buffer.object, .cand_id = cand_id, .ref = bound, .ref_id = ref_id,
                           .material = material, .index_word = index_word, .buffers = buffers};
            }
        }
        cand.MixRangeIdentity(range, cand_id);
        ref.MixRangeIdentity(range, ref_id);
        if (bound != sb->cb.buffer.object) {
            continue;
        }
        if (cand.AdoptRange(ref, range)) {
            ++moved;
        }
    }
}

/// Verify: the candidate described in step with the reference (fair time of read). Right after the reference's draw of step s, every candidate draw up to s is
/// described; before that, its owned bytes are read again from their sources (the resource set's matrices replayed over the staging block as the pass left
/// it, the group's staged data), as the reference has just read its own. The build's other inputs are the snapshots or engine objects the reference reads too;
/// the generations in the canonical record are read at the same moment.
struct C8SpotDescribed {
    C8SpotPass* pass{};
    // C8d: the reference's records, issued draws and context (C8AdoptEngineRanges; null: no adoption)
    Core::C8::PassRecord* ref{};
    const std::vector<std::pair<u32, u8>>* issued{};
    const u8* ref_ctx{};
    u32 next{0}, next_event{0};
    std::array<u8, ParStageBytes> replay{};
    std::vector<Core::C8::DrawRecord> recs;
    std::vector<u8> ok;
    std::vector<Core::Vkb::Graphics::NativeWhy> why;
};
thread_local C8SpotDescribed t_c8_described;

void C8SpotDescribeOne(C8SpotDescribed& st, u32 j) {
    namespace G = Core::Vkb::Graphics;
    C8SpotPass& pass = *st.pass;
    C8SpotDraw& dr = pass.draws[j];
    G::DrawDesc& dd = dr.desc;
    while (st.next_event < pass.rs_events.size() && pass.rs_events[st.next_event].before_draw <= j) {
        const C8SpotRsEvent& e = pass.rs_events[st.next_event++];
        if (e.n != 0) {
            std::memcpy(st.replay.data(), reinterpret_cast<const void*>(R<u64>(e.material + 0x178)), e.n * 16);
        }
    }
    const u64 before = dd.constants.empty() ? 0 : Core::C8::Hash64(dd.constants.data(), dd.constants.size());
    if (dr.cb12_size != 0) {
        std::memcpy(dd.constants.data(), st.replay.data(), dr.cb12_size);
    }
    if (dr.g_size != 0) {
        std::memcpy(dd.constants.data() + dr.group_at, reinterpret_cast<const void*>(dr.g_staged), dr.g_from);
        if (dr.g_from < dr.g_size && dr.g_value != 0) {
            std::memcpy(dd.constants.data() + dr.group_at + dr.g_from, reinterpret_cast<const void*>(dr.g_value + dr.g_from), dr.g_size - dr.g_from);
        }
    }
    if (!dd.constants.empty() && Core::C8::Hash64(dd.constants.data(), dd.constants.size()) != before) {
        C8S().verify_owned_moved.fetch_add(1, std::memory_order_relaxed); // (the source changed between the build and the reference's read: the race measured)
    }
    if (!dr.reread_pre && C8RereadMaterialCb(dr)) { // C8d: the material's buffer as the reference's BindMaterial read it (normally done before the reference draw: C8SpotPreDraw)
        C8S().material_cb_reread.fetch_add(1, std::memory_order_relaxed);
    }
    Core::C8::DrawRecord& rec = st.recs[j];
    rec = Core::C8::DrawRecord{};
    bool ok = G::DescribeNative(dd, rec);
    G::NativeWhy w{};
    if (!ok && C8SpotCan(dd, w, 0)) { // (ObjectStale on unchanged objects: refreshed, described again)
        rec = Core::C8::DrawRecord{};
        ok = G::DescribeNative(dd, rec);
    }
    if (ok && st.ref != nullptr && st.issued != nullptr && !st.issued->empty() && st.issued->back().first == dr.step && st.issued->back().second != 0 &&
        !st.ref->draws.empty()) {
        u32 moved = 0, differs = 0;
        C8AdoptEngineRanges(dd, rec, st.ref->draws.back(), st.ref_ctx, moved, differs, dr.material, dr.step);
        C8S().verify_engine_bytes_moved.fetch_add(moved, std::memory_order_relaxed);
        C8S().verify_engine_identity_differs.fetch_add(differs, std::memory_order_relaxed);
    }
    st.ok[j] = ok ? 1 : 0;
    st.why[j] = w;
    (ok ? C8S().verify_described : C8S().verify_describe_refused).fetch_add(1, std::memory_order_relaxed);
}
void C8SpotInterleaveBegin(C8SpotPass& pass, C8SpotDescribed& st) {
    st.pass = &pass;
    st.next = st.next_event = 0;
    st.replay = pass.stage0;
    if (st.recs.size() < pass.count) {
        st.recs.resize(pass.count);
    }
    st.ok.assign(pass.count, 0);
    st.why.assign(pass.count, Core::Vkb::Graphics::NativeWhy::NotReady);
}
void C8SpotInterleave(void* state, u32 step) {
    C8SpotDescribed& st = *static_cast<C8SpotDescribed*>(state);
    while (st.next < st.pass->count && st.pass->draws[st.next].step <= step) {
        C8SpotDescribeOne(st, st.next++);
    }
}
/// Verify, right before the reference's draw of `step` (its BindMaterial has just read the material's buffer index): the candidate draw of that step reads the
/// material's buffer now, as the pilot does right before its DrawNative (C8GbufPreDraw's rule; the engine advances the index while the pass runs)
void C8SpotPreDraw(void* state, u32 step) {
    C8SpotDescribed& st = *static_cast<C8SpotDescribed*>(state);
    for (u32 j = st.next; j < st.pass->count && st.pass->draws[j].step <= step; ++j) {
        C8SpotDraw& dr = st.pass->draws[j];
        if (dr.step == step && !dr.reread_pre) {
            dr.reread_pre = true;
            if (C8RereadMaterialCb(dr)) {
                C8S().material_cb_reread.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
}
void C8SpotInterleaveFinish(C8SpotDescribed& st) { // (the candidate's draws after the reference's last: described now)
    C8SpotInterleave(&st, ~0u);
}

/// Verify on the worker: the reference's records (per issued draw: its plan step and whether the sink took a record) paired with the candidate's DescribeNative
/// records by plan step (a draw only one side has stays: missing / extra), plus the boundary entries. A pair with a side that has no record (the sink missed a
/// reference draw; the backend would not describe a candidate draw: ObjectStale after the refresh, SlotMissing ...) is left out of both records and the instance
/// is unresolved, never a mismatch; VariantMissing on the candidate (no variant of its key exists: its key differs from every one the reference made) is a
/// placeholder record, a mismatch, as A7. True: every candidate draw was described.
bool C8SpotCompare(C8SpotPass& cand, const C8SpotDescribed& st, const Core::C8::PassRecord& ref, const std::vector<std::pair<u32, u8>>& issued,
                   const Core::C8::PassIdentity& id, bool unresolved_in, std::vector<Core::C8::SideEffect>&& ref_effects,
                   std::vector<Core::C8::SideEffect>&& cand_effects, u32 view) {
    namespace G = Core::Vkb::Graphics;
    C8SpotState& c = C8S();
    Core::C8::PassRecord ref_out, cand_out;
    ref_out.id = id;
    cand_out.id = id;
    ref_out.effects = std::move(ref_effects);
    cand_out.effects = std::move(cand_effects);
    const auto put = [](Core::C8::PassRecord& out, const Core::C8::DrawRecord& src) {
        Core::C8::DrawRecord& r = out.draws.emplace_back(src);
        r.epoch = out.id.epoch;
        r.frame = out.id.frame;
        r.view = out.id.view;
        r.pass_index = out.id.pass_index;
        r.ordinal = static_cast<u32>(out.draws.size() - 1);
    };
    thread_local Core::C8::DrawRecord described;
    bool unresolved = unresolved_in, described_all = true;
    size_t i = 0, j = 0, k = 0; // i: the reference's issued draws, k: its records, j: the candidate's draws
    while (i < issued.size() || j < cand.count) {
        const u32 rs = i < issued.size() ? issued[i].first : ~0u;
        const u32 cs = j < cand.count ? cand.draws[j].step : ~0u;
        const bool take_ref = rs != ~0u && rs <= cs;
        const bool take_cand = cs != ~0u && cs <= rs;
        const Core::C8::DrawRecord* r = nullptr;
        bool ref_dropped = false;
        if (take_ref) {
            if (issued[i].second != 0 && k < ref.draws.size()) {
                r = &ref.draws[k];
            }
            ref_dropped = issued[i].second == 0;
            k += issued[i].second != 0 ? 1 : 0;
            ++i;
        }
        bool have_cand = false, placeholder = false;
        const Core::C8::DrawRecord* cr = nullptr;
        if (take_cand) {
            const G::DrawDesc& dd = cand.draws[j].desc;
            have_cand = j < st.ok.size() && st.ok[j] != 0; // (described in step with the reference: C8SpotInterleave)
            if (have_cand) {
                cr = &st.recs[j];
            } else {
                described_all = false;
                const G::NativeWhy w = j < st.why.size() ? st.why[j] : G::NativeWhy::NotReady;
                if (static_cast<u32>(w) < c.refusals[view & 15].size()) {
                    c.refusals[view & 15][static_cast<u32>(w)].fetch_add(1, std::memory_order_relaxed); // (also the G9 census: FlatStage, Attributes ...)
                }
                if (w == G::NativeWhy::VariantMissing && !ref_dropped) {
                    described = Core::C8::DrawRecord{};
                    const std::array<u32, 8> words = {dd.kind, dd.count, dd.first, 0u, dd.instances, dd.rtv_count, 0xffffffffu, 0xffffffffu};
                    described.SetState(words.data(), static_cast<u32>(words.size()));
                    described.args = {dd.count, dd.instances, dd.first};
                    placeholder = true;
                    cr = &described;
                    c.verify_variant_missing.fetch_add(1, std::memory_order_relaxed);
                }
            }
            ++j;
        }
        const bool cand_record = have_cand || placeholder;
        if (take_ref && take_cand && r != nullptr && cand_record) {
            put(ref_out, *r);
            put(cand_out, *cr);
        } else if (take_ref && !take_cand && r != nullptr) {
            put(ref_out, *r); // (a draw only the reference made: missing)
        } else if (take_cand && !take_ref && cand_record) {
            put(cand_out, *cr); // (only the candidate: extra)
        } else {
            unresolved = true; // (a side has no record of the step: neither side's record goes in, so later draws stay paired)
            c.verify_unresolved_draws.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (k != ref.draws.size()) {
        unresolved = true; // (records without an issued draw: a capture from outside this task)
    }
    ref_out.unresolved = unresolved;
    cand_out.unresolved = unresolved;
    Core::C8::Submit(Core::C8::Side::Reference, std::move(ref_out));
    Core::C8::Submit(Core::C8::Side::Candidate, std::move(cand_out));
    return described_all;
}

/// Outcheck (TLG_C8_MODE=outcheck, on the worker): the slot's depth view (the only target; A4h cleared it before the splice) saved before the reference, as
/// C8OutcheckBegin does for A7. Null: not checked.
Core::Vkb::Stream::Outcheck::Check* C8SpotOutcheckBegin(C8SpotPass& pass, const Core::C8::PassIdentity& id, bool& control) {
    namespace G = Core::Vkb::Graphics;
    namespace O = Core::Vkb::Stream::Outcheck;
    C8SpotState& c = C8S();
    const C8OutcheckConfig& cfg = C8OC();
    const u64 seen = c.oc_seen.fetch_add(1, std::memory_order_relaxed);
    if (seen >= 8 && seen % cfg.every != 0) {
        return nullptr;
    }
    if (pass.count == 0) {
        O::Skip("no_native_draws");
        return nullptr;
    }
    for (u32 i = 0; i < pass.count; ++i) {
        G::NativeWhy w{};
        if (!C8SpotCan(pass.draws[i].desc, w, 2)) {
            O::Skip(C8WhyName(w));
            return nullptr;
        }
    }
    const G::ObjectRef& dsv = pass.draws[0].desc.dsv;
    if (dsv.object == 0) {
        O::Skip("no_depth_target");
        return nullptr;
    }
    const std::array<O::Target, 1> targets = {O::Target{.view_id = dsv.id != 0 ? dsv.id : R<u64>(dsv.object + 0x10), .depth = true}};
    const u64 k = c.oc_sampled.fetch_add(1, std::memory_order_relaxed);
    control = cfg.control && k % 4 == 3;
    const O::Meta meta{.frame = Core::DebugServer::PresentCount(), .view = id.view | (cfg.aa ? C8OutcheckAAView : 0), .seq = id.frame, .control = control};
    const char* why = nullptr;
    return O::Begin(std::span<const O::Target>{targets.data(), targets.size()}, meta, why);
}

/// C8d outcheck diagnostic (sampled worker checks, G-buffer and spot): per native redraw, what can differ between the reference's capture and the redraw
/// after it. `cb_moved`: the draw's constant bytes now (DescribeNative at the redraw) differ from the verified record's (the reference's bytes, adopted at
/// its draw): an engine constant buffer rewritten in between; `vertex_in_place`: a vertex buffer the GPU reads where the CPU writes it (not a device copy:
/// CPU-written geometry can change between the two); `material_moved`: the material's buffer index moved on since the reference's bind (the redraw keeps
/// the reference's buffer). Kept per instance (Meta.seq, the stream report's first_differences "instance"), the last 64.
struct C8OcNotesState {
    std::mutex mutex;
    std::deque<nlohmann::json> instances;
    std::atomic<u64> draws{0}, cb_moved{0}, vertex_in_place{0}, material_moved{0};
};
C8OcNotesState& C8OcNotes() {
    static C8OcNotesState state;
    return state;
}
struct C8OcNoter {
    const char* family;
    u64 seq;
    nlohmann::json flagged = nlohmann::json::array();
    u32 draws{0};
    void Note(u32 i, const C8SpotDraw& dr, const Core::C8::DrawRecord* verified) {
        namespace G = Core::Vkb::Graphics;
        C8OcNotesState& n = C8OcNotes();
        ++draws;
        bool cb_moved = false, vertex_in_place = false, material_moved = false;
        if (verified != nullptr) {
            thread_local Core::C8::DrawRecord now;
            now = Core::C8::DrawRecord{};
            cb_moved = G::DescribeNative(dr.desc, now) && now.const_hash != verified->const_hash;
        }
        for (u32 k = 0; k < dr.desc.vertex_count && k < dr.desc.vertex.size(); ++k) {
            if (const u64 object = dr.desc.vertex[k].buffer.object; object != 0) {
                Core::Vkb::BufferWindow w;
                vertex_in_place |= Core::Vkb::BufferOfObject(object, 0, R<u32>(object + 0x180), w) && !w.device;
            }
        }
        if (dr.material != 0) {
            thread_local C8SpotDraw copy;
            copy = dr;
            material_moved = C8RereadMaterialCb(copy);
        }
        n.draws.fetch_add(1, std::memory_order_relaxed);
        n.cb_moved.fetch_add(cb_moved ? 1 : 0, std::memory_order_relaxed);
        n.vertex_in_place.fetch_add(vertex_in_place ? 1 : 0, std::memory_order_relaxed);
        n.material_moved.fetch_add(material_moved ? 1 : 0, std::memory_order_relaxed);
        if ((cb_moved || vertex_in_place || material_moved) && flagged.size() < 32) {
            flagged.push_back({{"draw", i}, {"step", dr.step}, {"kind", dr.desc.kind}, {"count", dr.desc.count}, {"record", Hex64(dr.record)},
                               {"batch", Hex64(dr.batch)}, {"cb_moved", cb_moved}, {"vertex_in_place", vertex_in_place}, {"material_moved", material_moved}});
        }
    }
    void Done() {
        C8OcNotesState& n = C8OcNotes();
        std::scoped_lock lock{n.mutex};
        n.instances.push_back({{"family", family}, {"instance", seq}, {"draws", draws}, {"flagged", std::move(flagged)}});
        while (n.instances.size() > 64) {
            n.instances.pop_front();
        }
    }
};
nlohmann::json C8OcNotesReport() {
    C8OcNotesState& n = C8OcNotes();
    std::scoped_lock lock{n.mutex};
    return {{"draws", n.draws.load(std::memory_order_relaxed)}, {"cb_moved", n.cb_moved.load(std::memory_order_relaxed)},
            {"vertex_in_place", n.vertex_in_place.load(std::memory_order_relaxed)}, {"material_moved", n.material_moved.load(std::memory_order_relaxed)},
            {"instances", nlohmann::json(std::vector<nlohmann::json>(n.instances.begin(), n.instances.end()))}};
}

/// Outcheck, after the reference: R, S0 back, the native draws (no boundary: the reference applied it), N. Controls as C8OutcheckNative.
void C8SpotOutcheckNative(C8SpotPass& pass, Core::Vkb::Stream::Outcheck::Check* check, bool control, u64 seq) {
    namespace G = Core::Vkb::Graphics;
    namespace O = Core::Vkb::Stream::Outcheck;
    O::Reference(check);
    C8OcNoter noter{"spot", seq};
    const char kind = C8OC().control_kind;
    std::vector<u8>* flip = nullptr;
    for (u32 i = 0; i < pass.count && control && kind == '1'; ++i) { // (the first draw with owned bytes)
        if (!pass.draws[i].desc.constants.empty()) {
            flip = &pass.draws[i].desc.constants;
            break;
        }
    }
    const u32 skip_from = control && kind == '2' ? 0u : control && kind == '3' ? pass.count / 2 : ~0u;
    const u32 skip_to = control && kind == '2' ? pass.count : control && kind == '3' ? pass.count / 2 + 1 : 0u;
    if (flip != nullptr) {
        (*flip)[0] ^= 0x01;
    }
    u32 emitted = 0;
    bool failed = false;
    for (u32 i = 0; i < pass.count; ++i) {
        if (i >= skip_from && i < skip_to) {
            continue;
        }
        // the material's buffer as the reference bound it (read at its bind: C8SpotPreDraw); read again only for a draw verify did not reach
        noter.Note(i, pass.draws[i], t_c8_described.ok.size() > i && t_c8_described.ok[i] != 0 ? &t_c8_described.recs[i] : nullptr);
        if (!pass.draws[i].reread_pre && C8RereadMaterialCb(pass.draws[i])) {
            C8S().material_cb_reread.fetch_add(1, std::memory_order_relaxed);
        }
        const G::DrawDesc& dd = pass.draws[i].desc;
        const G::Site site{.ghidra = dd.kind == 0 ? SpotIndexedSite : SpotIndirectSite, .family = static_cast<u8>(Core::C8::Pass::Spot)};
        if (!G::DrawNative(dd, site)) {
            failed = true;
            break;
        }
        ++emitted;
        if (G::LastDrawResult().outcome == G::DrawOutcome::Dropped) {
            failed = true;
            break;
        }
    }
    if (flip != nullptr) {
        (*flip)[0] ^= 0x01;
    }
    C8S().oc_native_draws.fetch_add(emitted, std::memory_order_relaxed);
    if (failed) {
        noter.Done();
        O::Abort(check, emitted == 0 && skip_from != 0 ? "native_refused_at_draw" : "native_failed");
        return;
    }
    C8S().oc_native_passes.fetch_add(1, std::memory_order_relaxed);
    noter.Done();
    O::Finish(check);
}

} // namespace
nlohmann::json C8ViewConstantsReport();
namespace {
nlohmann::json C8SpotReport() {
    C8SpotState& c = C8S();
    const auto v = [](const std::atomic<u64>& a) { return a.load(std::memory_order_relaxed); };
    nlohmann::json kinds = nlohmann::json::object();
    for (u32 k = 0; k < c.kind_views.size(); ++k) {
        if (v(c.kind_views[k]) != 0) {
            kinds[std::to_string(k)] = {{"atlas_slot", k & 3}, {"cache_bits", k >> 2}, {"views", v(c.kind_views[k])}, {"native_views", v(c.kind_native[k])}};
        }
    }
    nlohmann::json views = nlohmann::json::object();
    for (u32 i = 0; i < 16; ++i) {
        if (v(c.view_tasks[i]) != 0) {
            nlohmann::json j = {{"tasks", v(c.view_tasks[i])}, {"draws", v(c.view_draws[i])}, {"triangles", v(c.view_triangles[i])},
                                {"described_kind0", v(c.view_kind0[i])}, {"described_kind2", v(c.view_kind2[i])}, {"described_ps_null", v(c.view_ps_null[i])}};
            {
                nlohmann::json r = nlohmann::json::object();
                for (u32 w = 0; w < c.refusals[i].size(); ++w) {
                    if (v(c.refusals[i][w]) != 0) {
                        r[C8WhyName(static_cast<Core::Vkb::Graphics::NativeWhy>(w))] = v(c.refusals[i][w]);
                    }
                }
                j["verify_refusals"] = r;
            }
            views[std::to_string(i)] = j;
        }
    }
    return {{"disabled_by_submit_failure", c.disabled.load(std::memory_order_relaxed)},
            {"passes_built", v(c.built)},
            {"draws_built", v(c.built_draws)},
            {"build_faults", v(c.build_faults)},
            {"pilot_passes_native", v(c.native_passes)},
            {"pilot_draws_native", v(c.native_draws)},
            {"pilot_submit_failed", v(c.submit_failed)},
            {"pilot_tally", {{"partial_passes", v(c.partial_passes)}, {"partial_rejected", v(c.partial_rejected)}, {"dropped_tolerated", v(c.dropped_tolerated)},
                             {"dropped_injected", v(c.dropped_injected)}}},
            {"pilot_refused_whole_view", v(c.refused_pilot)},
            {"pilot_retried_draws", v(c.pilot_retried_draws)},
            {"stale_refs", [&] {
                 static constexpr const char* scopes[] = {"verify", "pilot", "outcheck"};
                 static constexpr const char* classes[] = {"shaders", "targets", "index_args", "srv", "sampler", "cb"};
                 nlohmann::json j = nlohmann::json::object();
                 for (u32 sc = 0; sc < 3; ++sc) {
                     nlohmann::json r = nlohmann::json::object(), x = nlohmann::json::object();
                     for (u32 i = 0; i < 6; ++i) {
                         r[classes[i]] = v(c.stale_refreshed[sc][i]);
                         x[classes[i]] = v(c.stale_replaced[sc][i]);
                     }
                     j[scopes[sc]] = {{"refreshed_same_object", r}, {"replaced_object", x}};
                 }
                 return j;
             }()},
            {"verify", {{"reference_draws_issued", v(c.ref_issued)}, {"reference_draws_captured", v(c.ref_captured)}, {"candidate_draws_described", v(c.verify_described)},
                        {"candidate_draws_refused", v(c.verify_describe_refused)}, {"candidate_variant_missing_as_mismatch", v(c.verify_variant_missing)},
                        {"draws_unresolved", v(c.verify_unresolved_draws)}, {"arena_short_unresolved", v(c.verify_arena_short)},
                        {"reference_faults", v(c.verify_generate_faults)}, {"owned_bytes_moved_since_build", v(c.verify_owned_moved)},
                        {"engine_cb_bytes_moved_between_reads", v(c.verify_engine_bytes_moved)}, {"engine_cb_object_differs", v(c.verify_engine_identity_differs)}}},
            {"material_cb_reread", v(c.material_cb_reread)},
            {"views_by_kind", kinds},
            {"by_view", views},
            {"outcheck", {{"verify_instances_seen", v(c.oc_seen)}, {"sampled", v(c.oc_sampled)}, {"native_passes", v(c.oc_native_passes)}, {"native_draws", v(c.oc_native_draws)}}},
            {"native_leaf_view_constants", C8ViewConstantsReport()}};
}

// ------------------------------------------------------------------------------------------------------------------------------- C8d: the G-buffer view
// C8d (native plan/c8/c8d-gbuffer-contract.md; TLG_C8_MODE=verify|outcheck|pilot with TLG_C8_PASSES=gbuffer): the main G-buffer list that ParKickG hands to the
// P1 workers (split in chunks, each its own task, snapshot and splice) as explicit draws: kinds 0 (indexed) and 2 (indirect instance groups, with vertex input:
// the group's input layout and vertex buffer slots 0 / 1). A parallel section to the spot's (contract section 7): the verified spot path is not changed; the
// leaf helpers below (C8GroupData, C8MaterialWords, C8EmitSlots, C8ReplayOwned) are the ones the spot is meant to move onto later (stage 5).
// Per chunk (the instance; identity: pass GBuffer, frame = the family's sequence of the pass, view 0, pass_index = chunk):
//   description  C8BuildGbufPass: GenerateGBuffer's order and skip rules over the chunk's plan and snapshots; the per-batch depth-stencil state and stencil reference,
//                the raster mask 0x26, the sticky words 0x840 / 0x588 / 0x590, PS SRV 60 from the kick (task.v_b60), the fetch gate of TakeDrawWorker (a group draw
//                whose vertex shader has no fetch shader yet: refused on both sides, not a draw).
//   verify       GenerateGBuffer runs as today with the reference sink set; the candidate is described in step with it (C8GbufInterleave), owned bytes re-read.
//   outcheck     on the one chunk the kick selected (task.c8_oc): every colour target and the depth stencil view (up to 7 + 1).
//   pilot        CanDrawNative on all, DrawNative in plan order; a Submit failure the legacy path shares (an image the backend does not know yet: LastNativeDrop
//                Image) is a skipped draw, as the captured path skips it; any other failure after the first draw switches the family off.
// Boundary entries: E1 draws / triangles, E2 stamps, E6 skips (refused, rs_fail, group_fail, fetch-gate refusals), E11 (lookup failures, in rs_fail). E4 (arena need),
// E5 (private renames), E7 (splice order), E8 (dead snapshot), E9 (locks: kept while reading), E10 (learn requests: before the decision) are not records.

struct C8GbufDraw : C8SpotDraw {
    u64 depth_stencil{};
    u8 stencil_ref{};
};
struct C8GbufFixed {
    u64 raster{}, ps{}, depth_stencil{};
    u8 stencil_ref{};
    const VkbVulkan::FixedState* fixed{};
    std::array<u64, 24> key{};
};
struct C8GbufPass {
    const char* reason{nullptr};
    std::vector<C8GbufDraw> draws;
    u32 count{0};
    std::vector<C8GbufFixed> fixed;
    std::vector<u64> stamped; // E2: distinct VS, PS, blend, raster, depth-stencil objects of the draws, in draw order
    s64 triangles{0};         // E1 (the described draws)
    u32 drawn{0};             // E1: the draws the legacy run counts (described + fetch-gate refused)
    s64 drawn_triangles{0};
    u32 refused{0}, rs_fail{0}, group_fail{0}, gate_refused{0}; // E6 (refused includes gate_refused, as t.refused)
    std::vector<u32> gate_steps;                                // the steps the fetch gate refuses (no draw on either side)
    u32 kind0{0}, kind2{0}, with_layout{0};
    u32 stamp{0};
    u64 blend{0};
    std::unordered_map<u64, Core::Vkb::Graphics::ObjectRef> refs;
    std::array<u8, ParStageBytes> stage0{};
    std::vector<C8SpotRsEvent> rs_events;
};
thread_local C8GbufPass t_c8_gbuf;

struct C8GbufState {
    std::atomic<u64> seq{0};
    std::atomic<bool> disabled{false};
    std::atomic<u64> built{0}, built_draws{0}, build_faults{0}, native_passes{0}, native_draws{0}, submit_failed{0}, refused_pilot{0}, image_skips{0};
    std::atomic<u64> partial_passes{0}, partial_rejected{0}, dropped_tolerated{0}, dropped_injected{0}; // rev3 PassTally (c8t-attribution.md)
    std::atomic<u64> pilot_retried_draws{0};
    std::atomic<u64> ref_issued{0}, ref_captured{0}, ref_gate_refused{0}, verify_described{0}, verify_describe_refused{0}, verify_unresolved_draws{0};
    std::atomic<u64> verify_variant_missing{0}, verify_arena_short{0}, verify_generate_faults{0}, verify_owned_moved{0};
    std::array<std::atomic<u64>, 16> kind_views{}, kind_native{}; // coverage slot: chunk | (colour targets - 4, 0 .. 3) << 2
    std::array<std::atomic<u64>, 4> chunk_kind0{}, chunk_kind2{}, chunk_layout{}, chunk_gate{};
    std::array<std::array<std::atomic<u64>, static_cast<size_t>(Core::Vkb::Graphics::NativeWhy::Count)>, 4> refusals{}; // by chunk
    std::array<std::array<std::atomic<u64>, 6>, 3> stale_refreshed{}, stale_replaced{}; // scope (verify, pilot, outcheck) x class (C8SpotRefresh's; 2 includes vertex buffers)
    std::atomic<u64> oc_seen{0}, oc_sampled{0}, oc_native_passes{0}, oc_native_draws{0}, oc_aborted{0};
    std::atomic<u64> verify_gate_paired{0}, census_tagged_chunks{0};
    std::atomic<u64> verify_engine_bytes_moved{0}, verify_engine_identity_differs{0};
    std::atomic<u64> material_cb_reread{0}, oc_pick{0};
    std::atomic<u64> oc_handover_skipped{0}; // C8m: sampled chunks left out of outcheck for a hand-over draw (or one not known yet)
    std::mutex oc_mutex;
    std::vector<nlohmann::json> cb_samples; // (oc_mutex) the first engine constant buffer slots whose object differed (C8AdoptEngineRanges)
    std::map<u32, std::pair<u64, u64>> oc_by_key; // outcheck: key (C8GbufOutcheckKey) -> (checks begun, their native draws)
};
C8GbufState& C8GB() {
    static C8GbufState state;
    return state;
}

/// The coverage slot of a G-buffer chunk: chunk (0 .. 3) | (colour targets clamped to 4 .. 7, minus 4) << 2
u32 C8GbufKind(u32 chunk, u32 targets) {
    return (chunk & 3u) | ((std::clamp<u32>(targets, 4, 7) - 4) << 2);
}

// ---- leaf helpers (pure functions of their inputs; the G-buffer's now, the spot's after stage 5)

/// GroupBindWorker's effect as a description: the context words into `words`, the instance data (staged, then the engine half's tail) into `data` with its
/// recipe. False: the legacy run's group_fail (the whole batch refused).
bool C8GroupData(const BatchLevel& level, std::array<u8, 0xd80>& words, std::vector<u8>& data, bool& owned, u64& staged_out, u64& value_out, u32& from_out) {
    const u64 uploader = R<u64>(level.group_object + 0xf0);
    u64 buffer = 0, staged = 0, value = 0;
    s32 staged_bytes = 0;
    if (uploader != 0) {
        const u64 node = R<u64>(uploader);
        buffer = R<u64>(node + 0x10);
        const s32 index = R<s32>(uploader + 0x28);
        value = R<u64>(uploader + 0x18 + static_cast<u64>(index & 1) * 8);
        staged = R<u64>(uploader + 8);
        staged_bytes = R<s32>(uploader + 0x10);
        if ((index != 0 && index != 1) || buffer == 0 || R<s32>(buffer + 0x124) != 1 || (R<u8>(buffer + 0x188) & 4) == 0 || R<u32>(buffer + 0x180) == 0 || staged_bytes < 0 ||
            level.g340 != buffer) {
            return false;
        }
    }
    const auto put = [&](u32 offset, const void* bytes, u32 size) { std::memcpy(words.data() + offset, bytes, size); };
    put(0x70, &level.g70, 8);
    put(0x78, &level.g78, 8);
    put(0x170, &level.g170, 4);
    put(0x174, &level.g174, 4);
    const u64 zero = 0;
    put(0x1f0, &zero, 8);
    if (uploader != 0) {
        const u32 size = R<u32>(buffer + 0x180);
        const u32 from_staged = std::min<u32>(static_cast<u32>(staged_bytes), size);
        data.assign(size, 0);
        std::memcpy(data.data(), reinterpret_cast<const void*>(staged), from_staged);
        if (from_staged < size && value != 0) {
            std::memcpy(data.data() + from_staged, reinterpret_cast<const void*>(value + from_staged), size - from_staged);
        }
        owned = true;
        staged_out = staged, value_out = value, from_out = from_staged;
        put(0x340, &level.g340, 8);
    }
    put(0x800, level.gtable.data(), level.table_dwords * 8);
    return true;
}

/// BindMaterialImpl's words (the material's render object under its reader lock) into `words`
void C8MaterialWords(u64 material, std::array<u8, 0xd80>& words) {
    const auto put = [&](u32 offset, const void* bytes, u32 size) { std::memcpy(words.data() + offset, bytes, size); };
    ReaderLock(material + 0x1e0);
    const u64 object = R<u64>(material + 0x38);
    put(0x980, reinterpret_cast<const void*>(object + 0x450), 0x48);
    if (R<u32>(object + 0x444) != 0) {
        put(0x9d0, reinterpret_cast<const void*>(object + 0x498), 0x48);
    }
    if (const u64 views = R<u64>(object + 0x4f0); views != 0) {
        put(0x790, reinterpret_cast<const void*>(views), R<u32>(object + 0x4f8) * 8);
    }
    if (const u64 views = R<u64>(object + 0x4e0); views != 0) {
        put(0xb38, reinterpret_cast<const void*>(views), R<u32>(object + 0x4e8) * 8);
    }
    const u64 index_word = R<u64>(object + 0x440);
    const u64 index = (index_word & 0xffffffffull) * 0xb0;
    const u64 slot = R<u64>(object + 0xc0 + index);
    put(0x290, &slot, 8);
    put(0x310, &slot, 8);
    if ((index_word >> 32) != 0) {
        const u64 second = R<u64>(object + 0x2d0 + index);
        put(0x298, &second, 8);
        put(0x318, &second, 8);
    }
    ReaderUnlock(material + 0x1e0);
}

/// ResourceSetStep's worker branch as a description (the material gate included): textures into `words`, the matrices into `stage`, CB 12's bytes into `cb12`.
/// `failed`: the legacy run's step_failed (rs_fail counted by the caller). True: the staging block was updated (an rs event).
bool C8ResourceSetBlock(u64 rd, u64 material, u64 object_list, bool rs_clone_ok, std::array<u8, 0xd80>& words, std::array<u8, ParStageBytes>& stage,
                        std::vector<u8>& cb12, bool& cb12_owned, bool& failed, u32& n_out) {
    failed = false;
    if (!(R<s32>(material + 0x1bc) != 0 || R<u64>(material + 0x48) != 0)) {
        return false;
    }
    const u64 buffer = R<u64>(rd + 0x2910 + 0xef0);
    if (buffer == 0 || R<s32>(buffer + 0x124) != 1 || (R<u8>(buffer + 0x188) & 4) == 0 || R<u32>(buffer + 0x180) < 112) {
        failed = true;
        return false;
    }
    bool lookup_failed = false;
    const auto render_data = [&](u64 object) -> u64 { // HandleLookup's worker rule (no creation), then + 0x48
        if (object == 0) {
            return 0;
        }
        const u64 texture = R<u64>(object + 0x38);
        if (R<s32>(object + 0x20) != 0 || texture == 0) {
            lookup_failed = true;
            return 0;
        }
        return R<u64>(texture + 0x48);
    };
    std::array<u64, 8> slot;
    slot.fill(render_data(R<u64>(object_list + 0x30)));
    const u32 n = std::min<u32>(7, R<u32>(material + 0x180));
    std::array<u8, 112> matrices{};
    if (n != 0) {
        std::memcpy(matrices.data(), reinterpret_cast<const void*>(R<u64>(material + 0x178)), n * 16);
    }
    auto* lock = reinterpret_cast<std::atomic<s32>*>(material + 0x1a4);
    for (;;) {
        s32 expected = 0;
        if (lock->compare_exchange_strong(expected, 1)) {
            break;
        }
        std::this_thread::yield();
    }
    const u32 count = std::min<u32>(8, R<u32>(material + 0x198));
    const u64 entries = R<u64>(material + 400);
    for (u32 i = 0; i < count; ++i) {
        u64 data = render_data(R<u64>(entries + u64{i} * 8));
        if (data == 0) {
            data = render_data(R<u64>(object_list + 0x38));
        }
        slot[i] = data;
    }
    {
        s32 expected = 1;
        lock->compare_exchange_strong(expected, 0);
    }
    if (lookup_failed) {
        failed = true;
        return false;
    }
    const u32 mask = R<u32>(material + 0x170);
    if ((mask & 1) != 0) {
        std::memcpy(words.data() + 0xa40, slot.data(), 64);
    }
    if ((mask & 2) != 0) {
        std::memcpy(words.data() + 0x740, slot.data(), 64);
    }
    const u32 size = R<u32>(buffer + 0x180);
    if (size > ParStageBytes || !rs_clone_ok) {
        failed = true;
        return false;
    }
    if (n != 0) {
        std::memcpy(stage.data(), matrices.data(), n * 16);
    }
    cb12.assign(stage.data(), stage.data() + size);
    cb12_owned = true;
    std::memcpy(words.data() + 0x2e0, &buffer, 8);
    std::memcpy(words.data() + 0x360, &buffer, 8);
    n_out = n;
    return true;
}

/// The slots of a draw from the word image, sorted (stage, kind, slot): non-zero shader resources and samplers; every constant buffer slot named (CB 12 and 0x340
/// owned when given)
template <class Ref>
void C8EmitSlots(const std::array<u8, 0xd80>& words, const std::array<u64, 32>& sampler, bool cb12_owned, u32 cb12_size, bool group_owned, u32 group_at, u32 group_size,
                 Ref&& ref, Core::Vkb::Graphics::DrawDesc& dd, u64 vs = 0, u64 ps = 0) {
    namespace G = Core::Vkb::Graphics;
    const auto word = [&](u32 offset) {
        u64 v;
        std::memcpy(&v, words.data() + offset, 8);
        return v;
    };
    for (u8 st = 0; st < 2; ++st) {
        // C8i: a flat stage's table inputs read every slot the engine's masks name (19 resources, 21 samplers): those are named even when empty (object 0)
        const u64 shader = st == 0 ? vs : ps;
        const std::array<u64, 2> srv_mask = shader != 0 ? Core::NativeDraw::UsedSlotsOf(shader, 19) : std::array<u64, 2>{};
        const u64 sampler_mask = shader != 0 ? Core::NativeDraw::UsedSlotsOf(shader, 21)[0] : 0;
        for (u32 i = 0; i < 128; ++i) {
            const u64 object = word(0x580 + st * 0x400 + i * 8);
            if (object != 0 || ((srv_mask[i >> 6] >> (i & 63)) & 1) != 0) {
                dd.slots.push_back({.stage = st, .kind = 1, .slot = static_cast<u8>(i), .object = object != 0 ? ref(object) : Core::Vkb::Graphics::ObjectRef{}});
            }
        }
        for (u32 i = 0; i < 16; ++i) {
            const u64 object = sampler[st * 16 + i];
            if (object != 0 || ((sampler_mask >> i) & 1) != 0) {
                dd.slots.push_back({.stage = st, .kind = 2, .slot = static_cast<u8>(i), .object = object != 0 ? ref(object) : Core::Vkb::Graphics::ObjectRef{}});
            }
        }
        for (u32 i = 0; i < 16; ++i) {
            const u32 at = 0x280 + st * 0x80 + i * 8;
            G::SlotBinding b{.stage = st, .kind = 3, .slot = static_cast<u8>(i)};
            if ((at == 0x2e0 || at == 0x360) && cb12_owned) {
                b.cb.kind = G::ConstRange::Kind::Owned;
                b.cb.offset = 0;
                b.cb.size = cb12_size;
                b.cb.buffer = ref(word(at)); // (C8i: a flat stage's table names the engine object; the bytes stay the owned ones)
            } else if (at == 0x340 && group_owned) {
                b.cb.kind = G::ConstRange::Kind::Owned;
                b.cb.offset = group_at;
                b.cb.size = group_size;
                b.cb.buffer = ref(word(at));
            } else if (const u64 object = word(at); object != 0) {
                b.cb.kind = G::ConstRange::Kind::Engine;
                b.cb.buffer = ref(object);
            }
            dd.slots.push_back(b);
        }
    }
}

struct C8GbufInputs {
    const u8* ctx{};       // the chunk's context snapshot
    const u8* rs_object{}; // the resource set's buffer object at the hand-over
};

/// C8d: one chunk's plan as explicit draws (GenerateGBuffer, worker run, mirrored). Reads engine objects (guarded by the caller) under the locks GenerateGBuffer takes;
/// writes nothing outside `out`. False: `out.reason`.
bool C8BuildGbufPass(const GPlan& plan, const C8GbufInputs& in, C8GbufPass& out) {
    namespace G = Core::Vkb::Graphics;
    const u64 rd = plan.render_device;
    const u8* snap = in.ctx;
    const auto sw = [&](u32 offset) {
        u64 v;
        std::memcpy(&v, snap + offset, 8);
        return v;
    };
    const auto sw32 = [&](u32 offset) {
        u32 v;
        std::memcpy(&v, snap + offset, 4);
        return v;
    };
    out.reason = nullptr;
    out.count = 0;
    out.fixed.clear();
    out.stamped.clear();
    out.refs.clear();
    out.gate_steps.clear();
    out.triangles = out.drawn_triangles = 0;
    out.drawn = 0;
    out.refused = out.rs_fail = out.group_fail = out.gate_refused = 0;
    out.kind0 = out.kind2 = out.with_layout = 0;
    out.stamp = sw32(0x47ac);
    const auto fail = [&](const char* reason) {
        out.reason = reason;
        return false;
    };
    const auto ref = [&](u64 object) -> G::ObjectRef {
        if (object == 0) {
            return {};
        }
        if (const auto it = out.refs.find(object); it != out.refs.end()) {
            return it->second;
        }
        const G::ObjectRef r = C8Ref(object);
        out.refs.emplace(object, r);
        return r;
    };
    if (sw(0x4680) != 0 || sw(0x4688) != 0 || sw32(0x130c8) == 0x200) {
        return fail("special_stage");
    }
    thread_local std::array<u8, 0xd80> words;
    std::memcpy(words.data(), snap, words.size());
    const auto put64 = [&](u32 offset, u64 value) { std::memcpy(words.data() + offset, &value, 8); };
    const auto word = [&](u32 offset) {
        u64 v;
        std::memcpy(&v, words.data() + offset, 8);
        return v;
    };
    thread_local std::vector<u8> cb12, cb_group;
    bool cb12_owned = false, group_owned = false;
    thread_local std::array<u8, ParStageBytes> stage;
    stage.fill(0);
    const bool rs_clone_ok = R<u64>(rd + 0x2910 + 0xef0) != 0;
    if (rs_clone_ok) {
        u32 size = 0;
        std::memcpy(&size, in.rs_object + 0x180, 4);
        std::memcpy(stage.data(), reinterpret_cast<const void*>(rd + 0x2910 + 0xe80), std::min<u32>(size, ParStageBytes));
    }
    out.stage0 = stage;
    out.rs_events.clear();
    u64 g_staged = 0, g_value = 0;
    u32 g_from = 0;

    // the pass's inputs the chunk does not write (S5 set them before the kick)
    const u64 blend = sw(0x46f0), dsv = sw(0x44d0), target7 = sw(0x130e0);
    out.blend = blend;
    const u32 rtv_count = std::min<u32>(sw32(0x4484), 7);
    std::array<u32, 4> blend_factor{};
    std::array<u32, 6> viewport{};
    for (u32 i = 0; i < 4; ++i) {
        blend_factor[i] = sw32(0x46f8 + i * 4);
    }
    for (u32 i = 0; i < 6; ++i) {
        viewport[i] = sw32(0x44ec + i * 4);
    }
    std::array<u64, 32> sampler{};
    for (u32 s = 0; s < 2; ++s) {
        for (u32 i = 0; i < 16; ++i) {
            sampler[s * 16 + i] = sw(0x1d80 + s * 0x80 + i * 8);
        }
    }
    // the state GenerateGBuffer tracks: the depth-stencil object and stencil reference per batch flags, the raster hysteresis (both start per chunk)
    u64 depth_stencil = sw(0x46e0);
    u8 stencil_ref = snap[0x46e8];
    u32 local_158 = 0;
    u64 raster_object = sw(0x46c8);
    bool raster_flag = false;
    u32 instance_word = sw32(0x4724);
    const auto stamp_once = [&](u64 object) {
        if (object != 0 && std::find(out.stamped.begin(), out.stamped.end(), object) == out.stamped.end()) {
            out.stamped.push_back(object);
        }
    };
    put64(0x68, plan.v_68);
    put64(0xb60, plan.v_b60);
    const u64 object_list = R<u64>(R<u64>(Global(GlobalContext)) + 0x38);
    const u32 pass_flags = plan.flags;
    for (const GBatch& gb : plan.batches) {
        const BatchLevel& level = gb.level;
        if (pass_flags != 0 && local_158 != gb.flags_value) {
            depth_stencil = plan.v_3c28;
            stencil_ref = static_cast<u8>(gb.flags_value);
            local_158 = gb.flags_value;
        }
        if (gb.has_second) {
            put64(0x840, gb.v840);
        }
        if (!gb.has_mesh) {
            continue;
        }
        put64(0x580, level.value_580);
        if (!level.group) {
            put64(0x68, 0);
            put64(0x58, level.view_58);
            put64(0x60, 0x39);
            if (gb.pair) {
                put64(0x580, level.value_580);
                put64(0x588, gb.v588);
                put64(0x590, gb.v590);
            }
        } else {
            if (level.only_580) {
                continue;
            }
            if (!C8GroupData(level, words, cb_group, group_owned, g_staged, g_value, g_from)) {
                ++out.group_fail;
                out.refused += level.step_count;
                continue;
            }
            put64(0x68, gb.v68_group);
            put64(0x58, level.view_58);
            put64(0x60, 0x39);
        }
        put64(0x288, level.pass_object_288);
        put64(0x308, level.pass_object_288);
        for (u32 i = level.table_count; i-- > 0;) {
            put64(0x6c0 + level.table[i].first * 8, level.table[i].second);
        }
        for (u32 s = level.first_step; s < level.first_step + level.step_count; ++s) {
            const GStep& step = plan.steps[s];
            const u64 material = step.material;
            bool step_failed = false;
            u32 n = 0;
            if (C8ResourceSetBlock(rd, material, object_list, rs_clone_ok, words, stage, cb12, cb12_owned, step_failed, n)) {
                out.rs_events.push_back({out.count, material, n});
            }
            if (step_failed) {
                ++out.rs_fail;
            }
            const bool raster = (R<u32>(material + 0xd4) & 0x26) != 0;
            if (raster != raster_flag) {
                raster_flag = raster;
                raster_object = R<u64>(rd + (raster ? 0x3bf8 : 0x3bf0));
            }
            if (step.variant == 0) {
                return fail("variant_null"); // (the scan gives every step a variant; the legacy run would read through a null one)
            }
            const u64 vs = R<u64>(step.variant + 8), ps = R<u64>(step.variant + 0x18);
            C8MaterialWords(material, words);
            const s32 triangles = R<s32>(step.record + 0x14);
            if (step_failed) {
                ++out.refused;
                continue;
            }
            const u64 layout = word(0x68);
            const u64 fetch = Core::NativeDraw::FetchObjectFor(layout, vs);
            if (layout != 0 && vs != 0 && fetch == 0) {
                // TakeDrawWorker's fetch gate: the legacy run counts the draw (t.draws, triangles) and refuses it (t.refused); no draw on either side
                ++out.refused;
                ++out.gate_refused;
                ++out.drawn;
                out.drawn_triangles += triangles;
                out.gate_steps.push_back(s);
                continue;
            }
            if (vs == 0 || R<u64>(vs + 0x420) != 0) {
                return fail("special_stage");
            }
            const C8GbufFixed* fixed = nullptr;
            for (const C8GbufFixed& e : out.fixed) {
                if (e.raster == raster_object && e.ps == ps && e.depth_stencil == depth_stencil && e.stencil_ref == stencil_ref) {
                    fixed = &e;
                    break;
                }
            }
            if (fixed == nullptr) {
                Core::NativeDraw::FixedInputs fi;
                fi.blend = blend, fi.raster = raster_object, fi.depth_stencil = depth_stencil;
                fi.dsv = dsv, fi.ps = ps;
                fi.topology = 4;
                fi.target7 = target7 != 0;
                fi.stencil_ref = stencil_ref;
                fi.blend_factor = blend_factor;
                fi.viewport = viewport;
                C8GbufFixed e{.raster = raster_object, .ps = ps, .depth_stencil = depth_stencil, .stencil_ref = stencil_ref};
                e.fixed = Core::NativeDraw::FixedStateFrom(fi, &e.key);
                if (e.fixed == nullptr) {
                    return fail("fixed_state_null");
                }
                out.fixed.push_back(e);
                fixed = &out.fixed.back();
            }
            if (out.count == out.draws.size()) {
                out.draws.emplace_back();
            }
            C8GbufDraw& dr = out.draws[out.count++];
            dr.step = s, dr.triangles = triangles, dr.vs = vs, dr.ps = ps, dr.raster = raster_object, dr.material = material;
            dr.depth_stencil = depth_stencil, dr.stencil_ref = stencil_ref;
            dr.record = step.record, dr.batch = level.batch, dr.reread_swapped = false, dr.reread_pre = false;
            G::DrawDesc& dd = dr.desc;
            dd.Clear();
            if (level.group) {
                dd.kind = 2;
                dd.args = ref(level.indirect_buffer);
                dd.args_offset = static_cast<u32>(u64{step.index} * 0xd8);
                dd.instances = instance_word;
                ++out.kind2;
            } else {
                dd.kind = 0;
                dd.count = static_cast<u32>(triangles * 3);
                dd.first = R<u32>(step.record + 0x10);
                dd.base_vertex = 0;
                dd.instances = 1;
                instance_word = 1;
                ++out.kind0;
            }
            u32 index_format = 0, index_type = 0;
            std::memcpy(&index_format, words.data() + 0x60, 4);
            std::memcpy(&index_type, words.data() + 0x64, 4);
            dd.index = {.view = ref(word(0x58)), .format = index_format, .type = index_type};
            dd.vs = ref(vs);
            dd.ps = ref(ps);
            dd.input_layout = layout;
            dd.fetch = fetch;
            dd.vertex_count = 0;
            if (layout != 0) {
                ++out.with_layout;
                for (u32 slot = 0; slot < 2; ++slot) { // (the vertex buffer slots GroupBindWorker binds: 0x70 / 0x78, strides 0x170 / 0x174, offsets 0x1f0 / 0x1f4)
                    if (const u64 buffer = word(0x70 + slot * 8); buffer != 0) {
                        u32 stride = 0, offset = 0;
                        std::memcpy(&stride, words.data() + 0x170 + slot * 4, 4);
                        std::memcpy(&offset, words.data() + 0x1f0 + slot * 4, 4);
                        dd.vertex[dd.vertex_count++] = {.slot = static_cast<u8>(slot), .buffer = ref(buffer), .stride = stride, .offset = offset};
                    }
                }
            }
            dd.fixed = fixed->fixed;
            dd.fixed_key = fixed->key;
            dd.rtv_count = rtv_count;
            for (u32 i = 0; i < 7; ++i) {
                dd.rtv[i] = i < rtv_count ? ref(sw(0x4488 + i * 8)) : G::ObjectRef{};
            }
            dd.rtv[7] = ref(target7);
            dd.dsv = ref(dsv);
            u32 group_at = 0;
            if (cb12_owned) {
                dd.constants.assign(cb12.begin(), cb12.end());
            }
            if (group_owned) {
                group_at = (static_cast<u32>(dd.constants.size()) + 255u) & ~255u;
                dd.constants.resize(group_at + cb_group.size());
                std::memcpy(dd.constants.data() + group_at, cb_group.data(), cb_group.size());
            }
            dr.cb12_size = cb12_owned ? static_cast<u32>(cb12.size()) : 0;
            dr.group_at = group_at;
            dr.g_size = group_owned ? static_cast<u32>(cb_group.size()) : 0;
            dr.g_staged = g_staged, dr.g_value = g_value, dr.g_from = g_from;
            C8EmitSlots(words, sampler, cb12_owned, static_cast<u32>(cb12.size()), group_owned, group_at, static_cast<u32>(cb_group.size()), ref, dd, vs, ps);
            out.triangles += triangles;
            ++out.drawn;
            out.drawn_triangles += triangles;
            for (const u64 object : {vs, ps, blend, raster_object, depth_stencil}) {
                stamp_once(object);
            }
        }
        if (level.group) {
            const std::array<u8, 0x30> zeros{};
            std::memcpy(words.data() + 0x70, zeros.data(), 16);
            put64(0x170, 0);
            put64(0x1f0, 0);
            put64(0x340, 0);
            group_owned = false;
            std::memcpy(words.data() + 0x800, zeros.data(), 0x30);
        }
    }
    C8GB().built.fetch_add(1, std::memory_order_relaxed);
    C8GB().built_draws.fetch_add(out.count, std::memory_order_relaxed);
    return true;
}

bool C8BuildGbufGuarded(const GPlan& plan, const C8GbufInputs& in, C8GbufPass& out) {
    struct A {
        const GPlan* plan;
        const C8GbufInputs* in;
        C8GbufPass* out;
        bool ok;
    } a{&plan, &in, &out, false};
    if (!NativeDraw::GuardedCall([](void* p) { auto* a = static_cast<A*>(p); a->ok = C8BuildGbufPass(*a->plan, *a->in, *a->out); }, &a)) {
        C8GB().build_faults.fetch_add(1, std::memory_order_relaxed);
        out.reason = "build_fault";
        return false;
    }
    return a.ok;
}

/// CanDrawNative with one refresh on ObjectStale (C8SpotRefresh, vertex buffers included in class 2), counted in the G-buffer's stale table (`scope`: 0 verify, 1 pilot, 2 outcheck)
bool C8GbufCan(Core::Vkb::Graphics::DrawDesc& dd, Core::Vkb::Graphics::NativeWhy& why, u32 scope) {
    namespace G = Core::Vkb::Graphics;
    if (G::CanDrawNative(dd, &why)) {
        return true;
    }
    if (why != G::NativeWhy::ObjectStale) {
        return false;
    }
    std::array<u32, 6> refreshed{}, replaced{};
    const bool any = C8SpotRefresh(dd, refreshed, replaced);
    for (u32 i = 0; i < 6; ++i) {
        C8GB().stale_refreshed[scope][i].fetch_add(refreshed[i], std::memory_order_relaxed);
        C8GB().stale_replaced[scope][i].fetch_add(replaced[i], std::memory_order_relaxed);
    }
    return any && G::CanDrawNative(dd, &why);
}

/// The owned bytes of draw `j` read again from their sources (the rs events replayed over `replay`, the group's staged data). True: they changed since the build.
bool C8ReplayOwned(std::vector<C8SpotRsEvent>& events, u32& next_event, std::array<u8, ParStageBytes>& replay, C8SpotDraw& dr, u32 j) {
    Core::Vkb::Graphics::DrawDesc& dd = dr.desc;
    while (next_event < events.size() && events[next_event].before_draw <= j) {
        const C8SpotRsEvent& e = events[next_event++];
        if (e.n != 0) {
            std::memcpy(replay.data(), reinterpret_cast<const void*>(R<u64>(e.material + 0x178)), e.n * 16);
        }
    }
    const u64 before = dd.constants.empty() ? 0 : Core::C8::Hash64(dd.constants.data(), dd.constants.size());
    if (dr.cb12_size != 0) {
        std::memcpy(dd.constants.data(), replay.data(), dr.cb12_size);
    }
    if (dr.g_size != 0) {
        std::memcpy(dd.constants.data() + dr.group_at, reinterpret_cast<const void*>(dr.g_staged), dr.g_from);
        if (dr.g_from < dr.g_size && dr.g_value != 0) {
            std::memcpy(dd.constants.data() + dr.group_at + dr.g_from, reinterpret_cast<const void*>(dr.g_value + dr.g_from), dr.g_size - dr.g_from);
        }
    }
    return !dd.constants.empty() && Core::C8::Hash64(dd.constants.data(), dd.constants.size()) != before;
}

/// Verify: the candidate described in step with the reference (as the spot's C8SpotDescribed)
struct C8GbufDescribed {
    C8GbufPass* pass{};
    Core::C8::PassRecord* ref{};
    const std::vector<std::pair<u32, u8>>* issued{};
    const u8* ref_ctx{};
    u32 chunk{0};
    u32 next{0}, next_event{0};
    std::array<u8, ParStageBytes> replay{};
    std::vector<Core::C8::DrawRecord> recs;
    std::vector<u8> ok;
    std::vector<Core::Vkb::Graphics::NativeWhy> why;
};
thread_local C8GbufDescribed t_c8_gdescribed;

void C8GbufDescribeOne(C8GbufDescribed& st, u32 j) {
    namespace G = Core::Vkb::Graphics;
    C8GbufPass& pass = *st.pass;
    C8GbufDraw& dr = pass.draws[j];
    if (C8ReplayOwned(pass.rs_events, st.next_event, st.replay, dr, j)) {
        C8GB().verify_owned_moved.fetch_add(1, std::memory_order_relaxed);
    }
    G::DrawDesc& dd = dr.desc;
    if (!dr.reread_pre && C8RereadMaterialCb(dr)) { // (normally done before the reference draw: C8GbufPreDraw)
        C8GB().material_cb_reread.fetch_add(1, std::memory_order_relaxed);
    }
    Core::C8::DrawRecord& rec = st.recs[j];
    rec = Core::C8::DrawRecord{};
    bool ok = G::DescribeNative(dd, rec);
    G::NativeWhy w{};
    if (!ok && C8GbufCan(dd, w, 0)) {
        rec = Core::C8::DrawRecord{};
        ok = G::DescribeNative(dd, rec);
    }
    if (ok && st.ref != nullptr && st.issued != nullptr && !st.issued->empty() && st.issued->back().first == dr.step && st.issued->back().second != 0 &&
        !st.ref->draws.empty()) {
        u32 moved = 0, differs = 0;
        C8CbSample sample;
        C8AdoptEngineRanges(dd, rec, st.ref->draws.back(), st.ref_ctx, moved, differs, dr.material, dr.step, &sample);
        C8GbufState& c = C8GB();
        c.verify_engine_bytes_moved.fetch_add(moved, std::memory_order_relaxed);
        c.verify_engine_identity_differs.fetch_add(differs, std::memory_order_relaxed);
        if (sample.set) {
            const auto ring_index = [&](u64 object) -> int {
                for (int k = 0; k < 3; ++k) {
                    if (object != 0 && sample.buffers[k] == object) {
                        return k;
                    }
                }
                return -1;
            };
            std::scoped_lock lock{c.oc_mutex};
            if (c.cb_samples.size() < 16) {
                c.cb_samples.push_back({{"chunk", st.chunk}, {"step", sample.step}, {"batch", Hex64(dr.batch)}, {"record", Hex64(dr.record)},
                                        {"stage", sample.stage}, {"slot", sample.slot}, {"cand", Hex64(sample.cand)}, {"cand_id", Hex64(sample.cand_id)},
                                        {"ref", Hex64(sample.ref)}, {"ref_id", Hex64(sample.ref_id)}, {"material", Hex64(sample.material)},
                                        {"index_word_now", Hex64(sample.index_word)},
                                        {"buffers_now", {Hex64(sample.buffers[0]), Hex64(sample.buffers[1]), Hex64(sample.buffers[2])}},
                                        {"cand_buffer_index_now", ring_index(sample.cand)}, {"ref_buffer_index_now", ring_index(sample.ref)},
                                        {"reread_before_reference_draw", dr.reread_pre}, {"reread_swapped", dr.reread_swapped}});
            }
        }
    }
    st.ok[j] = ok ? 1 : 0;
    st.why[j] = w;
    (ok ? C8GB().verify_described : C8GB().verify_describe_refused).fetch_add(1, std::memory_order_relaxed);
}
void C8GbufInterleaveBegin(C8GbufPass& pass, C8GbufDescribed& st, u32 chunk) {
    st.pass = &pass;
    st.chunk = chunk;
    st.next = st.next_event = 0;
    st.replay = pass.stage0;
    if (st.recs.size() < pass.count) {
        st.recs.resize(pass.count);
    }
    st.ok.assign(pass.count, 0);
    st.why.assign(pass.count, Core::Vkb::Graphics::NativeWhy::NotReady);
}
void C8GbufInterleave(void* state, u32 step) {
    C8GbufDescribed& st = *static_cast<C8GbufDescribed*>(state);
    while (st.next < st.pass->count && st.pass->draws[st.next].step <= step) {
        C8GbufDescribeOne(st, st.next++);
    }
}
/// Verify, right before the reference's draw of `step` (its BindMaterial has just read the material's buffer index): the candidate draw of that step reads the
/// material's buffer now, as the pilot does right before its DrawNative. The engine advances the index (three buffers per slot) while the chunk runs; read
/// after the reference draw, the candidate could see the next buffer.
void C8GbufPreDraw(void* state, u32 step) {
    C8GbufDescribed& st = *static_cast<C8GbufDescribed*>(state);
    for (u32 j = st.next; j < st.pass->count && st.pass->draws[j].step <= step; ++j) {
        C8GbufDraw& dr = st.pass->draws[j];
        if (dr.step == step && !dr.reread_pre) {
            dr.reread_pre = true;
            if (C8RereadMaterialCb(dr)) {
                C8GB().material_cb_reread.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
}

/// Verify: pairs by plan step, as C8SpotCompare. A reference draw the worker refused (TakeDrawWorker's only refusal is the fetch gate: no sink record, `issued`
/// value 0) on a step the candidate's build refused at the same gate (`gate_steps`) pairs as "no draw on either side". A gate refusal on one side only stays as
/// it is: a reference draw the candidate does not have (missing), or a reference refusal against a candidate draw (unresolved; E6's refused count differs).
bool C8GbufCompare(C8GbufPass& cand, const C8GbufDescribed& st, const Core::C8::PassRecord& ref, const std::vector<std::pair<u32, u8>>& issued,
                   const Core::C8::PassIdentity& id, bool unresolved_in, std::vector<Core::C8::SideEffect>&& ref_effects,
                   std::vector<Core::C8::SideEffect>&& cand_effects) {
    namespace G = Core::Vkb::Graphics;
    C8GbufState& c = C8GB();
    Core::C8::PassRecord ref_out, cand_out;
    ref_out.id = id;
    cand_out.id = id;
    ref_out.effects = std::move(ref_effects);
    cand_out.effects = std::move(cand_effects);
    const auto put = [](Core::C8::PassRecord& out, const Core::C8::DrawRecord& src) {
        Core::C8::DrawRecord& r = out.draws.emplace_back(src);
        r.epoch = out.id.epoch;
        r.frame = out.id.frame;
        r.view = out.id.view;
        r.pass_index = out.id.pass_index;
        r.ordinal = static_cast<u32>(out.draws.size() - 1);
    };
    thread_local Core::C8::DrawRecord described;
    bool unresolved = unresolved_in, described_all = true;
    size_t i = 0, j = 0, k = 0, g = 0;
    while (i < issued.size() || j < cand.count) {
        if (i < issued.size()) {
            while (g < cand.gate_steps.size() && cand.gate_steps[g] < issued[i].first) {
                ++g;
            }
            if (issued[i].second == 0 && g < cand.gate_steps.size() && cand.gate_steps[g] == issued[i].first) {
                ++i, ++g; // (both sides refused this step at the fetch gate)
                c.verify_gate_paired.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
        }
        const u32 rs = i < issued.size() ? issued[i].first : ~0u;
        const u32 cs = j < cand.count ? cand.draws[j].step : ~0u;
        const bool take_ref = rs != ~0u && rs <= cs;
        const bool take_cand = cs != ~0u && cs <= rs;
        const Core::C8::DrawRecord* r = nullptr;
        bool ref_dropped = false;
        if (take_ref) {
            if (issued[i].second != 0 && k < ref.draws.size()) {
                r = &ref.draws[k];
            }
            ref_dropped = issued[i].second == 0;
            k += issued[i].second != 0 ? 1 : 0;
            ++i;
        }
        bool have_cand = false, placeholder = false;
        const Core::C8::DrawRecord* cr = nullptr;
        if (take_cand) {
            const G::DrawDesc& dd = cand.draws[j].desc;
            have_cand = j < st.ok.size() && st.ok[j] != 0;
            if (have_cand) {
                cr = &st.recs[j];
            } else {
                described_all = false;
                const G::NativeWhy w = j < st.why.size() ? st.why[j] : G::NativeWhy::NotReady;
                if (static_cast<u32>(w) < c.refusals[st.chunk & 3].size()) {
                    c.refusals[st.chunk & 3][static_cast<u32>(w)].fetch_add(1, std::memory_order_relaxed);
                }
                if (w == G::NativeWhy::VariantMissing && !ref_dropped) {
                    described = Core::C8::DrawRecord{};
                    const std::array<u32, 8> words = {dd.kind, dd.count, dd.first, 0u, dd.instances, dd.rtv_count, 0xffffffffu, 0xffffffffu};
                    described.SetState(words.data(), static_cast<u32>(words.size()));
                    described.args = {dd.count, dd.instances, dd.first};
                    placeholder = true;
                    cr = &described;
                    c.verify_variant_missing.fetch_add(1, std::memory_order_relaxed);
                }
            }
            ++j;
        }
        const bool cand_record = have_cand || placeholder;
        if (take_ref && take_cand && r != nullptr && cand_record) {
            put(ref_out, *r);
            put(cand_out, *cr);
        } else if (take_ref && !take_cand && r != nullptr) {
            put(ref_out, *r);
        } else if (take_cand && !take_ref && cand_record) {
            put(cand_out, *cr);
        } else {
            unresolved = true;
            c.verify_unresolved_draws.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (k != ref.draws.size()) {
        unresolved = true;
    }
    ref_out.unresolved = unresolved;
    cand_out.unresolved = unresolved;
    Core::C8::Submit(Core::C8::Side::Reference, std::move(ref_out));
    Core::C8::Submit(Core::C8::Side::Candidate, std::move(cand_out));
    return described_all;
}

/// One side's G-buffer boundary entries (0x5016xxxx: the G-buffer family's own): E1 draws / triangles as the legacy run counts them (fetch-gate refusals
/// included), E6 / E11 skips (refused, rs_fail with the lookup failures, group_fail), E2 stamps (per object of the candidate's list: 1 when it holds the
/// chunk's stamp or a later one)
void C8GbufEffects(s64 draws, s64 triangles, const std::array<u32, 3>& skips, const std::vector<u8>& stamped_ok, std::vector<Core::C8::SideEffect>& out) {
    out.clear();
    const s32 d = static_cast<s32>(draws), t = static_cast<s32>(triangles);
    out.push_back(C8Effect(C8TagDevice | 0x10, &d, 4));
    out.push_back(C8Effect(C8TagDevice | 0x14, &t, 4));
    for (u32 i = 0; i < 3; ++i) {
        out.push_back(C8Effect(0x50160000u | i, &skips[i], 4));
    }
    for (u32 i = 0; i < stamped_ok.size(); ++i) {
        const u32 v = stamped_ok[i];
        out.push_back(C8Effect(C8TagSpecial | 0x2c0000 | i, &v, 4));
    }
}

/// Pilot (worker, the chunk's splice). Refused: nothing issued (the legacy GenerateGBuffer takes the chunk). A Submit failure on an image the backend does not know
/// yet (LastNativeDrop Image) is the captured path's skip: counted, the chunk goes on. Any other failure after the first draw: Failed, the family switched off.
C8PilotResult C8GbufPilot(C8GbufPass& pass, const char*& why, u32& emitted, s64& emitted_triangles) {
    namespace G = Core::Vkb::Graphics;
    emitted = 0;
    emitted_triangles = 0;
    for (u32 i = 0; i < pass.count; ++i) {
        G::NativeWhy w{};
        if (!C8GbufCan(pass.draws[i].desc, w, 1)) {
            why = C8WhyName(w);
            return C8PilotResult::Refused;
        }
    }
    const u64 captured_before = Core::NativeDraw::ThreadCapturedDraws();
    G::PassTally tally;
    for (u32 i = 0; i < pass.count; ++i) {
        G::DrawDesc& dd = pass.draws[i].desc;
        if (C8RereadMaterialCb(pass.draws[i])) {
            C8GB().material_cb_reread.fetch_add(1, std::memory_order_relaxed);
        }
        const G::Site site{.ghidra = dd.kind == 0 ? GBufferIndexedSite : GBufferIndirectSite, .family = static_cast<u8>(Core::C8::Pass::GBuffer)};
        G::DrawResult res = G::DrawNativeEx(dd, site);
        if (res.outcome == G::DrawOutcome::Rejected && res.why == G::NativeWhy::ObjectStale) {
            G::NativeWhy w = res.why;
            if (C8GbufCan(dd, w, 1)) {
                res = G::DrawNativeEx(dd, site);
                C8GB().pilot_retried_draws.fetch_add(res.Issued() ? 1 : 0, std::memory_order_relaxed);
            }
        }
        if (res.outcome == G::DrawOutcome::Rejected && tally.Issued() == 0) {
            why = res.why == G::NativeWhy::Count ? "vkb_refused_at_draw" : C8WhyName(res.why);
            return C8PilotResult::Refused;
        }
        tally.Note(res);
        if (!res.Issued()) {
            break; // (a late rejection: partial_rejected)
        }
        ++emitted; // (a dropped draw counts as the legacy run counts it: t.draws advances for a captured draw the backend skips)
        emitted_triangles += pass.draws[i].triangles;
        if (res.outcome == G::DrawOutcome::Dropped) {
            if (res.Class() == G::DropClass::Tolerated) {
                C8GB().image_skips.fetch_add(1, std::memory_order_relaxed); // (the captured path skips the same draw: c_skip_image; the pass goes on)
                continue;
            }
            break;
        }
    }
    if (const u64 leaked = Core::NativeDraw::ThreadCapturedDraws() - captured_before; leaked != 0) {
        Core::C8::NoteLegacy(Core::C8::Pass::GBuffer, Core::C8::LegacyKind::Recapture, leaked, Core::C8::LegacyScope::NativeInstance);
    }
    return C8PilotFinish(C8GB(), tally);
}

/// Pilot boundary (E2): the snapshot's stamp on each distinct object of the emitted draws (VS, PS, blend, raster, depth-stencil). Guarded.
void C8GbufEnd(const C8GbufPass& pass, u32 emitted) {
    struct A {
        const C8GbufPass* pass;
        u32 emitted;
    } a{&pass, emitted};
    (void)NativeDraw::GuardedCall(
        [](void* p) {
            auto* a = static_cast<A*>(p);
            const C8GbufPass& pass = *a->pass;
            std::vector<u64> objects;
            for (u32 i = 0; i < a->emitted; ++i) {
                const C8GbufDraw& d = pass.draws[i];
                for (const u64 object : {d.vs, d.ps, pass.blend, d.raster, d.depth_stencil}) {
                    if (object != 0 && std::find(objects.begin(), objects.end(), object) == objects.end()) {
                        objects.push_back(object);
                    }
                }
            }
            for (const u64 object : objects) {
                W<u32>(object + 0x2c, pass.stamp);
            }
        },
        &a);
}

/// Outcheck (the chunk the kick selected, task.c8_oc; sampling at the kick): every colour target and the depth stencil view (both aspects). Null: not checked.
/// C8d: an outcheck's diagnostic key: 0x8000 (the G-buffer) | chunk | (chunks in the pass - 1) << 2 | colour targets << 4 | the bit width of its draw count << 8
/// (draws 0, 1, 2-3, 4-7 ...). Six colour targets: a secondary list (+ 0x6d0 / + 0x6e8, rs:1673-1688); five: the main list or another five-target caller.
u32 C8GbufOutcheckKey(u32 chunk, u32 chunks, u32 targets, u32 draws) {
    u32 width = 0;
    for (u32 d = draws; d != 0; d >>= 1) {
        ++width;
    }
    return 0x8000u | (chunk & 3u) | ((std::max<u32>(chunks, 1) - 1) & 3u) << 2 | (targets & 15u) << 4 | (width & 31u) << 8;
}
Core::Vkb::Stream::Outcheck::Check* C8GbufOutcheckBegin(C8GbufPass& pass, const Core::C8::PassIdentity& id, u32 chunks, bool& control) {
    namespace G = Core::Vkb::Graphics;
    namespace O = Core::Vkb::Stream::Outcheck;
    C8GbufState& c = C8GB();
    const C8OutcheckConfig& cfg = C8OC();
    if (pass.count == 0) {
        O::Skip("no_native_draws");
        return nullptr;
    }
    for (u32 i = 0; i < pass.count; ++i) {
        G::NativeWhy w{};
        if (!C8GbufCan(pass.draws[i].desc, w, 2)) {
            O::Skip(C8WhyName(w));
            return nullptr;
        }
    }
    for (u32 i = 0; i < pass.count; ++i) {
        if (const int h = G::HandOverDraw(pass.draws[i].desc); h != 0) { // C8m: a hand-over draw (the motion pass's sky ...) is not redrawn: its job's hand-over would run twice
            c.oc_handover_skipped.fetch_add(1, std::memory_order_relaxed);
            O::Skip(h > 0 ? "hand_over_draw" : "hand_over_unknown");
            return nullptr;
        }
    }
    std::array<O::Target, 9> targets{};
    u32 n = 0;
    const auto add = [&](const G::ObjectRef& r, bool depth) {
        if (r.object == 0) {
            return;
        }
        const u64 view_id = r.id != 0 ? r.id : R<u64>(r.object + 0x10);
        for (u32 i = 0; i < n; ++i) {
            if (targets[i].view_id == view_id) {
                return;
            }
        }
        targets[n++] = {.view_id = view_id, .depth = depth};
    };
    const G::DrawDesc& d0 = pass.draws[0].desc; // (every draw of the chunk has the pass's targets)
    for (u32 i = 0; i < d0.rtv_count && i < 7; ++i) {
        add(d0.rtv[i], false);
    }
    add(d0.dsv, true);
    const u64 k = c.oc_sampled.fetch_add(1, std::memory_order_relaxed);
    control = cfg.control && (cfg.every_control || k % 4 == 3);
    // the check's diagnostic key (Meta.view; the stream's report keeps its results by it: C8GbufOutcheckKey)
    const u32 key = C8GbufOutcheckKey(id.pass_index, chunks, d0.rtv_count, pass.count);
    {
        std::scoped_lock lock{c.oc_mutex};
        auto& e = c.oc_by_key[key];
        ++e.first;
        e.second += pass.count;
    }
    const O::Meta meta{.frame = Core::DebugServer::PresentCount(), .view = key | (cfg.aa ? C8OutcheckAAView : 0), .seq = id.frame, .control = control};
    const char* why = nullptr;
    return O::Begin(std::span<const O::Target>{targets.data(), n}, meta, why);
}

/// Outcheck, after the reference: R, S0 back, the native draws (an Image drop skipped as in the pilot), N. Controls as C8OutcheckNative.
void C8GbufOutcheckNative(C8GbufPass& pass, Core::Vkb::Stream::Outcheck::Check* check, bool control, u64 seq) {
    namespace G = Core::Vkb::Graphics;
    namespace O = Core::Vkb::Stream::Outcheck;
    O::Reference(check);
    C8OcNoter noter{"gbuffer", seq};
    const char kind = C8OC().control_kind;
    std::vector<u8>* flip = nullptr;
    for (u32 i = 0; i < pass.count && control && kind == '1'; ++i) {
        if (!pass.draws[i].desc.constants.empty()) {
            flip = &pass.draws[i].desc.constants;
            break;
        }
    }
    const u32 skip_from = control && kind == '2' ? 0u : control && kind == '3' ? pass.count / 2 : ~0u;
    const u32 skip_to = control && kind == '2' ? pass.count : control && kind == '3' ? pass.count / 2 + 1 : 0u;
    if (flip != nullptr) {
        (*flip)[0] ^= 0x01;
    }
    u32 emitted = 0;
    bool failed = false;
    for (u32 i = 0; i < pass.count; ++i) {
        if (i >= skip_from && i < skip_to) {
            continue;
        }
        // the material's buffer as the reference bound it (read at its bind: C8GbufPreDraw); read again only for a draw verify did not reach. (Before C8d's
        // A/A work the redraw read it again here, after the whole reference: the index could have moved on to the next frame's buffer.)
        noter.Note(i, pass.draws[i], t_c8_gdescribed.ok.size() > i && t_c8_gdescribed.ok[i] != 0 ? &t_c8_gdescribed.recs[i] : nullptr);
        if (!pass.draws[i].reread_pre && C8RereadMaterialCb(pass.draws[i])) {
            C8GB().material_cb_reread.fetch_add(1, std::memory_order_relaxed);
        }
        const G::DrawDesc& dd = pass.draws[i].desc;
        const G::Site site{.ghidra = dd.kind == 0 ? GBufferIndexedSite : GBufferIndirectSite, .family = static_cast<u8>(Core::C8::Pass::GBuffer)};
        if (!G::DrawNative(dd, site)) {
            failed = true;
            break;
        }
        ++emitted;
        if (G::LastNativeDrop() == G::NativeDrop::Other) { // (an Image drop: the reference skipped the same draw)
            failed = true;
            break;
        }
    }
    if (flip != nullptr) {
        (*flip)[0] ^= 0x01;
    }
    C8GB().oc_native_draws.fetch_add(emitted, std::memory_order_relaxed);
    if (failed) {
        C8GB().oc_aborted.fetch_add(1, std::memory_order_relaxed);
        noter.Done();
        O::Abort(check, emitted == 0 && skip_from != 0 ? "native_refused_at_draw" : "native_failed");
        return;
    }
    C8GB().oc_native_passes.fetch_add(1, std::memory_order_relaxed);
    noter.Done();
    O::Finish(check);
}

nlohmann::json C8GbufReport() {
    C8GbufState& c = C8GB();
    const auto v = [](const std::atomic<u64>& a) { return a.load(std::memory_order_relaxed); };
    nlohmann::json kinds = nlohmann::json::object();
    for (u32 k = 0; k < c.kind_views.size(); ++k) {
        if (v(c.kind_views[k]) != 0) {
            kinds[std::to_string(k)] = {{"chunk", k & 3}, {"colour_targets", 4 + (k >> 2)}, {"views", v(c.kind_views[k])}, {"native_views", v(c.kind_native[k])}};
        }
    }
    nlohmann::json chunks = nlohmann::json::object();
    for (u32 i = 0; i < 4; ++i) {
        nlohmann::json r = nlohmann::json::object();
        for (u32 w = 0; w < c.refusals[i].size(); ++w) {
            if (v(c.refusals[i][w]) != 0) {
                r[C8WhyName(static_cast<Core::Vkb::Graphics::NativeWhy>(w))] = v(c.refusals[i][w]);
            }
        }
        chunks[std::to_string(i)] = {{"described_kind0", v(c.chunk_kind0[i])}, {"described_kind2", v(c.chunk_kind2[i])}, {"with_vertex_input", v(c.chunk_layout[i])},
                                     {"fetch_gate_refused", v(c.chunk_gate[i])}, {"verify_refusals", r}};
    }
    nlohmann::json stale = nlohmann::json::object();
    {
        static constexpr const char* scopes[] = {"verify", "pilot", "outcheck"};
        static constexpr const char* classes[] = {"shaders", "targets", "index_args_vertex", "srv", "sampler", "cb"};
        for (u32 sc = 0; sc < 3; ++sc) {
            nlohmann::json r = nlohmann::json::object(), x = nlohmann::json::object();
            for (u32 i = 0; i < 6; ++i) {
                r[classes[i]] = v(c.stale_refreshed[sc][i]);
                x[classes[i]] = v(c.stale_replaced[sc][i]);
            }
            stale[scopes[sc]] = {{"refreshed_same_object", r}, {"replaced_object", x}};
        }
    }
    return {{"disabled_by_submit_failure", c.disabled.load(std::memory_order_relaxed)},
            {"chunks_built", v(c.built)},
            {"draws_built", v(c.built_draws)},
            {"build_faults", v(c.build_faults)},
            {"pilot_chunks_native", v(c.native_passes)},
            {"pilot_draws_native", v(c.native_draws)},
            {"pilot_submit_failed", v(c.submit_failed)},
            {"pilot_tally", {{"partial_passes", v(c.partial_passes)}, {"partial_rejected", v(c.partial_rejected)}, {"dropped_tolerated", v(c.dropped_tolerated)},
                             {"dropped_injected", v(c.dropped_injected)}}},
            {"pilot_image_skips", v(c.image_skips)},
            {"pilot_refused_whole_chunk", v(c.refused_pilot)},
            {"pilot_retried_draws", v(c.pilot_retried_draws)},
            {"stale_refs", stale},
            {"verify", {{"reference_draws_issued", v(c.ref_issued)}, {"reference_draws_captured", v(c.ref_captured)}, {"reference_fetch_gate_refused", v(c.ref_gate_refused)},
                        {"fetch_gate_paired", v(c.verify_gate_paired)}, {"candidate_draws_described", v(c.verify_described)}, {"candidate_draws_refused", v(c.verify_describe_refused)},
                        {"candidate_variant_missing_as_mismatch", v(c.verify_variant_missing)}, {"draws_unresolved", v(c.verify_unresolved_draws)},
                        {"arena_short_unresolved", v(c.verify_arena_short)}, {"reference_faults", v(c.verify_generate_faults)},
                        {"owned_bytes_moved_since_build", v(c.verify_owned_moved)}, {"engine_cb_bytes_moved_between_reads", v(c.verify_engine_bytes_moved)},
                        {"engine_cb_object_differs", v(c.verify_engine_identity_differs)}}},
            {"material_cb_reread", v(c.material_cb_reread)},
            {"cb_identity_samples", [&] {
                 std::scoped_lock lock{c.oc_mutex};
                 return nlohmann::json(c.cb_samples);
             }()},
            {"views_by_kind", kinds},
            {"by_chunk", chunks},
            {"census_tagged_chunks", v(c.census_tagged_chunks)},
            {"outcheck", {{"passes_seen", v(c.oc_seen)}, {"sampled", v(c.oc_sampled)}, {"native_passes", v(c.oc_native_passes)}, {"native_draws", v(c.oc_native_draws)},
                          {"aborted", v(c.oc_aborted)}, {"hand_over_skipped", v(c.oc_handover_skipped)}, {"by_key", [&] {
                              nlohmann::json j = nlohmann::json::object();
                              std::scoped_lock lock{c.oc_mutex};
                              for (const auto& [key, e] : c.oc_by_key) {
                                  const u32 w = (key >> 8) & 31u;
                                  j[std::to_string(key)] = {{"chunk", key & 3u}, {"chunks", ((key >> 2) & 3u) + 1}, {"colour_targets", (key >> 4) & 15u},
                                                            {"draws_from", w == 0 ? 0u : 1u << (w - 1)}, {"draws_to", w == 0 ? 0u : (1u << w) - 1},
                                                            {"checks", e.first}, {"native_draws", e.second}};
                              }
                              return j;
                          }()}}}};
}

// ------------------------------------------------------------------------------------------------------------------------------- C8e: the render thread's Z views
// C8e (TLG_C8_PASSES=zpass with TLG_C8_MODE=verify|outcheck|pilot; default off): the depth loop's views the render thread generates itself (HandlePass, not
// handed to a P1 worker): view 0 and the cascades 5 / 6 / 7. Identity {ZPass, seq, view type, 0}; coverage kind = the view type.
// The context these views leave flows into the legacy passes after them, so their state setup stays Generate's own, live and unchanged (the prologue, the
// batch words, the instance group and resource set binds, the materials, the shader pair and its reference counts, the raster state, the variant stores,
// the device counters, the epilogue): the end state is the legacy one by construction. Only the draws change hands: IssueDraw calls the family's hook
// (Target::c8_z_fn) with the context exactly as the legacy draw would read it.
//   description  C8ZDesc: one DrawDesc from a context image at the draw: the slot words (the G-buffer's C8EmitSlots; every constant buffer the engine's,
//                bound as the context names it at that moment: the material's, the resource set's and the instance group's included), the fixed state
//                (FixedStateFrom of the context's words, as the spot producer), the shader pair, the index view, the targets.
//   decision     before the live run: Generate dry over a copy of the context (the resource set as the native leaf binds it, texture lookups by the worker
//                rule: no engine call), each draw described from the copy; pilot: then CanDrawNative on each. Any refusal: the whole view stays legacy
//                (fallback by reason), before anything was done.
//   pilot        once per view the targets' flags and stamp (TargetSideEffects: idempotent, as A7's begin); the live Generate; at each draw its
//                description from the live context, DrawNative, then what the legacy draw path leaves in the context (DrawContextEffects: the instance
//                word, the first-vertex word and shadows, the draw counters + 0x30 / + 0x38, the last-use stamps). A draw the backend refuses at the
//                draw goes the legacy way, and so does every later draw of the view (before the first native draw: the whole view's fallback; after it a
//                legacy tail, counted on the leak gate). A Submit failure other than an image the backend does not know yet (LastNativeDrop Image: the
//                captured path skips that draw too) switches the family off; the rest of the view is legacy.
//   verify       the live Generate with the legacy draws and the reference sink. At each draw, before it: the candidate's description from the live
//                context (the material constant buffer as BindMaterial just bound it), and the candidate's draw path over a copy of the context
//                (DrawContextEffects, stamps noted). After it: DescribeNative (the reference may have made the variant), the reference's record when the
//                sink took one, and the boundary: the copy against the live context (bytes 0 .. 0x13100) and the stamps the candidate would write
//                against the objects' stamps now. Paired by step: one candidate per issued draw.
//   outcheck     a sampled verify instance: the depth stencil view (and any colour target) saved before the reference; after it R, the targets back, the
//                candidate's descriptions drawn, N. The constant buffers the pass renames per step (the resource set's, the instance groups') are frozen
//                into owned bytes at the draw (verify compares the engine-bound form).
// Declined (the legacy Generate runs the view; fallback reasons): family_disabled, live_off, special_entry (a batch with the vertex modifier entry: the engine
// binds it with its special stage, the backend draws vertex plus pixel pipelines only), empty_view, visibility_fault, decision_fault, lookup_pending (a
// texture the engine has not made yet: the legacy run makes it), the description's refusals (special_stage, input_layout, base_vertex, fixed_state_null), and
// in pilot CanDrawNative's (vkb_*). Not under the family: generator_view_off (the generator does not take the view: the engine's loop) and
// generator_declined (the plan was declined: the engine's loop, and learning).
// Not compared: the targets' flags and stamps (idempotent; A7's rule), the shader reference counts and the device counters (Generate's own code on both
// sides), the engine leaf calls (adapters: resource_set FUN_01c92f30, group_bind FUN_01ee4e50; the native leaves count frame_ring).

constexpr u32 C8ZCtxBytes = 0x13100; // (the context words the backend reads end at + 0x130e8)

bool C8ZView(u32 view) {
    return view == 0 || view == 5 || view == 6 || view == 7;
}

struct C8ZDraw {
    Core::Vkb::Graphics::DrawDesc desc;
    u32 step{};
    bool built{false};
};
struct C8ZFixed {
    std::array<u64, 6> in{}; // raster, pixel shader, blend, depth stencil, depth stencil view, topology
    const VkbVulkan::FixedState* fixed{};
    std::array<u64, 24> key{};
};
struct C8ZState;
/// One run of the family over a view (thread-local, capacities reused): the dry decision (role 0), the pilot (1) or the verify reference (2)
/// C8g: the forward family (Pass::Forward) runs the same hook over GenerateForward: `family`, `stats` (null: the Z family's), `vertex_input` (the forward
/// draws' input layout and base vertex are described; the Z views refuse them) and the outcheck redraw's sites are set by its driver; Reset keeps them.
struct C8ZRun {
    u32 role{0};
    Core::C8::Pass family{Core::C8::Pass::ZPass};
    C8ZState* stats{nullptr};
    bool vertex_input{false};
    bool per_draw_legacy{false}; // C8g pilot: a draw the backend refuses after the first native one goes legacy alone (the later draws stay native)
    u64 oc_site_indexed{0x01c76433}, oc_site_indirect{0x01c7640f};
    u32 view{0};
    std::vector<C8ZDraw> draws; // decision and verify: one per draw, in order; pilot: [0] only
    u32 count{0};
    std::vector<C8ZFixed> fixed;
    const char* why{nullptr};
    // pilot
    bool native_off{false}, failed{false};
    u32 emitted{0}, legacy{0}, image_skips{0};
    const char* drop_name{nullptr};
    // verify
    Core::C8::PassRecord* ref{nullptr};
    Core::C8::PassRecord ref_out, cand_out;
    size_t records_before{0};
    std::vector<u8> scratch;
    std::vector<u64> stamped;
    bool described_all{true}, unresolved{false};
    u32 captured{0}, boundary_differs{0}, stamp_differs{0};
    bool freeze{false};
    std::vector<u64> renamed;
    u32 frozen{0};
    void Reset(u32 r, u32 v) {
        role = r, view = v, count = 0, why = nullptr;
        fixed.clear();
        native_off = failed = false;
        emitted = legacy = image_skips = 0;
        drop_name = nullptr;
        ref = nullptr;
        ref_out = {}, cand_out = {};
        records_before = 0;
        stamped.clear();
        described_all = true, unresolved = false;
        captured = boundary_differs = stamp_differs = 0;
        freeze = false;
        renamed.clear();
        frozen = 0;
    }
};
thread_local C8ZRun t_c8_z_dry, t_c8_z_live;

/// C8 native leaves, verify: one leaf comparison into the instance's records (see C8LeafVerifyRs): the reference carries the difference code, the candidate 0
void C8LeafNote(Target& t, u32 leaf, u32 code) {
    if (t.c8_z == nullptr) {
        return;
    }
    C8ZRun& run = *static_cast<C8ZRun*>(t.c8_z);
    if (run.role != 2) {
        return;
    }
    const u32 tag = C8TagSpecial | 0x3c0000u | ((leaf & 0xfu) << 12) | (t.c8_leaf_seq++ & 0xfffu);
    const u32 cand = 0;
    run.cand_out.effects.push_back(C8Effect(tag, &cand, 4));
    run.ref_out.effects.push_back(C8Effect(tag, &code, 4));
}
/// C8 native leaves: the lookup mode of a live run (pilot: native answers; verify: compared) for its scope
struct C8LookupScope {
    bool was_native, was_verify;
    C8LookupScope(bool native, bool verify) : was_native(t_c8_native_lookup), was_verify(t_c8_lookup_verify) {
        t_c8_native_lookup = native;
        t_c8_lookup_verify = verify;
        t_c8_lookup_native = 0;
        t_c8_lookup_engine = 0;
    }
    ~C8LookupScope() {
        t_c8_native_lookup = was_native;
        t_c8_lookup_verify = was_verify;
    }
};

struct C8ZState {
    std::atomic<u64> seq{0};
    std::atomic<bool> disabled{false};
    std::array<std::atomic<u64>, 16> view_attempts{}, view_native{}, view_draws{}, view_native_draws{};
    std::atomic<u64> decision_runs{0}, decision_faults{0}, decision_lookup_pending{0}, decision_steps_differ{0};
    std::array<std::array<std::atomic<u64>, static_cast<size_t>(Core::Vkb::Graphics::NativeWhy::Count)>, 16> refusals{}; // decision CanDrawNative refusals, by view
    std::atomic<u64> native_passes{0}, native_draws{0}, image_skips{0}, submit_failed{0}, refused_at_draw{0}, tail_passes{0}, tail_draws{0};
    std::atomic<u64> ref_issued{0}, ref_captured{0}, verify_described{0}, verify_describe_refused{0}, verify_variant_missing{0}, verify_unresolved_draws{0};
    std::atomic<u64> verify_not_built{0}, boundary_draws{0}, boundary_differs{0}, stamp_differs{0};
    std::atomic<u64> adapter_engine_rs{0}, adapter_engine_group{0}, native_rs{0}, native_group{0};
    std::atomic<u64> adapter_engine_lookup{0}, native_lookup{0}, native_prologue{0}; // (C8 native leaves, pilot)
    std::atomic<u64> oc_seen{0}, oc_sampled{0}, oc_native_passes{0}, oc_native_draws{0}, oc_aborted{0}, oc_frozen_cbs{0};
    std::mutex mutex;
    std::map<u32, u64> diff_offsets;     // the first differing context offset of a boundary difference -> draws (at most 64 offsets)
    std::map<std::string, u64> drops;    // pilot: Submit failures by LastNativeDropName
    // verify: why DescribeNative refused a built candidate draw (CanDrawNative's answer after it; "describe_only": CanDrawNative accepts it), by view, and
    // how many of those the reference sink did not get either (the legacy draw was not captured: dropped or not taken by the backend); the first samples
    std::array<std::array<std::atomic<u64>, static_cast<size_t>(Core::Vkb::Graphics::NativeWhy::Count) + 1>, 16> describe_refusals{};
    std::array<std::atomic<u64>, 16> describe_refused_uncaptured{};
    std::vector<nlohmann::json> describe_samples; // (mutex) at most 8
    // C8m: ObjectStale references refreshed by id (the same object, its pointer generation taken again) or replaced (the draw stays refused), by scope
    // (0 verify describe, 1 pilot, 2 outcheck) and C8SpotRefresh's class; the retries that then succeeded
    std::array<std::array<std::atomic<u64>, 6>, 3> stale_refreshed{}, stale_replaced{};
    std::array<std::atomic<u64>, 3> stale_retry_ok{};
    // C8m fix (reg8): verify draws described after a refresh by id whose candidate bindings differed from the reference only by the pointer generation the
    // refresh made current (same slot, kind, id, offset, size): the candidate takes the reference's generation (bindings, draws). Only with a refresh event.
    std::atomic<u64> verify_refreshed_gen_equal{0}, verify_refreshed_gen_equal_draws{0};
    // C8m: outcheck draws left out because they hand work to the AA / frame generation / HDR output from their job (a redraw would run the hand-over twice),
    // or because that is not known yet (no variant)
    std::atomic<u64> oc_handover_skipped{0}, oc_handover_unknown{0};
};
/// C8m: a description refused as ObjectStale: its references refreshed by id (C8SpotRefresh, counted in `z` by `scope`). True: something was refreshed (the
/// caller tries once more); false: nothing to refresh (an object was replaced: the draw stays refused).
bool C8ZRefreshStale(C8ZState& z, Core::Vkb::Graphics::DrawDesc& dd, u32 scope) {
    std::array<u32, 6> refreshed{}, replaced{};
    const bool any = C8SpotRefresh(dd, refreshed, replaced);
    for (u32 i = 0; i < 6; ++i) {
        z.stale_refreshed[scope][i].fetch_add(refreshed[i], std::memory_order_relaxed);
        z.stale_replaced[scope][i].fetch_add(replaced[i], std::memory_order_relaxed);
    }
    return any;
}
C8ZState& C8Z() {
    static C8ZState state;
    return state;
}

/// One draw of a Z view as an explicit description, from the context image at `c` (the live context or a copy) at the draw. Reads engine objects (the dry
/// decision's caller guards). Null: described; else the reason it cannot be.
const char* C8ZDesc(u64 c, u32 kind, u64 count, u64 first, u64 a3, C8ZRun& run, Core::Vkb::Graphics::DrawDesc& dd) {
    namespace G = Core::Vkb::Graphics;
    if (R<u64>(c + 0x4680) != 0 || R<u64>(c + 0x4688) != 0 || R<u32>(c + 0x130c8) == 0x200) {
        return "special_stage"; // (the backend draws vertex plus pixel pipelines only)
    }
    const u64 vs = R<u64>(c + 0x4698), ps = R<u64>(c + 0x4690);
    if (vs == 0 || R<u64>(vs + 0x420) != 0) {
        return "special_stage"; // (a vertex shader variant: the backend's special path)
    }
    if (!run.vertex_input && R<u64>(c + 0x68) != 0) {
        return "input_layout"; // (Generate's prologue clears it: a Z view draws without vertex input)
    }
    if (!run.vertex_input && a3 != 0) {
        return "base_vertex";
    }
    const u64 layout = run.vertex_input ? R<u64>(c + 0x68) : 0;
    const u64 fetch = layout != 0 ? Core::NativeDraw::FetchObjectFor(layout, vs) : 0;
    if (layout != 0 && fetch == 0) {
        return "fetch_missing"; // (C8g: the captured path's fetch gate: the engine makes the fetch shader at that draw; the legacy draw takes it)
    }
    const u64 raster = R<u64>(c + 0x46c8), blend = R<u64>(c + 0x46f0), depth_stencil = R<u64>(c + 0x46e0), dsv = R<u64>(c + 0x44d0);
    const u32 topology = R<u32>(c + 0x4480);
    const std::array<u64, 6> in = {raster, ps, blend, depth_stencil, dsv, topology};
    const C8ZFixed* fixed = nullptr;
    for (const C8ZFixed& f : run.fixed) {
        if (f.in == in) {
            fixed = &f;
            break;
        }
    }
    if (fixed == nullptr) {
        // the fixed inputs as the spot producer reads them (the target-7 flag, the stencil reference, the blend factors and the viewport: the pass writes none of them)
        Core::NativeDraw::FixedInputs fi;
        fi.blend = blend, fi.raster = raster, fi.depth_stencil = depth_stencil;
        fi.dsv = dsv, fi.ps = ps;
        fi.topology = topology;
        fi.target7 = R<u64>(c + 0x130e0) != 0;
        fi.stencil_ref = R<u8>(c + 0x46e8);
        for (u32 i = 0; i < 4; ++i) {
            fi.blend_factor[i] = R<u32>(c + 0x46f8 + i * 4);
        }
        for (u32 i = 0; i < 6; ++i) {
            fi.viewport[i] = R<u32>(c + 0x44ec + i * 4);
        }
        C8ZFixed f{.in = in};
        f.fixed = Core::NativeDraw::FixedStateFrom(fi, &f.key);
        if (f.fixed == nullptr) {
            return "fixed_state_null";
        }
        run.fixed.push_back(f);
        fixed = &run.fixed.back();
    }
    dd.Clear();
    if (kind == 0) {
        dd.kind = 0;
        dd.count = static_cast<u32>(count);
        dd.first = static_cast<u32>(first);
        dd.base_vertex = static_cast<s32>(static_cast<u32>(a3)); // (0 for the Z views: refused above otherwise)
        dd.instances = 1; // (the captured draw sets the instance word to 1 first: R5)
    } else if (kind == 3) { // C8j: an auto draw (DrawVertices: count, first), no index
        dd.kind = 1;
        dd.count = static_cast<u32>(count);
        dd.first = static_cast<u32>(first);
        dd.instances = 1;
    } else {
        dd.kind = 2;
        dd.args = C8Ref(count);
        dd.args_offset = static_cast<u32>(first);
        dd.instances = R<u32>(c + 0x4724); // (Submit reads it into the job; the canonical record ignores it)
    }
    if (kind != 3) {
        dd.index = {.view = C8Ref(R<u64>(c + 0x58)), .format = R<u32>(c + 0x60), .type = R<u32>(c + 0x64)};
    }
    dd.vs = C8Ref(vs);
    dd.ps = C8Ref(ps);
    dd.fetch = fetch, dd.input_layout = layout, dd.vertex_count = 0;
    if (layout != 0) { // C8g: the vertex buffer slots the input layout reads (0x70 / 0x78, strides 0x170 / 0x174, offsets 0x1f0 / 0x1f4), as the G-buffer's
        for (u32 slot = 0; slot < 2; ++slot) {
            if (const u64 buffer = R<u64>(c + 0x70 + slot * 8); buffer != 0) {
                dd.vertex[dd.vertex_count++] = {.slot = static_cast<u8>(slot), .buffer = C8Ref(buffer), .stride = R<u32>(c + 0x170 + slot * 4),
                                                .offset = R<u32>(c + 0x1f0 + slot * 4)};
            }
        }
    }
    dd.fixed = fixed->fixed;
    dd.fixed_key = fixed->key;
    dd.rtv_count = std::min<u32>(R<u32>(c + 0x4484), 7);
    for (u32 i = 0; i < 7; ++i) {
        dd.rtv[i] = i < dd.rtv_count ? C8Ref(R<u64>(c + 0x4488 + i * 8)) : G::ObjectRef{};
    }
    dd.rtv[7] = C8Ref(R<u64>(c + 0x130e0));
    dd.dsv = C8Ref(dsv);
    thread_local std::array<u8, 0xd80> words;
    std::memcpy(words.data(), reinterpret_cast<const void*>(c), words.size());
    std::array<u64, 32> sampler{};
    for (u32 s = 0; s < 2; ++s) {
        for (u32 i = 0; i < 16; ++i) {
            sampler[s * 16 + i] = R<u64>(c + 0x1d80 + s * 0x80 + i * 8);
        }
    }
    C8EmitSlots(words, sampler, false, 0, false, 0, 0, [](u64 object) { return C8Ref(object); }, dd, vs, ps);
    return nullptr;
}

/// Outcheck: the constant buffers this view renames per step (named in `run.renamed`) as owned bytes, read where the engine bound them now (the draw's moment)
void C8ZFreeze(C8ZRun& run, Core::Vkb::Graphics::DrawDesc& dd) {
    namespace G = Core::Vkb::Graphics;
    for (G::SlotBinding& b : dd.slots) {
        if (b.kind != 3 || b.cb.kind != G::ConstRange::Kind::Engine ||
            std::find(run.renamed.begin(), run.renamed.end(), b.cb.buffer.object) == run.renamed.end()) {
            continue;
        }
        const u64 o = b.cb.buffer.object;
        const u32 size = R<u32>(o + 0x180);
        const u64 address = u64{R<u32>(o + 0x60)} | (u64{R<u32>(o + 0x64) & 0xfffu} << 32);
        if (size == 0 || size > 0x10000 || address == 0) {
            continue;
        }
        const u32 at = (static_cast<u32>(dd.constants.size()) + 255u) & ~255u;
        dd.constants.resize(at + size);
        std::memcpy(dd.constants.data() + at, reinterpret_cast<const void*>(address), size);
        b.cb = G::ConstRange{.kind = G::ConstRange::Kind::Owned, .offset = at, .size = size};
        ++run.frozen;
    }
}

/// Target::c8_z_fn: the family's part of IssueDraw (see the section's head)
bool C8ZHook(void* state, Target& t, u32 phase, u32 kind, u64 count, u64 first, u64 a3) {
    namespace G = Core::Vkb::Graphics;
    namespace CC = Core::C8;
    C8ZRun& run = *static_cast<C8ZRun*>(state);
    const u64 c = reinterpret_cast<u64>(t.base);
    const u32 effect_kind = kind == 0 ? 0u : kind == 3 ? 1u : 2u; // (the captured path's kinds: 0 indexed, 1 auto (C8j: hook kind 3), 2 indirect)
    if (run.role == 0) {
        // the dry decision: describe only (CanDrawNative runs after the guarded run)
        if (phase == 0 && run.why == nullptr) {
            if (run.count == run.draws.size()) {
                run.draws.emplace_back();
            }
            C8ZDraw& d = run.draws[run.count];
            run.why = C8ZDesc(c, kind, count, first, a3, run, d.desc);
            d.step = t.c8_step;
            d.built = run.why == nullptr;
            run.count += d.built ? 1 : 0;
        }
        return true; // (no mark, nothing issued)
    }
    if (run.role == 1) {
        if (phase != 0) {
            return false;
        }
        if (run.native_off) {
            ++run.legacy;
            return false; // (the legacy draw)
        }
        if (run.draws.empty()) {
            run.draws.emplace_back();
        }
        G::DrawDesc& dd = run.draws[0].desc;
        const char* why = C8ZDesc(c, kind, count, first, a3, run, dd);
        bool drawn = false;
        if (why == nullptr) {
            const G::Site site{.ghidra = kind == 0 ? t.indexed_site : t.indirect_site, .family = static_cast<u8>(run.family)};
            drawn = G::DrawNative(dd, site);
            if (!drawn) {
                G::NativeWhy w{};
                why = G::CanDrawNative(dd, &w) ? "vkb_refused_at_draw" : C8WhyName(w);
                C8ZState& zs = run.stats != nullptr ? *run.stats : C8Z();
                if (w == G::NativeWhy::ObjectStale && C8ZRefreshStale(zs, dd, 1)) { // (C8m: refreshed by id, tried once more)
                    drawn = G::DrawNative(dd, site);
                    zs.stale_retry_ok[1].fetch_add(drawn ? 1 : 0, std::memory_order_relaxed);
                }
            }
        }
        if (!drawn) {
            run.native_off = run.emitted == 0 || !run.per_draw_legacy;
            run.why = run.why != nullptr ? run.why : why;
            ++run.legacy;
            return false; // (this draw and the rest of the view the legacy way; C8g per_draw_legacy after a native draw: this draw only, its legacy
                          // draw makes the variant the backend lacked)
        }
        ++run.emitted;
        if (const G::NativeDrop drop = G::LastNativeDrop(); drop == G::NativeDrop::Image) {
            ++run.image_skips; // (the captured path skips the same draw: c_skip_image)
        } else if (drop != G::NativeDrop::None) {
            run.failed = true;
            run.native_off = true;
            run.drop_name = G::LastNativeDropName();
        }
        NativeDraw::DrawContextEffects(c, effect_kind, count, first, a3, true); // (what the legacy draw path leaves: ExecSideEffects)
        return true;
    }
    // verify
    if (phase == 0) {
        if (run.count == run.draws.size()) {
            run.draws.emplace_back();
        }
        C8ZDraw& d = run.draws[run.count];
        d.step = t.c8_step;
        const char* why = C8ZDesc(c, kind, count, first, a3, run, d.desc);
        d.built = why == nullptr;
        std::memcpy(run.scratch.data(), t.base, C8ZCtxBytes);
        run.stamped.clear();
        NativeDraw::DrawContextEffects(reinterpret_cast<u64>(run.scratch.data()), effect_kind, count, first, a3, false, &run.stamped);
        run.records_before = run.ref->draws.size();
        return false; // (the reference draws)
    }
    C8ZState& z = run.stats != nullptr ? *run.stats : C8Z();
    C8ZDraw& d = run.draws[run.count];
    const u32 i = run.count++;
    const bool captured = run.ref->draws.size() != run.records_before;
    run.captured += captured ? 1 : 0;
    const auto put = [](CC::PassRecord& out, const CC::DrawRecord& src) {
        CC::DrawRecord& r = out.draws.emplace_back(src);
        r.epoch = out.id.epoch;
        r.frame = out.id.frame;
        r.view = out.id.view;
        r.pass_index = out.id.pass_index;
        r.ordinal = static_cast<u32>(out.draws.size() - 1);
    };
    thread_local CC::DrawRecord described;
    bool have = false, placeholder = false, refreshed = false;
    if (!d.built) {
        run.described_all = false;
        z.verify_not_built.fetch_add(1, std::memory_order_relaxed);
    } else {
        described = CC::DrawRecord{};
        have = G::DescribeNative(d.desc, described);
        if (!have) { // C8m: a stale reference refreshed by id, described once more
            G::NativeWhy w{};
            if (!G::CanDrawNative(d.desc, &w) && w == G::NativeWhy::ObjectStale && C8ZRefreshStale(z, d.desc, 0)) {
                described = CC::DrawRecord{};
                have = G::DescribeNative(d.desc, described);
                refreshed = have;
                z.stale_retry_ok[0].fetch_add(have ? 1 : 0, std::memory_order_relaxed);
            }
        }
        (have ? z.verify_described : z.verify_describe_refused).fetch_add(1, std::memory_order_relaxed);
        if (!have) {
            run.described_all = false;
            G::NativeWhy w{};
            const bool can = G::CanDrawNative(d.desc, &w);
            { // (diagnostic: the refusal by reason; the reference's capture; a few samples of the description's shape)
                const u32 reason = can ? static_cast<u32>(G::NativeWhy::Count) : std::min<u32>(static_cast<u32>(w), static_cast<u32>(G::NativeWhy::Count));
                z.describe_refusals[run.view & 15][reason].fetch_add(1, std::memory_order_relaxed);
                z.describe_refused_uncaptured[run.view & 15].fetch_add(captured ? 0 : 1, std::memory_order_relaxed);
                std::scoped_lock lock{z.mutex};
                if (z.describe_samples.size() < 8) {
                    u32 srv = 0, samplers = 0, cbs = 0;
                    for (const G::SlotBinding& b : d.desc.slots) {
                        srv += b.kind == 1 ? 1 : 0, samplers += b.kind == 2 ? 1 : 0, cbs += b.kind == 3 && b.cb.kind != G::ConstRange::Kind::None ? 1 : 0;
                    }
                    z.describe_samples.push_back({{"view", run.view}, {"step", d.step}, {"why", can ? "describe_only" : C8WhyName(w)}, {"reference_captured", captured},
                                                  {"kind", d.desc.kind}, {"count", d.desc.count}, {"rtv_count", d.desc.rtv_count},
                                                  {"target7", d.desc.rtv[7].object != 0}, {"dsv", d.desc.dsv.object != 0}, {"topology", R<u32>(c + 0x4480)},
                                                  {"vs", Hex64(d.desc.vs.object)}, {"ps", Hex64(d.desc.ps.object)}, {"input_layout", d.desc.input_layout != 0},
                                                  {"srv_entries", srv}, {"sampler_entries", samplers}, {"cb_bound", cbs}});
                }
            }
            if (!can && w == G::NativeWhy::VariantMissing && captured) {
                // the reference made its variant just now and the candidate's key still has none: the candidate's key differs (a mismatch, not unresolved)
                described = CC::DrawRecord{};
                const std::array<u32, 8> words = {d.desc.kind, d.desc.count, d.desc.first, 0u, d.desc.instances, d.desc.rtv_count, 0xffffffffu, 0xffffffffu};
                described.SetState(words.data(), static_cast<u32>(words.size()));
                described.args = {d.desc.count, d.desc.instances, d.desc.first};
                placeholder = true;
                z.verify_variant_missing.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
    if (captured && have && refreshed) {
        // C8m fix (reg8): the refresh re-read the pointer generation of the same object after the reference captured it (a gen-only bump between the two):
        // compare like with like. A candidate binding takes the reference's generation only when slot, kind, id (handle), offset and size are all equal;
        // any other difference stays (and a generation difference without a refresh event is never touched).
        const CC::DrawRecord& ref = run.ref->draws[run.records_before];
        u32 equalized = 0;
        for (u32 b = 0; b < described.binding_count; ++b) {
            CC::Binding& cb = described.bindings[b];
            for (u32 k = 0; k < ref.binding_count; ++k) {
                const CC::Binding& rb = ref.bindings[k];
                if (rb.slot == cb.slot && rb.kind == cb.kind && rb.handle == cb.handle && rb.handle != 0 && rb.offset == cb.offset && rb.size == cb.size) {
                    if (rb.generation != cb.generation) {
                        cb.generation = rb.generation;
                        ++equalized;
                    }
                    break;
                }
            }
        }
        if (equalized != 0) {
            z.verify_refreshed_gen_equal.fetch_add(equalized, std::memory_order_relaxed);
            z.verify_refreshed_gen_equal_draws.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (captured && (have || placeholder)) {
        put(run.ref_out, run.ref->draws[run.records_before]);
        put(run.cand_out, described);
    } else {
        run.unresolved = true; // (a draw the sink did not take, or a candidate the backend would not describe)
        z.verify_unresolved_draws.fetch_add(1, std::memory_order_relaxed);
    }
    if (run.freeze && d.built) {
        C8ZFreeze(run, d.desc);
    }
    // the boundary of this draw: the candidate's draw path over the copy against the legacy draw's context, every byte; the stamps
    z.boundary_draws.fetch_add(1, std::memory_order_relaxed);
    const u8* live = t.base;
    const u8* cand = run.scratch.data();
    u32 cand_word = 0, ref_word = 0;
    if (std::memcmp(live, cand, C8ZCtxBytes) != 0) {
        u32 at = 0;
        while (at + 4 <= C8ZCtxBytes && std::memcmp(live + at, cand + at, 4) == 0) {
            at += 4;
        }
        std::memcpy(&cand_word, cand + at, 4);
        std::memcpy(&ref_word, live + at, 4);
        cand_word ^= 0x80000000u | at; // (the entry names the offset: both sides carry it, their words differ)
        ref_word ^= 0x80000000u | at;
        ++run.boundary_differs;
        z.boundary_differs.fetch_add(1, std::memory_order_relaxed);
        std::scoped_lock lock{z.mutex};
        if (z.diff_offsets.size() < 64 || z.diff_offsets.contains(at)) {
            ++z.diff_offsets[at];
        }
    }
    const u32 tag = C8TagSpecial | 0x3a0000u | (i & 0xffffu);
    run.cand_out.effects.push_back(C8Effect(tag, &cand_word, 4));
    run.ref_out.effects.push_back(C8Effect(tag, &ref_word, 4));
    u32 stamp;
    std::memcpy(&stamp, cand + 0x47ac, 4);
    thread_local std::vector<u64> cand_stamps, ref_stamps; // (object, stamp) flat
    cand_stamps.clear(), ref_stamps.clear();
    for (const u64 object : run.stamped) {
        cand_stamps.insert(cand_stamps.end(), {object, u64{stamp}});
        ref_stamps.insert(ref_stamps.end(), {object, u64{R<u32>(object + 0x2c)}});
    }
    if (cand_stamps != ref_stamps) {
        ++run.stamp_differs;
        z.stamp_differs.fetch_add(1, std::memory_order_relaxed);
    }
    const u32 stamp_tag = C8TagSpecial | 0x3b0000u | (i & 0xffffu);
    run.cand_out.effects.push_back(C8Effect(stamp_tag, cand_stamps.data(), static_cast<u32>(cand_stamps.size() * 8)));
    run.ref_out.effects.push_back(C8Effect(stamp_tag, ref_stamps.data(), static_cast<u32>(ref_stamps.size() * 8)));
    return false;
}

/// Outcheck, before the reference of a sampled verify instance: the view's depth stencil view (and its colour targets, if any) saved. Null: not checked.
Core::Vkb::Stream::Outcheck::Check* C8ZOutcheckBegin(u64 ctx, const Core::C8::PassIdentity& id, bool& control, C8ZState& z) {
    namespace O = Core::Vkb::Stream::Outcheck;
    const C8OutcheckConfig& cfg = C8OC();
    const u64 seen = z.oc_seen.fetch_add(1, std::memory_order_relaxed);
    if (seen >= 8 && seen % cfg.every != 0) {
        return nullptr;
    }
    std::array<O::Target, 9> targets{};
    u32 n = 0;
    const auto add = [&](u64 object, bool depth) {
        if (object == 0) {
            return;
        }
        const u64 view_id = R<u64>(object + 0x10);
        for (u32 i = 0; i < n; ++i) {
            if (targets[i].view_id == view_id) {
                return;
            }
        }
        targets[n++] = {.view_id = view_id, .depth = depth};
    };
    const u32 rtv_count = std::min<u32>(R<u32>(ctx + 0x4484), 7);
    for (u32 i = 0; i < rtv_count; ++i) {
        add(R<u64>(ctx + 0x4488 + i * 8), false);
    }
    add(R<u64>(ctx + 0x130e0), false);
    add(R<u64>(ctx + 0x44d0), true); // (a Z view writes its depth target)
    if (n == 0) {
        O::Skip("no_targets");
        return nullptr;
    }
    const u64 k = z.oc_sampled.fetch_add(1, std::memory_order_relaxed);
    control = cfg.control && (cfg.every_control || k % 5 == 4); // (rev3: period 5, coprime with the 4 post draws per frame, so controls reach every step)
    const O::Meta meta{.frame = Core::DebugServer::PresentCount(), .view = id.view, .seq = id.frame, .control = control};
    const char* why = nullptr;
    return O::Begin(std::span<const O::Target>{targets.data(), n}, meta, why);
}

/// Outcheck, after the reference: R, the saved targets back, the candidate's draws (as described at each draw, the renamed buffers frozen), N. Controls as
/// C8OutcheckNative. An image drop is the captured path's skip (the check goes on); any other refusal or drop aborts the check.
void C8ZOutcheckNative(C8ZRun& run, Core::Vkb::Stream::Outcheck::Check* check, bool control) {
    namespace G = Core::Vkb::Graphics;
    namespace O = Core::Vkb::Stream::Outcheck;
    C8ZState& z = run.stats != nullptr ? *run.stats : C8Z();
    O::Reference(check);
    for (u32 i = 0; i < run.count; ++i) {
        if (!run.draws[i].built) {
            z.oc_aborted.fetch_add(1, std::memory_order_relaxed);
            O::Abort(check, "not_described");
            return;
        }
        if (const int h = G::HandOverDraw(run.draws[i].desc); h != 0) { // C8m: a hand-over draw is not drawn twice (R back: the reference's output stays)
            (h > 0 ? z.oc_handover_skipped : z.oc_handover_unknown).fetch_add(1, std::memory_order_relaxed);
            O::Abort(check, h > 0 ? "hand_over_draw" : "hand_over_unknown");
            return;
        }
    }
    const char kind = C8OC().control_kind;
    std::vector<u8>* flip = run.count != 0 && !run.draws[0].desc.constants.empty() ? &run.draws[0].desc.constants : nullptr;
    const bool flipped = control && kind == '1' && flip != nullptr;
    const u32 skip_from = control && kind == '2' ? 0u : control && kind == '3' ? run.count / 2 : ~0u;
    const u32 skip_to = control && kind == '2' ? run.count : control && kind == '3' ? run.count / 2 + 1 : 0u;
    if (flipped) {
        (*flip)[0] ^= 0x01;
    }
    u32 emitted = 0;
    bool failed = false;
    for (u32 i = 0; i < run.count; ++i) {
        if (i >= skip_from && i < skip_to) {
            continue;
        }
        G::DrawDesc& dd = run.draws[i].desc;
        const G::Site site{.ghidra = dd.kind == 0 ? run.oc_site_indexed : run.oc_site_indirect, .family = static_cast<u8>(run.family)};
        bool drawn = G::DrawNative(dd, site);
        if (!drawn) { // C8m: a stale reference refreshed by id, tried once more
            G::NativeWhy w{};
            if (!G::CanDrawNative(dd, &w) && w == G::NativeWhy::ObjectStale && C8ZRefreshStale(z, dd, 2)) {
                drawn = G::DrawNative(dd, site);
                z.stale_retry_ok[2].fetch_add(drawn ? 1 : 0, std::memory_order_relaxed);
            }
        }
        if (!drawn) {
            failed = true;
            break;
        }
        ++emitted;
        if (const G::NativeDrop drop = G::LastNativeDrop(); drop != G::NativeDrop::None && drop != G::NativeDrop::Image) {
            failed = true;
            break;
        }
    }
    if (flipped) {
        (*flip)[0] ^= 0x01;
    }
    z.oc_native_draws.fetch_add(emitted, std::memory_order_relaxed);
    z.oc_frozen_cbs.fetch_add(run.frozen, std::memory_order_relaxed);
    if (failed) {
        z.oc_aborted.fetch_add(1, std::memory_order_relaxed);
        O::Abort(check, emitted == 0 && skip_from != 0 ? "native_refused_at_draw" : "native_failed");
        return;
    }
    z.oc_native_passes.fetch_add(1, std::memory_order_relaxed);
    O::Finish(check);
}

/// A render thread Z view the family does not take (the paths HandlePass runs it on are the legacy ones), with its reason
void C8ZDecline(u32 view, const char* why, u64 draws, bool engine_loop) {
    namespace CC = Core::C8;
    CC::Count(CC::Pass::ZPass, CC::Counter::ViewsAttempted);
    C8Z().view_attempts[view & 15].fetch_add(1, std::memory_order_relaxed);
    C8Z().view_draws[view & 15].fetch_add(draws, std::memory_order_relaxed);
    CC::Fallback(CC::Pass::ZPass, why);
    CC::NoteCoverage(CC::Pass::ZPass, view & 15, draws, false, 0);
    if (engine_loop) {
        CC::NoteLegacy(CC::Pass::ZPass, CC::LegacyKind::EngineLoop, 1, CC::LegacyScope::Fallback);
    }
}

/// C8e: the render thread Z view `plan` (Ok, view 0 / 5 / 6 / 7) under the family. True: the view ran here, Generate included (the generator's counters are
/// the caller's); false: a fallback before anything was done (counted; the caller runs Generate as usual).
bool C8ZPass(const Plan& plan) {
    namespace CC = Core::C8;
    namespace G = Core::Vkb::Graphics;
    C8ZState& z = C8Z();
    const u32 view = plan.view_type;
    const u32 slot = view & 15;
    const u64 planned = plan.steps.size();
    const auto decline = [&](const char* why) {
        C8ZDecline(view, why, planned, false);
        return false;
    };
    if (z.disabled.load(std::memory_order_relaxed)) {
        return decline("family_disabled");
    }
    if (!CC::Live()) {
        return decline("live_off");
    }
    if (!C8SpecialOn() && std::any_of(plan.batches.begin(), plan.batches.end(), [](const BatchLevel& b) { return b.special != 0; })) {
        return decline("special_entry"); // (TLG_C8_SPECIAL=1: taken; its draws are vertex plus pixel draws, the bind is modelled or an adapter)
    }
    if (plan.steps.empty()) {
        return decline(CC::Reason::EmptyView);
    }
    // the visibility cache's answers, read once for the decision and the live run (H7)
    thread_local std::vector<u8> culled;
    {
        struct A {
            const Plan* plan;
            std::vector<u8>* culled;
        } a{&plan, &culled};
        if (!NativeDraw::GuardedCall([](void* p) { auto* a = static_cast<A*>(p); C8SpotVisibility(*a->plan, *a->culled); }, &a)) {
            return decline("visibility_fault");
        }
    }
    const u64 ctx = plan.ctx;
    // the decision: Generate dry over a copy of the context
    thread_local std::vector<u8> copy;
    copy.resize(C8ZCtxBytes);
    std::memcpy(copy.data(), reinterpret_cast<const void*>(ctx), C8ZCtxBytes);
    C8ZRun& dry = t_c8_z_dry;
    dry.Reset(0, view);
    z.decision_runs.fetch_add(1, std::memory_order_relaxed);
    t_c8_special_dry_calls = 0;
    {
        struct A {
            const Plan* plan;
            C8ZRun* run;
            u8* base;
            const std::vector<u8>* culled;
        } a{&plan, &dry, copy.data(), &culled};
        const bool was_worker = t_par_worker;
        t_par_worker = true; // (HandleLookup's worker rule: a texture the engine has made, else 0 and noted; no engine call)
        t_par_lookup_failed = false;
        const bool ok = NativeDraw::GuardedCall(
            [](void* p) {
                auto* a = static_cast<A*>(p);
                Target t;
                t.live = false;
                t.base = a->base;
                t.use_culled = a->culled;
                t.c8_z = a->run;
                t.c8_z_fn = &C8ZHook;
                t.c8_model_rs = true;
                Generate(t, *a->plan);
            },
            &a);
        const bool lookup_failed = t_par_lookup_failed;
        t_par_worker = was_worker;
        t_par_lookup_failed = false;
        CC::NoteAdapter(CC::Pass::ZPass, CC::AdapterKind::SpecialTable, t_c8_special_dry_calls); // (C8 special entries: the decision's calls)
        if (!ok) {
            z.decision_faults.fetch_add(1, std::memory_order_relaxed);
            return decline("decision_fault");
        }
        if (lookup_failed) {
            z.decision_lookup_pending.fetch_add(1, std::memory_order_relaxed);
            return decline("lookup_pending");
        }
    }
    if (dry.why != nullptr) {
        return decline(dry.why);
    }
    if (dry.count == 0) {
        return decline(CC::Reason::EmptyView); // (every primitive culled)
    }
    const bool pilot = CC::PilotOn(CC::Pass::ZPass);
    if (pilot) {
        for (u32 i = 0; i < dry.count; ++i) {
            G::NativeWhy w{};
            if (!G::CanDrawNative(dry.draws[i].desc, &w)) {
                z.refusals[slot][static_cast<u32>(w)].fetch_add(1, std::memory_order_relaxed);
                return decline(C8WhyName(w));
            }
        }
        // Pilot
        C8ZRun& run = t_c8_z_live;
        run.Reset(1, view);
        {
            std::array<u64, 7> rtv{};
            const u32 rtv_count = std::min<u32>(R<u32>(ctx + 0x4484), 7);
            for (u32 i = 0; i < rtv_count; ++i) {
                rtv[i] = R<u64>(ctx + 0x4488 + i * 8);
            }
            NativeDraw::TargetSideEffects(rtv_count, rtv.data(), R<u64>(ctx + 0x44d0), R<u32>(ctx + 0x47ac));
        }
        const u64 captured_before = Core::NativeDraw::ThreadCapturedDraws();
        Target live;
        live.live = true;
        live.base = reinterpret_cast<u8*>(ctx);
        live.use_culled = &culled;
        live.c8_z = &run;
        live.c8_z_fn = &C8ZHook;
        live.c8_native_leaves = C8NativeLeavesOn();
        u32 lookup_engine = 0, lookup_native = 0;
        {
            const C8LookupScope lookups{live.c8_native_leaves, false};
            Timed(CallId::PassDepth, [&] { Generate(live, plan); });
            lookup_engine = t_c8_lookup_engine, lookup_native = t_c8_lookup_native;
        }
        const u64 captured = Core::NativeDraw::ThreadCapturedDraws() - captured_before; // (the legacy draws this run let through)
        z.view_draws[slot].fetch_add(planned, std::memory_order_relaxed);
        CC::Count(CC::Pass::ZPass, CC::Counter::ViewsAttempted);
        z.view_attempts[slot].fetch_add(1, std::memory_order_relaxed);
        if (run.emitted == 0) {
            // refused at its first draw: the whole view went the legacy way (Generate's state writes are the legacy run's own)
            z.refused_at_draw.fetch_add(1, std::memory_order_relaxed);
            CC::Fallback(CC::Pass::ZPass, run.why != nullptr ? run.why : "vkb_refused_at_draw");
            CC::NoteCoverage(CC::Pass::ZPass, slot, planned, false, 0);
            if (captured != 0) {
                CC::NoteLegacy(CC::Pass::ZPass, CC::LegacyKind::Recapture, captured, CC::LegacyScope::Fallback);
            }
            return true;
        }
        if (captured != 0) {
            CC::NoteLegacy(CC::Pass::ZPass, CC::LegacyKind::Recapture, captured, CC::LegacyScope::NativeInstance); // (a legacy tail, or a leak)
        }
        if (run.legacy != 0) {
            z.tail_passes.fetch_add(1, std::memory_order_relaxed);
            z.tail_draws.fetch_add(run.legacy, std::memory_order_relaxed);
        }
        CC::NoteAdapter(CC::Pass::ZPass, CC::AdapterKind::ResourceSet, live.engine_rs);
        CC::NoteAdapter(CC::Pass::ZPass, CC::AdapterKind::SpecialTable, live.special_table); // (C8 special entries)
        CC::NoteAdapter(CC::Pass::ZPass, CC::AdapterKind::GroupBind, live.engine_group);
        CC::NoteAdapter(CC::Pass::ZPass, CC::AdapterKind::FrameRing, live.native_rs + live.native_group);
        CC::NoteAdapter(CC::Pass::ZPass, CC::AdapterKind::TextureLookup, lookup_engine);
        z.adapter_engine_lookup.fetch_add(lookup_engine, std::memory_order_relaxed);
        z.native_lookup.fetch_add(lookup_native, std::memory_order_relaxed);
        z.adapter_engine_rs.fetch_add(live.engine_rs, std::memory_order_relaxed);
        z.adapter_engine_group.fetch_add(live.engine_group, std::memory_order_relaxed);
        z.native_rs.fetch_add(live.native_rs, std::memory_order_relaxed);
        z.native_group.fetch_add(live.native_group, std::memory_order_relaxed);
        z.native_draws.fetch_add(run.emitted, std::memory_order_relaxed);
        z.image_skips.fetch_add(run.image_skips, std::memory_order_relaxed);
        z.view_native_draws[slot].fetch_add(run.emitted, std::memory_order_relaxed);
        CC::Count(CC::Pass::ZPass, CC::Counter::ViewsEligible);
        CC::Count(CC::Pass::ZPass, CC::Counter::DrawsNative, run.emitted);
        if (run.failed) {
            z.submit_failed.fetch_add(1, std::memory_order_relaxed);
            z.disabled.store(true, std::memory_order_relaxed);
            std::scoped_lock lock{z.mutex};
            ++z.drops[run.drop_name != nullptr ? run.drop_name : "other"];
        } else if (run.legacy == 0) {
            z.native_passes.fetch_add(1, std::memory_order_relaxed);
            z.view_native[slot].fetch_add(1, std::memory_order_relaxed);
            CC::Count(CC::Pass::ZPass, CC::Counter::ViewsExecutedNative);
        }
        CC::NoteCoverage(CC::Pass::ZPass, slot, planned, true, run.emitted);
        return true;
    }
    // Verify (the decision's CanDrawNative answers are diagnostics here: the reference may make a variant the candidate lacks)
    for (u32 i = 0; i < dry.count; ++i) {
        G::NativeWhy w{};
        if (!G::CanDrawNative(dry.draws[i].desc, &w)) {
            z.refusals[slot][static_cast<u32>(w)].fetch_add(1, std::memory_order_relaxed);
        }
    }
    const CC::PassIdentity id{.pass = CC::Pass::ZPass, .image = 0, .epoch = 0, .frame = z.seq.fetch_add(1, std::memory_order_relaxed), .view = view, .pass_index = 0};
    CC::PassRecord ref;
    ref.id = id;
    C8ZRun& run = t_c8_z_live;
    run.Reset(2, view);
    run.ref = &ref;
    run.ref_out.id = id;
    run.cand_out.id = id;
    run.scratch.resize(C8ZCtxBytes);
    bool oc_control = false;
    Core::Vkb::Stream::Outcheck::Check* const oc = CC::OutcheckOn(CC::Pass::ZPass) ? C8ZOutcheckBegin(ctx, id, oc_control, C8Z()) : nullptr;
    if (oc != nullptr) {
        run.freeze = true;
        run.renamed.push_back(R<u64>(plan.render_device + 0x2910 + 0xef0)); // the resource set's buffer (UpdateSubresource per step)
        for (const BatchLevel& level : plan.batches) {
            if (level.group && level.g340 != 0) {
                run.renamed.push_back(level.g340); // an instance group's buffer (per batch)
            }
        }
    }
    Target live;
    live.live = true;
    live.base = reinterpret_cast<u8*>(ctx);
    live.use_culled = &culled;
    live.c8_z = &run;
    live.c8_z_fn = &C8ZHook;
    live.c8_leaf_verify = C8NativeLeavesOn(); // (the engine leaves are the reference; each compared with its native leaf over a copy)
    {
        struct SinkScope {
            explicit SinkScope(CC::PassRecord* r) { G::SetReferenceSink(r); }
            ~SinkScope() { G::SetReferenceSink(nullptr); }
        } sink_scope{&ref};
        const C8LookupScope lookups{false, live.c8_leaf_verify};
        Timed(CallId::PassDepth, [&] { Generate(live, plan); });
    }
    if (oc != nullptr) {
        C8ZOutcheckNative(run, oc, oc_control);
    }
    z.view_draws[slot].fetch_add(planned, std::memory_order_relaxed);
    CC::Count(CC::Pass::ZPass, CC::Counter::ViewsAttempted);
    z.view_attempts[slot].fetch_add(1, std::memory_order_relaxed);
    // the decision predicted the steps the live run drew (diagnostic: the pilot decides with it)
    bool same_steps = dry.count == run.count;
    for (u32 i = 0; same_steps && i < run.count; ++i) {
        same_steps = dry.draws[i].step == run.draws[i].step;
    }
    if (!same_steps) {
        z.decision_steps_differ.fetch_add(1, std::memory_order_relaxed);
    }
    z.ref_issued.fetch_add(run.count, std::memory_order_relaxed);
    z.ref_captured.fetch_add(run.captured, std::memory_order_relaxed);
    CC::Count(CC::Pass::ZPass, CC::Counter::DrawsReference, run.count);
    if (run.captured != ref.draws.size()) {
        run.unresolved = true; // (records the hook did not see issued: not expected)
    }
    run.ref_out.unresolved = run.unresolved;
    run.cand_out.unresolved = run.unresolved;
    const bool described_all = run.described_all;
    const u32 count = run.count;
    CC::Submit(CC::Side::Reference, std::move(run.ref_out));
    CC::Submit(CC::Side::Candidate, std::move(run.cand_out));
    if (described_all) {
        CC::Count(CC::Pass::ZPass, CC::Counter::ViewsEligible);
        CC::Count(CC::Pass::ZPass, CC::Counter::DrawsNative, count);
        z.view_native[slot].fetch_add(1, std::memory_order_relaxed);
        z.view_native_draws[slot].fetch_add(count, std::memory_order_relaxed);
        CC::NoteCoverage(CC::Pass::ZPass, slot, planned, true, count);
    } else {
        CC::Fallback(CC::Pass::ZPass, "vkb_describe_refused"); // (the reference ran: it was the fallback)
        CC::NoteCoverage(CC::Pass::ZPass, slot, planned, false, 0);
    }
    return true;
}

nlohmann::json C8ZReportOf(C8ZState& z) { // (C8g: the forward family's counters have the same shape)
    const auto v = [](const std::atomic<u64>& a) { return a.load(std::memory_order_relaxed); };
    nlohmann::json views = nlohmann::json::object();
    for (u32 k = 0; k < 16; ++k) {
        if (v(z.view_attempts[k]) == 0) {
            continue;
        }
        nlohmann::json refusals = nlohmann::json::object();
        for (u32 w = 0; w < z.refusals[k].size(); ++w) {
            if (const u64 n = v(z.refusals[k][w]); n != 0) {
                refusals[C8WhyName(static_cast<Core::Vkb::Graphics::NativeWhy>(w))] = n;
            }
        }
        nlohmann::json describe = nlohmann::json::object();
        for (u32 w = 0; w < z.describe_refusals[k].size(); ++w) {
            if (const u64 n = v(z.describe_refusals[k][w]); n != 0) {
                describe[w < static_cast<u32>(Core::Vkb::Graphics::NativeWhy::Count) ? C8WhyName(static_cast<Core::Vkb::Graphics::NativeWhy>(w)) : "describe_only"] = n;
            }
        }
        views[std::to_string(k)] = {{"attempted", v(z.view_attempts[k])}, {"native", v(z.view_native[k])}, {"draws_planned", v(z.view_draws[k])},
                                    {"draws_native", v(z.view_native_draws[k])}, {"decision_refusals", refusals}, {"verify_describe_refusals", describe},
                                    {"verify_describe_refused_uncaptured", v(z.describe_refused_uncaptured[k])}};
    }
    nlohmann::json offsets = nlohmann::json::object(), drops = nlohmann::json::object(), describe_samples = nlohmann::json::array();
    {
        std::scoped_lock lock{z.mutex};
        describe_samples = nlohmann::json(z.describe_samples);
        for (const auto& [at, n] : z.diff_offsets) {
            offsets[fmt::format("{:#x}", at)] = n;
        }
        for (const auto& [name, n] : z.drops) {
            drops[name] = n;
        }
    }
    return {{"disabled_by_submit_failure", z.disabled.load(std::memory_order_relaxed)},
            {"views", views},
            {"verify_describe_refusal_samples", describe_samples},
            {"stale", [&] {
                 static constexpr const char* scopes[] = {"verify", "pilot", "outcheck"};
                 static constexpr const char* classes[] = {"shaders", "targets", "index_args_vertex", "srv", "sampler", "cb"};
                 nlohmann::json j = nlohmann::json::object();
                 for (u32 sc = 0; sc < 3; ++sc) {
                     nlohmann::json r = nlohmann::json::object(), x = nlohmann::json::object();
                     for (u32 i = 0; i < 6; ++i) {
                         r[classes[i]] = v(z.stale_refreshed[sc][i]);
                         x[classes[i]] = v(z.stale_replaced[sc][i]);
                     }
                     j[scopes[sc]] = {{"refreshed_same_object", r}, {"replaced_object", x}, {"retry_ok", v(z.stale_retry_ok[sc])}};
                 }
                 return j;
             }()},
            {"verify_refreshed_gen_equal", {{"bindings", v(z.verify_refreshed_gen_equal)}, {"draws", v(z.verify_refreshed_gen_equal_draws)}}},
            {"outcheck_hand_over", {{"skipped", v(z.oc_handover_skipped)}, {"unknown_skipped", v(z.oc_handover_unknown)}}},
            {"decision", {{"runs", v(z.decision_runs)}, {"faults", v(z.decision_faults)}, {"lookup_pending", v(z.decision_lookup_pending)},
                          {"steps_differ_from_live", v(z.decision_steps_differ)}}},
            {"pilot", {{"passes_native", v(z.native_passes)}, {"draws_native", v(z.native_draws)}, {"image_skips", v(z.image_skips)},
                       {"submit_failed", v(z.submit_failed)}, {"submit_failed_by", drops}, {"refused_at_first_draw", v(z.refused_at_draw)},
                       {"legacy_tail_passes", v(z.tail_passes)}, {"legacy_tail_draws", v(z.tail_draws)}}},
            {"adapters", {{"engine_resource_set", v(z.adapter_engine_rs)}, {"engine_group_bind", v(z.adapter_engine_group)}, {"native_resource_set", v(z.native_rs)},
                          {"native_group_bind", v(z.native_group)}, {"engine_texture_lookup", v(z.adapter_engine_lookup)},
                          {"native_texture_lookup", v(z.native_lookup)}, {"native_forward_prologue", v(z.native_prologue)}}},
            {"native_leaves", C8LeafReport()},
            {"verify", {{"reference_draws_issued", v(z.ref_issued)}, {"reference_draws_captured", v(z.ref_captured)},
                        {"candidate_draws_described", v(z.verify_described)}, {"candidate_draws_refused", v(z.verify_describe_refused)},
                        {"candidate_draws_not_built", v(z.verify_not_built)}, {"candidate_variant_missing_as_mismatch", v(z.verify_variant_missing)},
                        {"draws_unresolved", v(z.verify_unresolved_draws)}, {"boundary_draws", v(z.boundary_draws)},
                        {"boundary_context_differs", v(z.boundary_differs)}, {"boundary_first_differing_offsets", offsets},
                        {"boundary_stamps_differ", v(z.stamp_differs)}}},
            {"outcheck", {{"passes_seen", v(z.oc_seen)}, {"sampled", v(z.oc_sampled)}, {"native_passes", v(z.oc_native_passes)},
                          {"native_draws", v(z.oc_native_draws)}, {"aborted", v(z.oc_aborted)}, {"frozen_constant_buffers", v(z.oc_frozen_cbs)}}}};
}
nlohmann::json C8ZReport() {
    return C8ZReportOf(C8Z());
}

// ------------------------------------------------------------------------------------------------------------------------------- C8g: the forward lists
// C8g (native plan/c8/c8g-forward-contract.md; TLG_C8_PASSES=forward with TLG_C8_MODE=verify|outcheck|pilot; default off, not in `all`): DrawForwardPass's lists
// (HandleForward: S16 + 0x700 / + 0x760, S18b, S20) on the render thread, by the Z family's mechanism (C8ZRun / C8ZHook / C8ZDesc with vertex input): the state
// setup stays GenerateForward's own (live; the context the later passes find is the legacy one by construction), the draws change hands. Identity
// {Forward, seq, mode, 0}; coverage kind = the mode.
//   variant      GenerateForward's per-primitive FUN_01c822c0 goes through C8FFindVariant: the port cache (A7's rule: the material by pointer, id and pointer
//                generation, its selection words C8DecalSelection, and the search's flags, mesh word and handle; both shaders' pointer generations). A miss
//                asks the engine (adapter find_variant). Verify asks the engine always (the reference) and compares the cache's answer with it.
//   decision     GenerateForward dry over a context copy (the prologue and the resource set as the native leaves make them; texture lookups by the worker
//                rule), each draw described; pilot: CanDrawNative on each; a refusal: the whole list legacy.
//   pilot        TargetSideEffects once, then the live GenerateForward: per draw C8ZDesc from the live context, DrawNative, DrawContextEffects.
//   verify       the live GenerateForward with the legacy draws and the reference sink; per draw the description from the live context at its bind
//                (BindMaterial's constant buffer as bound), DescribeNative after it, and the boundary (DrawContextEffects over a copy against the
//                legacy draw's context, every byte; the stamps).
//   outcheck     the list's colour targets and depth stencil view; the resource set's buffer (renamed per primitive) frozen at each draw.
// Adapters (per native instance): find_variant (cache misses), resource_set (FUN_01c92f30, TLG_GEN_NATIVE_LEAF < 4), forward_prologue (FUN_01c710f0,
// TLG_GEN_NATIVE_LEAF < 2), special_token (a special entry's virtual + 0x48 the port cannot answer), frame_ring (the native leaves' ring blocks).

struct C8FVariantEntry {
    u64 id{};
    u32 gen{};
    u64 selection{};
    u64 variant{}, vs{}, ps{};
    u32 vs_gen{}, ps_gen{};
};
struct C8FState {
    std::mutex mutex;
    std::unordered_map<u64, C8FVariantEntry> variants; // key: Hash(material, flags, mesh word, handle)
    std::atomic<u64> hits{0}, misses{0}, resets{0}, variant_null{0}, verify_compared{0}, verify_differs{0}, verify_uncached{0};
    std::vector<nlohmann::json> samples; // (mutex) the first 8 cache answers that differed from the engine's
    std::atomic<u64> engine_prologue{0}, engine_special{0};
    // C8i diagnostics (the forward pilot's vkb_variant_missing): pilot: per decision refusal VariantMissing, a hash of the refused description's key inputs
    // (shaders, fixed key, targets, slot objects): a key refused once is a first sighting (the legacy draw makes the variant), one refused again and again is
    // a key the captured path never makes. Verify: the decision's descriptions against the live run's, per step (the first differing field per draw).
    std::map<u64, u32> missing_keys; // (mutex; at most 4096)
    std::atomic<u64> missing_refusals{0};
    std::map<std::string, u64> decision_desc_differs; // (mutex) first differing field -> draws
    std::atomic<u64> decision_desc_compared{0};
    std::atomic<u64> decision_deferred{0}, decision_unmodelled{0}; // pilot lists whose decision refusal was left to the live draws; dry runs with an unmodelled leaf
};
/// C8i diagnostic: the variant-relevant inputs of a description, hashed (the backend's key is internal; equal inputs give the same key)
u64 C8FDescKey(const Core::Vkb::Graphics::DrawDesc& dd) {
    std::vector<u64> w = {dd.vs.object, dd.ps.object, dd.rtv_count, dd.dsv.object, dd.input_layout, dd.fetch, dd.kind};
    w.insert(w.end(), dd.fixed_key.begin(), dd.fixed_key.end());
    for (const auto& r : dd.rtv) {
        w.push_back(r.object);
    }
    for (const auto& b : dd.slots) {
        w.push_back(u64{b.stage} << 16 | u64{b.kind} << 8 | b.slot);
        w.push_back(b.kind == 3 ? static_cast<u64>(b.cb.kind) : b.object.object);
    }
    return Core::C8::Hash64(w.data(), w.size() * 8);
}
/// C8i diagnostic: the first field in which two descriptions of the same step differ (null: none)
const char* C8FDescDiff(const Core::Vkb::Graphics::DrawDesc& a, const Core::Vkb::Graphics::DrawDesc& b) {
    if (a.vs.object != b.vs.object || a.ps.object != b.ps.object) {
        return "shaders";
    }
    if (a.fixed_key != b.fixed_key) {
        return "fixed_key";
    }
    if (a.rtv_count != b.rtv_count || a.dsv.object != b.dsv.object) {
        return "targets";
    }
    for (u32 i = 0; i < 8; ++i) {
        if (a.rtv[i].object != b.rtv[i].object) {
            return "targets";
        }
    }
    if (a.input_layout != b.input_layout || a.fetch != b.fetch || a.vertex_count != b.vertex_count) {
        return "vertex_input";
    }
    if (a.index.view.object != b.index.view.object || a.count != b.count || a.first != b.first || a.base_vertex != b.base_vertex) {
        return "draw_args";
    }
    if (a.slots.size() != b.slots.size()) {
        return "slot_count";
    }
    for (size_t i = 0; i < a.slots.size(); ++i) {
        const auto& x = a.slots[i];
        const auto& y = b.slots[i];
        if (x.stage != y.stage || x.kind != y.kind || x.slot != y.slot) {
            return "slot_layout";
        }
        if (x.kind == 3 ? (x.cb.kind != y.cb.kind || x.cb.buffer.object != y.cb.buffer.object) : x.object.object != y.object.object) {
            return x.kind == 1 ? "srv" : x.kind == 2 ? "sampler" : "cb";
        }
    }
    return nullptr;
}
C8FState& C8F() {
    static C8FState state;
    return state;
}
C8ZState& C8FZ() { // the forward family's view / pilot / verify / outcheck counters (the Z family's shape)
    static C8ZState state;
    return state;
}
thread_local C8ZRun t_c8_f_dry, t_c8_f_live;

/// Target::c8_find_variant for GenerateForward. `state`: the role (u32: 0 decision, 1 pilot, 2 verify).
u64 C8FFindVariant(void* state, u64 rd, u64 material, u32 flags, u32 mesh_word, u32* token) {
    namespace CC = Core::C8;
    const u32 role = *static_cast<const u32*>(state);
    C8FState& f = C8F();
    const std::array<u64, 4> key_words = {material, flags, mesh_word, token != nullptr ? *token : 0u};
    const u64 key = CC::Hash64(key_words.data(), sizeof(key_words));
    const u64 id = R<u64>(material + 0x10);
    const u32 gen = Core::Vkb::ObjectPointerGen(material);
    const u64 selection = C8DecalSelection(material);
    u64 cached = 0;
    bool hit = false;
    {
        std::scoped_lock lock{f.mutex};
        if (const auto it = f.variants.find(key); it != f.variants.end()) {
            const C8FVariantEntry& e = it->second;
            hit = e.id == id && e.gen == gen && e.selection == selection && Core::Vkb::ObjectPointerGen(e.vs) == e.vs_gen && Core::Vkb::ObjectPointerGen(e.ps) == e.ps_gen;
            cached = hit ? e.variant : 0;
        }
    }
    if (hit && role != 2) {
        f.hits.fetch_add(1, std::memory_order_relaxed);
        return cached;
    }
    if (role == 2) {
        CC::NoteLegacy(CC::Pass::Forward, CC::LegacyKind::FindVariant, 1, CC::LegacyScope::Reference); // (the reference's own search)
    } else {
        f.misses.fetch_add(1, std::memory_order_relaxed);
        CC::NoteAdapter(CC::Pass::Forward, CC::AdapterKind::FindVariant);
    }
    const u64 variant = Timed(CallId::FindVariant, [&] { return FindVariant(rd + 1000, material, flags, 0, mesh_word, token); });
    if (role == 2) {
        if (hit) {
            f.verify_compared.fetch_add(1, std::memory_order_relaxed);
            if (cached != variant) {
                f.verify_differs.fetch_add(1, std::memory_order_relaxed);
                std::scoped_lock lock{f.mutex};
                if (f.samples.size() < 8) {
                    f.samples.push_back({{"material", Hex64(material)}, {"flags", flags}, {"mesh_word", mesh_word}, {"cached", Hex64(cached)}, {"engine", Hex64(variant)}});
                }
            }
        } else {
            f.verify_uncached.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (variant == 0) {
        f.variant_null.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    const u64 vs = R<u64>(variant + 8), ps = R<u64>(variant + 0x18);
    if (vs == 0 || R<u64>(vs + 0x420) != 0) {
        return variant; // (not cached: asked again next time, as the loop asks every draw)
    }
    std::scoped_lock lock{f.mutex};
    if (f.variants.size() >= 4096) {
        f.variants.clear();
        f.resets.fetch_add(1, std::memory_order_relaxed);
    }
    // (the selection words read again after the search: it may store its answer in the material, + 0x1d0, as A7's cache)
    f.variants[key] = {id, gen, C8DecalSelection(material), variant, vs, ps, Core::Vkb::ObjectPointerGen(vs), Core::Vkb::ObjectPointerGen(ps)};
    return variant;
}

void C8FDecline(u32 mode, const char* why, u64 draws) {
    namespace CC = Core::C8;
    CC::Count(CC::Pass::Forward, CC::Counter::ViewsAttempted);
    C8FZ().view_attempts[mode & 15].fetch_add(1, std::memory_order_relaxed);
    C8FZ().view_draws[mode & 15].fetch_add(draws, std::memory_order_relaxed);
    CC::Fallback(CC::Pass::Forward, why);
    CC::NoteCoverage(CC::Pass::Forward, mode & 15, draws, false, 0);
}

/// The run's family settings (C8ZRun keeps them across Reset)
void C8FSetup(C8ZRun& run) {
    run.family = Core::C8::Pass::Forward;
    run.stats = &C8FZ();
    run.vertex_input = true;
    run.per_draw_legacy = true;
    run.oc_site_indexed = run.oc_site_indirect = ForwardIndexedSite;
}
void C8FTarget(Target& t, C8ZRun& run, const u32* role) {
    t.indexed_site = ForwardIndexedSite;
    t.indexed_a4 = 1;
    t.c8_z = &run;
    t.c8_z_fn = &C8ZHook;
    t.c8_find_variant = &C8FFindVariant;
    t.c8_fv = const_cast<u32*>(role);
}

/// C8g: the forward list `plan` (Ok) under the family. True: the list ran here, GenerateForward included (the generator's counters are the caller's); false:
/// a fallback before anything was done (counted; the caller runs GenerateForward as usual).
bool C8FPass(const FPlan& plan) {
    namespace CC = Core::C8;
    namespace G = Core::Vkb::Graphics;
    C8ZState& z = C8FZ();
    C8FState& f = C8F();
    const u32 mode = plan.mode;
    const u32 slot = mode & 15;
    const u64 planned = plan.steps.size();
    const auto decline = [&](const char* why) {
        C8FDecline(mode, why, planned);
        return false;
    };
    if (z.disabled.load(std::memory_order_relaxed)) {
        return decline("family_disabled");
    }
    if (!CC::Live()) {
        return decline("live_off");
    }
    if (plan.steps.empty()) {
        return decline(CC::Reason::EmptyView);
    }
    const u64 ctx = plan.ctx;
    // the decision: GenerateForward dry over a copy of the context
    thread_local std::vector<u8> copy;
    copy.resize(C8ZCtxBytes);
    std::memcpy(copy.data(), reinterpret_cast<const void*>(ctx), C8ZCtxBytes);
    C8ZRun& dry = t_c8_f_dry;
    dry.Reset(0, mode);
    C8FSetup(dry);
    bool dry_unmodelled = false;
    z.decision_runs.fetch_add(1, std::memory_order_relaxed);
    t_c8_special_dry_calls = 0;
    {
        static const u32 role_decision = 0;
        struct A {
            const FPlan* plan;
            C8ZRun* run;
            u8* base;
            bool unmodelled;
        } a{&plan, &dry, copy.data(), false};
        const bool was_worker = t_par_worker;
        t_par_worker = true; // (HandleLookup's worker rule: no engine call)
        t_par_lookup_failed = false;
        const bool ok = NativeDraw::GuardedCall(
            [](void* p) {
                auto* a = static_cast<A*>(p);
                Target t;
                t.live = false;
                t.base = a->base;
                t.c8_model_rs = true;
                C8FTarget(t, *a->run, &role_decision);
                GenerateForward(t, *a->plan);
                a->unmodelled = t.c8_unmodelled;
            },
            &a);
        CC::NoteAdapter(CC::Pass::Forward, CC::AdapterKind::SpecialTable, t_c8_special_dry_calls); // (C8 special entries: the decision's calls)
        t_c8_special_dry_calls = 0;
        dry_unmodelled = a.unmodelled;
        const bool lookup_failed = t_par_lookup_failed;
        t_par_worker = was_worker;
        t_par_lookup_failed = false;
        if (!ok) {
            z.decision_faults.fetch_add(1, std::memory_order_relaxed);
            return decline("decision_fault");
        }
        if (lookup_failed) {
            z.decision_lookup_pending.fetch_add(1, std::memory_order_relaxed);
            return decline("lookup_pending");
        }
        if (dry_unmodelled) {
            f.decision_unmodelled.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (dry.why != nullptr) {
        return decline(dry.why);
    }
    if (dry.count == 0) {
        return decline(CC::Reason::EmptyView); // (no primitive found a variant)
    }
    const auto adapters = [&](const Target& live) {
        CC::NoteAdapter(CC::Pass::Forward, CC::AdapterKind::ResourceSet, live.engine_rs);
        CC::NoteAdapter(CC::Pass::Forward, CC::AdapterKind::SpecialTable, live.special_table); // (C8 special entries)
        CC::NoteAdapter(CC::Pass::Forward, CC::AdapterKind::ForwardPrologue, live.engine_prologue);
        CC::NoteAdapter(CC::Pass::Forward, CC::AdapterKind::SpecialToken, live.engine_special);
        CC::NoteAdapter(CC::Pass::Forward, CC::AdapterKind::FrameRing, live.native_rs + live.native_prologue);
        z.native_prologue.fetch_add(live.native_prologue, std::memory_order_relaxed);
        z.adapter_engine_rs.fetch_add(live.engine_rs, std::memory_order_relaxed);
        z.native_rs.fetch_add(live.native_rs, std::memory_order_relaxed);
        f.engine_prologue.fetch_add(live.engine_prologue, std::memory_order_relaxed);
        f.engine_special.fetch_add(live.engine_special, std::memory_order_relaxed);
    };
    if (CC::PilotOn(CC::Pass::Forward)) {
        for (u32 i = 0; i < dry.count; ++i) {
            G::NativeWhy w{};
            if (!G::CanDrawNative(dry.draws[i].desc, &w)) {
                z.refusals[slot][static_cast<u32>(w)].fetch_add(1, std::memory_order_relaxed);
                if (w == G::NativeWhy::VariantMissing) {
                    f.missing_refusals.fetch_add(1, std::memory_order_relaxed);
                    const u64 key = C8FDescKey(dry.draws[i].desc);
                    std::scoped_lock lock{f.mutex};
                    if (f.missing_keys.size() < 4096 || f.missing_keys.contains(key)) {
                        ++f.missing_keys[key];
                    }
                }
                // the decision is a hint (C8g): a missing variant (the live draw's legacy twin makes it), or any refusal of a dry run that could not model a
                // leaf, is decided at the live draws instead (the first draw refused: the whole list legacy; a later one: that draw legacy)
                if (w == G::NativeWhy::VariantMissing || dry_unmodelled) {
                    f.decision_deferred.fetch_add(1, std::memory_order_relaxed);
                    break;
                }
                return decline(C8WhyName(w));
            }
        }
        C8ZRun& run = t_c8_f_live;
        run.Reset(1, mode);
        C8FSetup(run);
        {
            std::array<u64, 7> rtv{};
            const u32 rtv_count = std::min<u32>(R<u32>(ctx + 0x4484), 7);
            for (u32 i = 0; i < rtv_count; ++i) {
                rtv[i] = R<u64>(ctx + 0x4488 + i * 8);
            }
            NativeDraw::TargetSideEffects(rtv_count, rtv.data(), R<u64>(ctx + 0x44d0), R<u32>(ctx + 0x47ac));
        }
        static const u32 role_pilot = 1;
        const u64 captured_before = Core::NativeDraw::ThreadCapturedDraws();
        Target live;
        live.live = true;
        live.base = reinterpret_cast<u8*>(ctx);
        C8FTarget(live, run, &role_pilot);
        live.c8_native_leaves = C8NativeLeavesOn();
        u32 lookup_engine = 0, lookup_native = 0;
        {
            const C8LookupScope lookups{live.c8_native_leaves, false};
            Timed(CallId::PassForward, [&] { GenerateForward(live, plan); });
            lookup_engine = t_c8_lookup_engine, lookup_native = t_c8_lookup_native;
        }
        CC::NoteAdapter(CC::Pass::Forward, CC::AdapterKind::TextureLookup, lookup_engine);
        z.adapter_engine_lookup.fetch_add(lookup_engine, std::memory_order_relaxed);
        z.native_lookup.fetch_add(lookup_native, std::memory_order_relaxed);
        const u64 captured = Core::NativeDraw::ThreadCapturedDraws() - captured_before;
        z.view_draws[slot].fetch_add(planned, std::memory_order_relaxed);
        CC::Count(CC::Pass::Forward, CC::Counter::ViewsAttempted);
        z.view_attempts[slot].fetch_add(1, std::memory_order_relaxed);
        if (run.emitted == 0) {
            z.refused_at_draw.fetch_add(1, std::memory_order_relaxed);
            CC::Fallback(CC::Pass::Forward, run.why != nullptr ? run.why : "vkb_refused_at_draw");
            CC::NoteCoverage(CC::Pass::Forward, slot, planned, false, 0);
            if (captured != 0) {
                CC::NoteLegacy(CC::Pass::Forward, CC::LegacyKind::Recapture, captured, CC::LegacyScope::Fallback);
            }
            return true;
        }
        if (captured != 0) {
            CC::NoteLegacy(CC::Pass::Forward, CC::LegacyKind::Recapture, captured, CC::LegacyScope::NativeInstance); // (a legacy tail, or a leak)
        }
        if (run.legacy != 0) {
            z.tail_passes.fetch_add(1, std::memory_order_relaxed);
            z.tail_draws.fetch_add(run.legacy, std::memory_order_relaxed);
        }
        adapters(live);
        z.native_draws.fetch_add(run.emitted, std::memory_order_relaxed);
        z.image_skips.fetch_add(run.image_skips, std::memory_order_relaxed);
        z.view_native_draws[slot].fetch_add(run.emitted, std::memory_order_relaxed);
        CC::Count(CC::Pass::Forward, CC::Counter::ViewsEligible);
        CC::Count(CC::Pass::Forward, CC::Counter::DrawsNative, run.emitted);
        if (run.failed) {
            z.submit_failed.fetch_add(1, std::memory_order_relaxed);
            z.disabled.store(true, std::memory_order_relaxed);
            std::scoped_lock lock{z.mutex};
            ++z.drops[run.drop_name != nullptr ? run.drop_name : "other"];
        } else if (run.legacy == 0) {
            z.native_passes.fetch_add(1, std::memory_order_relaxed);
            z.view_native[slot].fetch_add(1, std::memory_order_relaxed);
            CC::Count(CC::Pass::Forward, CC::Counter::ViewsExecutedNative);
        }
        CC::NoteCoverage(CC::Pass::Forward, slot, planned, true, run.emitted);
        return true;
    }
    // Verify (outcheck included)
    for (u32 i = 0; i < dry.count; ++i) {
        G::NativeWhy w{};
        if (!G::CanDrawNative(dry.draws[i].desc, &w)) {
            z.refusals[slot][static_cast<u32>(w)].fetch_add(1, std::memory_order_relaxed); // (diagnostic: the reference may make the variant)
        }
    }
    const CC::PassIdentity id{.pass = CC::Pass::Forward, .image = 0, .epoch = 0, .frame = z.seq.fetch_add(1, std::memory_order_relaxed), .view = mode, .pass_index = 0};
    CC::PassRecord ref;
    ref.id = id;
    C8ZRun& run = t_c8_f_live;
    run.Reset(2, mode);
    C8FSetup(run);
    run.ref = &ref;
    run.ref_out.id = id;
    run.cand_out.id = id;
    run.scratch.resize(C8ZCtxBytes);
    bool oc_control = false;
    Core::Vkb::Stream::Outcheck::Check* const oc = CC::OutcheckOn(CC::Pass::Forward) ? C8ZOutcheckBegin(ctx, id, oc_control, z) : nullptr;
    if (oc != nullptr) {
        run.freeze = true;
        run.renamed.push_back(R<u64>(plan.render_device + 0x2910 + 0xef0)); // the resource set's buffer (UpdateSubresource per primitive)
    }
    static const u32 role_verify = 2;
    Target live;
    live.live = true;
    live.base = reinterpret_cast<u8*>(ctx);
    C8FTarget(live, run, &role_verify);
    live.c8_leaf_verify = C8NativeLeavesOn(); // (the engine leaves are the reference; each compared with its native leaf over a copy)
    {
        struct SinkScope {
            explicit SinkScope(CC::PassRecord* r) { G::SetReferenceSink(r); }
            ~SinkScope() { G::SetReferenceSink(nullptr); }
        } sink_scope{&ref};
        const C8LookupScope lookups{false, live.c8_leaf_verify};
        Timed(CallId::PassForward, [&] { GenerateForward(live, plan); });
    }
    if (oc != nullptr) {
        C8ZOutcheckNative(run, oc, oc_control);
    }
    z.view_draws[slot].fetch_add(planned, std::memory_order_relaxed);
    CC::Count(CC::Pass::Forward, CC::Counter::ViewsAttempted);
    z.view_attempts[slot].fetch_add(1, std::memory_order_relaxed);
    bool same_steps = dry.count == run.count;
    for (u32 i = 0; same_steps && i < run.count; ++i) {
        same_steps = dry.draws[i].step == run.draws[i].step;
    }
    if (!same_steps) {
        z.decision_steps_differ.fetch_add(1, std::memory_order_relaxed);
    }
    for (u32 i = 0; i < run.count && i < dry.count; ++i) { // (C8i diagnostic: does the dry decision describe what the live run draws?)
        if (dry.draws[i].step != run.draws[i].step || !dry.draws[i].built || !run.draws[i].built) {
            continue;
        }
        f.decision_desc_compared.fetch_add(1, std::memory_order_relaxed);
        if (const char* field = C8FDescDiff(dry.draws[i].desc, run.draws[i].desc); field != nullptr) {
            std::scoped_lock lock{f.mutex};
            ++f.decision_desc_differs[field];
        }
    }
    z.ref_issued.fetch_add(run.count, std::memory_order_relaxed);
    z.ref_captured.fetch_add(run.captured, std::memory_order_relaxed);
    CC::Count(CC::Pass::Forward, CC::Counter::DrawsReference, run.count);
    if (run.captured != ref.draws.size()) {
        run.unresolved = true;
    }
    run.ref_out.unresolved = run.unresolved;
    run.cand_out.unresolved = run.unresolved;
    const bool described_all = run.described_all;
    const u32 count = run.count;
    CC::Submit(CC::Side::Reference, std::move(run.ref_out));
    CC::Submit(CC::Side::Candidate, std::move(run.cand_out));
    if (described_all) {
        CC::Count(CC::Pass::Forward, CC::Counter::ViewsEligible);
        CC::Count(CC::Pass::Forward, CC::Counter::DrawsNative, count);
        z.view_native[slot].fetch_add(1, std::memory_order_relaxed);
        z.view_native_draws[slot].fetch_add(count, std::memory_order_relaxed);
        CC::NoteCoverage(CC::Pass::Forward, slot, planned, true, count);
    } else {
        CC::Fallback(CC::Pass::Forward, "vkb_describe_refused");
        CC::NoteCoverage(CC::Pass::Forward, slot, planned, false, 0);
    }
    return true;
}

nlohmann::json C8FReport() {
    C8FState& f = C8F();
    const auto v = [](const std::atomic<u64>& a) { return a.load(std::memory_order_relaxed); };
    nlohmann::json out = C8ZReportOf(C8FZ());
    size_t entries = 0;
    nlohmann::json samples;
    {
        std::scoped_lock lock{f.mutex};
        entries = f.variants.size();
        samples = nlohmann::json(f.samples);
    }
    out["variant_cache"] = {{"entries", entries}, {"hits", v(f.hits)}, {"misses", v(f.misses)}, {"resets", v(f.resets)}, {"no_variant", v(f.variant_null)},
                            {"verify_compared", v(f.verify_compared)}, {"verify_differs", v(f.verify_differs)}, {"verify_uncached", v(f.verify_uncached)},
                            {"verify_differ_samples", samples}};
    {
        std::scoped_lock lock{f.mutex};
        u32 repeated = 0, most = 0;
        for (const auto& [key, n] : f.missing_keys) {
            repeated += n > 1 ? 1 : 0;
            most = std::max(most, n);
        }
        out["variant_missing_diagnostic"] = {{"pilot_refusals", v(f.missing_refusals)}, {"distinct_keys", f.missing_keys.size()}, {"keys_refused_again", repeated},
                                             {"most_refusals_of_one_key", most}, {"pilot_decisions_deferred_to_live", v(f.decision_deferred)},
                                             {"decision_runs_unmodelled", v(f.decision_unmodelled)}, {"verify_decision_vs_live_compared", v(f.decision_desc_compared)},
                                             {"verify_decision_vs_live_differs_by_field", f.decision_desc_differs}};
    }
    out["adapters"]["engine_forward_prologue"] = v(f.engine_prologue);
    out["adapters"]["engine_special_token"] = v(f.engine_special);
    return out;
}

// ------------------------------------------------------------------------------------------------------------------------------- C8l: S6's mode 1 list
// C8l (native plan/c8/c8l-mode1-contract.md; TLG_C8_PASSES=gbuffer_mode1 with TLG_C8_MODE=verify|outcheck|pilot, and TLG_GEN_MODE1=1; default off, not in
// `all`): DrawGBufferPrimitives(kind 1, view + 0x6b8, stencil 0x10, query mode 0) from S6 (GBufferSecond), generated by GenerateGBuffer's mode 1 on the render
// thread (HandleGBuffer; ParKickG refuses mode 1 so the list never reaches a P1 worker). The forward family's mechanism (C8ZRun / C8ZHook / C8ZDesc with
// vertex input: the non-pair batches bind vertex buffers 0 / 1 through the input layout ctx + 0x68 = renderDev + 0x3d98). The state setup stays
// GenerateGBuffer's own (live), the draws change hands. Identity {GBufferMode1, seq, 1, 0}; coverage kind 1. No query, no predication, no GetData (query
// mode 0; modes 1 / 2 / 5 stay declined by the scan).
//   decision  GenerateGBuffer dry over a context copy (the resource set as the native leaf binds it, texture lookups by the worker rule); pilot: CanDrawNative
//             on each (a missing variant, or a dry run with an unmodelled leaf, is decided at the live draws).
//   pilot     TargetSideEffects once (the six targets, depth), the live GenerateGBuffer: per draw C8ZDesc, DrawNative, DrawContextEffects.
//   verify    the live GenerateGBuffer with the legacy draws and the reference sink; per draw the description at its bind, DescribeNative after it, the boundary.
//   outcheck  the six colour targets and the depth stencil view; the resource set's buffer (renamed per primitive) frozen at each draw.
// Adapters (per native instance): resource_set (FUN_01c92f30, TLG_GEN_NATIVE_LEAF < 4), frame_ring (the native leaf's ring blocks), view_lookup (FUN_01c59060
// for ctx + 0xb60, once per list, in the scan; C8d's adapter).

C8ZState& C8M1Z() {
    static C8ZState state;
    return state;
}
thread_local C8ZRun t_c8_m1_dry, t_c8_m1_live;
constexpr u32 C8M1Slot = 1; // (the coverage kind and the identity's view: the loop's kind)

void C8M1Decline(const char* why, u64 draws) {
    namespace CC = Core::C8;
    CC::Count(CC::Pass::GBufferMode1, CC::Counter::ViewsAttempted);
    C8M1Z().view_attempts[C8M1Slot].fetch_add(1, std::memory_order_relaxed);
    C8M1Z().view_draws[C8M1Slot].fetch_add(draws, std::memory_order_relaxed);
    CC::Fallback(CC::Pass::GBufferMode1, why);
    CC::NoteCoverage(CC::Pass::GBufferMode1, C8M1Slot, draws, false, 0);
}
void C8M1Setup(C8ZRun& run) {
    run.family = Core::C8::Pass::GBufferMode1;
    run.stats = &C8M1Z();
    run.vertex_input = true;
    run.per_draw_legacy = true;
    run.oc_site_indexed = run.oc_site_indirect = GBufferIndexedSite;
}
void C8M1Target(Target& t, C8ZRun& run) {
    t.indexed_site = GBufferIndexedSite;
    t.indirect_site = GBufferIndirectSite;
    t.indexed_a4 = 0;
    t.c8_z = &run;
    t.c8_z_fn = &C8ZHook;
}

/// C8l: the mode 1 list `plan` (Ok, mode 1) under the family. True: the list ran here, GenerateGBuffer included (the generator's counters are the caller's);
/// false: a fallback before anything was done (counted; the caller runs GenerateGBuffer as usual).
bool C8M1Pass(const GPlan& plan) {
    namespace CC = Core::C8;
    namespace G = Core::Vkb::Graphics;
    C8ZState& z = C8M1Z();
    constexpr u32 slot = C8M1Slot;
    const u64 planned = plan.steps.size();
    const auto decline = [&](const char* why) {
        C8M1Decline(why, planned);
        return false;
    };
    if (z.disabled.load(std::memory_order_relaxed)) {
        return decline("family_disabled");
    }
    if (!CC::Live()) {
        return decline("live_off");
    }
    if (plan.steps.empty()) {
        return decline(CC::Reason::EmptyView);
    }
    CC::NoteAdapter(CC::Pass::GBufferMode1, CC::AdapterKind::ViewLookup); // (the scan's FUN_01c59060 for ctx + 0xb60, once per list, as the loop's; C8d's adapter)
    const u64 ctx = plan.ctx;
    // the decision: GenerateGBuffer dry over a copy of the context
    thread_local std::vector<u8> copy;
    copy.resize(C8ZCtxBytes);
    std::memcpy(copy.data(), reinterpret_cast<const void*>(ctx), C8ZCtxBytes);
    C8ZRun& dry = t_c8_m1_dry;
    dry.Reset(0, slot);
    C8M1Setup(dry);
    bool dry_unmodelled = false;
    z.decision_runs.fetch_add(1, std::memory_order_relaxed);
    {
        struct A {
            const GPlan* plan;
            C8ZRun* run;
            u8* base;
            bool unmodelled;
        } a{&plan, &dry, copy.data(), false};
        const bool was_worker = t_par_worker;
        t_par_worker = true; // (HandleLookup's worker rule: no engine call)
        t_par_lookup_failed = false;
        const bool ok = NativeDraw::GuardedCall(
            [](void* p) {
                auto* a = static_cast<A*>(p);
                Target t;
                t.live = false;
                t.base = a->base;
                t.c8_model_rs = true;
                C8M1Target(t, *a->run);
                GenerateGBuffer(t, *a->plan, a->plan->flags);
                a->unmodelled = t.c8_unmodelled;
            },
            &a);
        dry_unmodelled = a.unmodelled;
        const bool lookup_failed = t_par_lookup_failed;
        t_par_worker = was_worker;
        t_par_lookup_failed = false;
        if (!ok) {
            z.decision_faults.fetch_add(1, std::memory_order_relaxed);
            return decline("decision_fault");
        }
        if (lookup_failed) {
            z.decision_lookup_pending.fetch_add(1, std::memory_order_relaxed);
            return decline("lookup_pending");
        }
    }
    if (dry.why != nullptr) {
        return decline(dry.why);
    }
    if (dry.count == 0) {
        return decline(CC::Reason::EmptyView);
    }
    const auto adapters = [&](const Target& live) {
        CC::NoteAdapter(CC::Pass::GBufferMode1, CC::AdapterKind::ResourceSet, live.engine_rs);
        CC::NoteAdapter(CC::Pass::GBufferMode1, CC::AdapterKind::SpecialTable, live.special_table); // (C8 special entries)
        CC::NoteAdapter(CC::Pass::GBufferMode1, CC::AdapterKind::FrameRing, live.native_rs);
        z.adapter_engine_rs.fetch_add(live.engine_rs, std::memory_order_relaxed);
        z.native_rs.fetch_add(live.native_rs, std::memory_order_relaxed);
    };
    if (CC::PilotOn(CC::Pass::GBufferMode1)) {
        for (u32 i = 0; i < dry.count; ++i) {
            G::NativeWhy w{};
            if (!G::CanDrawNative(dry.draws[i].desc, &w)) {
                z.refusals[slot][static_cast<u32>(w)].fetch_add(1, std::memory_order_relaxed);
                // (C8g's rule: a missing variant, or any refusal of a dry run that could not model a leaf, is decided at the live draws)
                if (w == G::NativeWhy::VariantMissing || dry_unmodelled) {
                    break;
                }
                return decline(C8WhyName(w));
            }
        }
        C8ZRun& run = t_c8_m1_live;
        run.Reset(1, slot);
        C8M1Setup(run);
        {
            std::array<u64, 7> rtv{};
            const u32 rtv_count = std::min<u32>(R<u32>(ctx + 0x4484), 7);
            for (u32 i = 0; i < rtv_count; ++i) {
                rtv[i] = R<u64>(ctx + 0x4488 + i * 8);
            }
            NativeDraw::TargetSideEffects(rtv_count, rtv.data(), R<u64>(ctx + 0x44d0), R<u32>(ctx + 0x47ac));
        }
        const u64 captured_before = Core::NativeDraw::ThreadCapturedDraws();
        Target live;
        live.live = true;
        live.base = reinterpret_cast<u8*>(ctx);
        C8M1Target(live, run);
        Timed(CallId::PassGBuffer, [&] { GenerateGBuffer(live, plan, plan.flags); });
        const u64 captured = Core::NativeDraw::ThreadCapturedDraws() - captured_before;
        z.view_draws[slot].fetch_add(planned, std::memory_order_relaxed);
        CC::Count(CC::Pass::GBufferMode1, CC::Counter::ViewsAttempted);
        z.view_attempts[slot].fetch_add(1, std::memory_order_relaxed);
        if (run.emitted == 0) {
            z.refused_at_draw.fetch_add(1, std::memory_order_relaxed);
            CC::Fallback(CC::Pass::GBufferMode1, run.why != nullptr ? run.why : "vkb_refused_at_draw");
            CC::NoteCoverage(CC::Pass::GBufferMode1, slot, planned, false, 0);
            if (captured != 0) {
                CC::NoteLegacy(CC::Pass::GBufferMode1, CC::LegacyKind::Recapture, captured, CC::LegacyScope::Fallback);
            }
            return true;
        }
        if (captured != 0) {
            CC::NoteLegacy(CC::Pass::GBufferMode1, CC::LegacyKind::Recapture, captured, CC::LegacyScope::NativeInstance); // (a legacy tail, or a leak)
        }
        if (run.legacy != 0) {
            z.tail_passes.fetch_add(1, std::memory_order_relaxed);
            z.tail_draws.fetch_add(run.legacy, std::memory_order_relaxed);
        }
        adapters(live);
        z.native_draws.fetch_add(run.emitted, std::memory_order_relaxed);
        z.image_skips.fetch_add(run.image_skips, std::memory_order_relaxed);
        z.view_native_draws[slot].fetch_add(run.emitted, std::memory_order_relaxed);
        CC::Count(CC::Pass::GBufferMode1, CC::Counter::ViewsEligible);
        CC::Count(CC::Pass::GBufferMode1, CC::Counter::DrawsNative, run.emitted);
        if (run.failed) {
            z.submit_failed.fetch_add(1, std::memory_order_relaxed);
            z.disabled.store(true, std::memory_order_relaxed);
            std::scoped_lock lock{z.mutex};
            ++z.drops[run.drop_name != nullptr ? run.drop_name : "other"];
        } else if (run.legacy == 0) {
            z.native_passes.fetch_add(1, std::memory_order_relaxed);
            z.view_native[slot].fetch_add(1, std::memory_order_relaxed);
            CC::Count(CC::Pass::GBufferMode1, CC::Counter::ViewsExecutedNative);
        }
        CC::NoteCoverage(CC::Pass::GBufferMode1, slot, planned, true, run.emitted);
        return true;
    }
    // Verify (outcheck included)
    for (u32 i = 0; i < dry.count; ++i) {
        G::NativeWhy w{};
        if (!G::CanDrawNative(dry.draws[i].desc, &w)) {
            z.refusals[slot][static_cast<u32>(w)].fetch_add(1, std::memory_order_relaxed); // (diagnostic: the reference may make the variant)
        }
    }
    const CC::PassIdentity id{.pass = CC::Pass::GBufferMode1, .image = 0, .epoch = 0, .frame = z.seq.fetch_add(1, std::memory_order_relaxed), .view = slot, .pass_index = 0};
    CC::PassRecord ref;
    ref.id = id;
    C8ZRun& run = t_c8_m1_live;
    run.Reset(2, slot);
    C8M1Setup(run);
    run.ref = &ref;
    run.ref_out.id = id;
    run.cand_out.id = id;
    run.scratch.resize(C8ZCtxBytes);
    bool oc_control = false;
    Core::Vkb::Stream::Outcheck::Check* const oc = CC::OutcheckOn(CC::Pass::GBufferMode1) ? C8ZOutcheckBegin(ctx, id, oc_control, z) : nullptr;
    if (oc != nullptr) {
        run.freeze = true;
        run.renamed.push_back(R<u64>(plan.render_device + 0x2910 + 0xef0)); // the resource set's buffer (UpdateSubresource per primitive)
    }
    Target live;
    live.live = true;
    live.base = reinterpret_cast<u8*>(ctx);
    C8M1Target(live, run);
    {
        struct SinkScope {
            explicit SinkScope(CC::PassRecord* r) { G::SetReferenceSink(r); }
            ~SinkScope() { G::SetReferenceSink(nullptr); }
        } sink_scope{&ref};
        Timed(CallId::PassGBuffer, [&] { GenerateGBuffer(live, plan, plan.flags); });
    }
    if (oc != nullptr) {
        C8ZOutcheckNative(run, oc, oc_control);
    }
    z.view_draws[slot].fetch_add(planned, std::memory_order_relaxed);
    CC::Count(CC::Pass::GBufferMode1, CC::Counter::ViewsAttempted);
    z.view_attempts[slot].fetch_add(1, std::memory_order_relaxed);
    bool same_steps = dry.count == run.count;
    for (u32 i = 0; same_steps && i < run.count; ++i) {
        same_steps = dry.draws[i].step == run.draws[i].step;
    }
    if (!same_steps) {
        z.decision_steps_differ.fetch_add(1, std::memory_order_relaxed);
    }
    z.ref_issued.fetch_add(run.count, std::memory_order_relaxed);
    z.ref_captured.fetch_add(run.captured, std::memory_order_relaxed);
    CC::Count(CC::Pass::GBufferMode1, CC::Counter::DrawsReference, run.count);
    if (run.captured != ref.draws.size()) {
        run.unresolved = true;
    }
    run.ref_out.unresolved = run.unresolved;
    run.cand_out.unresolved = run.unresolved;
    const bool described_all = run.described_all;
    const u32 count = run.count;
    CC::Submit(CC::Side::Reference, std::move(run.ref_out));
    CC::Submit(CC::Side::Candidate, std::move(run.cand_out));
    if (described_all) {
        CC::Count(CC::Pass::GBufferMode1, CC::Counter::ViewsEligible);
        CC::Count(CC::Pass::GBufferMode1, CC::Counter::DrawsNative, count);
        z.view_native[slot].fetch_add(1, std::memory_order_relaxed);
        z.view_native_draws[slot].fetch_add(count, std::memory_order_relaxed);
        CC::NoteCoverage(CC::Pass::GBufferMode1, slot, planned, true, count);
    } else {
        CC::Fallback(CC::Pass::GBufferMode1, "vkb_describe_refused");
        CC::NoteCoverage(CC::Pass::GBufferMode1, slot, planned, false, 0);
    }
    return true;
}

nlohmann::json C8M1Report() {
    const auto v = [](const std::atomic<u64>& a) { return a.load(std::memory_order_relaxed); };
    nlohmann::json out = C8ZReportOf(C8M1Z());
    GMode1Stats& m = GM1();
    out["generator"] = {{"enabled", GenMode1On()}, {"passes", v(m.passes)}, {"generated", v(m.generated)}, {"draws", v(m.draws)},
                        {"pair_batches", v(m.pair_batches)}, {"vertex_buffer_batches", v(m.vb_batches)}, {"skipped_batches_no_skinned_stream", v(m.skipped_batches)},
                        {"group_tail_batches", v(m.tail_batches)}};
    std::scoped_lock lock{m.mutex};
    out["port_proof"] = {{"enabled", GenMode1Check()}, {"outcheck_view", Hex64(GenMode1ProofView)}, {"seen", v(m.proof_seen)}, {"checks", v(m.proof_checks)},
                         {"skipped", v(m.proof_skipped)}, {"ctx_written_equal", v(m.proof_ctx_equal)}, {"ctx_written_differs", v(m.proof_ctx_differs)},
                         {"ctx_full_differs", v(m.proof_full_differs)}, {"device_counters_differ", v(m.proof_counters_differ)},
                         {"ctx_written_first_differs_by_offset", m.proof_written_differs}, {"ctx_full_first_differs_by_offset", m.proof_full_first_differs}};
    return out;
}

/// W4 port proof (TLG_GEN_MODE1=check; c8l-mode1-contract.md §5): on a sampled mode 1 list (the first 8, then every TLG_C8_OUTCHECK_EVERY-th), both loops run
/// in the same frame into the same targets: the targets saved (S0), the engine's loop (R), the targets back, the context words the generator writes put back
/// as they were before the loop (the shader slots keep their reference counts; the device's draw counters + 0x10 / + 0x14 too), the generator (N). The
/// outcheck compares R and N (Meta.view 0x206b8); here the context both leave: over the words the generator writes (`proof_ctx_*`) and over the whole context
/// above + 0x40 (`proof_full_differs`: includes the draw path's words, which differ only if the draws differ). The draw counters at + 0x30 / + 0x38 run on
/// (both loops' draws are real). True: the list ran here (twice); false: not sampled or not possible (the caller generates as usual).
bool GenMode1Proof(const GPlan& plan, u64 original_loop, u64 mode, u64 list, u64 args, u64 flags, u64 query_mode, u64 param7) {
    namespace O = Core::Vkb::Stream::Outcheck;
    GMode1Stats& m = GM1();
    const u64 seen = m.proof_seen.fetch_add(1, std::memory_order_relaxed);
    if (seen >= 8 && seen % C8OC().every != 0) {
        return false;
    }
    const u64 ctx = plan.ctx, rd = plan.render_device;
    thread_local std::vector<u8> before, after, dry;
    before.resize(C8ZCtxBytes);
    after.resize(C8ZCtxBytes);
    std::memcpy(before.data(), reinterpret_cast<const void*>(ctx), C8ZCtxBytes);
    dry = before;
    // the words the generator writes: its dry run over a copy, as logged (the resource set as the native leaf binds it)
    std::vector<std::pair<u32, u32>> written;
    {
        struct A {
            const GPlan* plan;
            u8* base;
            std::vector<std::pair<u32, u32>>* written;
            bool unmodelled;
        } a{&plan, dry.data(), &written, false};
        const bool was_worker = t_par_worker;
        t_par_worker = true;
        t_par_lookup_failed = false;
        const bool ok = NativeDraw::GuardedCall(
            [](void* p) {
                auto* a = static_cast<A*>(p);
                Target t;
                t.live = false;
                t.base = a->base;
                t.c8_model_rs = true;
                t.indexed_site = GBufferIndexedSite;
                t.indirect_site = GBufferIndirectSite;
                t.indexed_a4 = 0;
                GenerateGBuffer(t, *a->plan, a->plan->flags);
                a->unmodelled = t.c8_unmodelled;
                for (size_t at = 0; at + 8 <= t.arena.size();) {
                    u32 offset = 0, size = 0;
                    std::memcpy(&offset, t.arena.data() + at, 4);
                    std::memcpy(&size, t.arena.data() + at + 4, 4);
                    const u32 n = size & ~OrMask;
                    a->written->push_back({offset, n});
                    at += 8 + n;
                }
            },
            &a);
        const bool lookup_failed = t_par_lookup_failed;
        t_par_worker = was_worker;
        t_par_lookup_failed = false;
        if (!ok || lookup_failed || a.unmodelled) {
            m.proof_skipped.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
    }
    std::array<O::Target, 9> targets{};
    u32 n = 0;
    const auto add = [&](u64 object, bool depth) {
        if (object == 0) {
            return;
        }
        const u64 view_id = R<u64>(object + 0x10);
        for (u32 i = 0; i < n; ++i) {
            if (targets[i].view_id == view_id) {
                return;
            }
        }
        targets[n++] = {.view_id = view_id, .depth = depth};
    };
    const u32 rtv_count = std::min<u32>(R<u32>(ctx + 0x4484), 7);
    for (u32 i = 0; i < rtv_count; ++i) {
        add(R<u64>(ctx + 0x4488 + i * 8), false);
    }
    add(R<u64>(ctx + 0x130e0), false);
    add(R<u64>(ctx + 0x44d0), true);
    if (n == 0) {
        m.proof_skipped.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    const O::Meta meta{.frame = Core::DebugServer::PresentCount(), .view = GenMode1ProofView, .seq = seen, .control = false};
    const char* why = nullptr;
    O::Check* const check = O::Begin(std::span<const O::Target>{targets.data(), n}, meta, why);
    if (check == nullptr) {
        m.proof_skipped.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    const s32 d10 = R<s32>(rd + 0x10), d14 = R<s32>(rd + 0x14);
    using Loop = void(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64, u64, u64);
    reinterpret_cast<Loop>(original_loop)(rd, mode, list, args, flags, query_mode, param7); // R
    O::Reference(check);
    std::memcpy(after.data(), reinterpret_cast<const void*>(ctx), C8ZCtxBytes);
    const s32 e10 = R<s32>(rd + 0x10), e14 = R<s32>(rd + 0x14);
    // the generator's words back as the loop found them; the shader slots move their references with them (ScanGBuffer declined a pass whose slot shader had a
    // single reference, so the shaders the loop released are still alive)
    for (const auto& [offset, size] : written) {
        if (u64{offset} + size <= C8ZCtxBytes) {
            std::memcpy(reinterpret_cast<void*>(ctx + offset), before.data() + offset, size);
        }
    }
    for (const u32 slot : {0x4698u, 0x4690u}) {
        u64 held = 0, now = 0;
        std::memcpy(&held, after.data() + slot, 8);
        now = R<u64>(ctx + slot);
        if (now == held) {
            continue;
        }
        if (now != 0) {
            reinterpret_cast<std::atomic<s64>*>(now + 8)->fetch_add(1);
        }
        if (held != 0 && reinterpret_cast<std::atomic<s64>*>(held + 8)->fetch_sub(1) == 1) {
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(R<u64>(R<u64>(held) + 0x10))(held);
        }
    }
    W<s32>(rd + 0x10, d10);
    W<s32>(rd + 0x14, d14);
    Target live;
    live.live = true;
    live.base = reinterpret_cast<u8*>(ctx);
    live.indexed_site = GBufferIndexedSite;
    live.indirect_site = GBufferIndirectSite;
    live.indexed_a4 = 0;
    Timed(CallId::PassGBuffer, [&] { GenerateGBuffer(live, plan, plan.flags); }); // N
    O::Finish(check);
    m.proof_checks.fetch_add(1, std::memory_order_relaxed);
    if (R<s32>(rd + 0x10) != e10 || R<s32>(rd + 0x14) != e14) {
        m.proof_counters_differ.fetch_add(1, std::memory_order_relaxed);
    }
    const u8* now = reinterpret_cast<const u8*>(ctx);
    u32 first_written = ~0u;
    for (const auto& [offset, size] : written) {
        if (u64{offset} + size <= C8ZCtxBytes && std::memcmp(now + offset, after.data() + offset, size) != 0) {
            first_written = std::min(first_written, offset);
        }
    }
    u32 first_full = ~0u;
    for (u32 at = 0x40; at + 4 <= C8ZCtxBytes; at += 4) {
        if (std::memcmp(now + at, after.data() + at, 4) != 0) {
            first_full = at;
            break;
        }
    }
    (first_written == ~0u ? m.proof_ctx_equal : m.proof_ctx_differs).fetch_add(1, std::memory_order_relaxed);
    m.proof_full_differs.fetch_add(first_full != ~0u ? 1 : 0, std::memory_order_relaxed);
    if (first_written != ~0u || first_full != ~0u) {
        std::scoped_lock lock{m.mutex};
        if (first_written != ~0u && (m.proof_written_differs.size() < 64 || m.proof_written_differs.contains(first_written))) {
            ++m.proof_written_differs[first_written];
        }
        if (first_full != ~0u && (m.proof_full_first_differs.size() < 64 || m.proof_full_first_differs.contains(first_full))) {
            ++m.proof_full_first_differs[first_full];
        }
    }
    return true;
}

// ------------------------------------------------------------------------------------------------------------------------------- C8j: the fullscreen post draws
// C8j (native plan/c8/c8j-post-contract.md; TLG_C8_PASSES=post with TLG_C8_MODE=verify|outcheck|pilot; default off, not in `all`): the port's own post effects
// (native_render_scene.cpp: S20 TemporalResolve, S24 Smaa) call C8PostBegin / C8PostDraw / C8PostEnd around their DrawVertices calls. Their state setup stays
// the port's (context words, its SetShader with reference counts, the engine's variant cache 0x01c8ffd0, UpdateSubresource of the SMAA constants, the render
// target clears: counted adapters), so the context the later passes find is the legacy one by construction; each auto draw changes hands through the Z
// family's hook (C8ZHook with hook kind 3: an auto draw). Identity {Post, seq, effect, 0}, ordinals in draw order; coverage kind = the effect.
//   pilot     per draw: C8ZDesc from the live context, DrawNative, DrawContextEffects (kind 1). The first draw refused: the whole instance legacy (nothing
//             native yet); a later one: that draw legacy (per_draw_legacy).
//   verify    per draw: the hook's in-step description, the legacy DrawVertices with the reference sink, DescribeNative after it, the boundary (the copy with
//             the candidate's draw effects against the live context, every byte; stamps). Records submitted at C8PostEnd.
//   outcheck  per draw (a sampled draw of a verify instance): its colour targets saved before the reference draw; after it R, S0 back, the native draw (A/A:
//             the legacy DrawVertices again), N; reported under Meta.view = the effect (| C8OutcheckAAView for A/A). The draw is redrawn before the
//             effect's next state change, so both read the same inputs: for S20 the history it reads (V9 + 0x14c0 [index]) is not the one it writes
//             (+ 0x14d0 [index ^ 1]) and the index flips only after the draw; for SMAA T2x the previous frame's edges (S + 0x90 [index]) are read, this
//             frame's (k) written, and S + 0xa0 flips at the end. The frame keeps one history: the redraw's output (N) is what stays in the targets.

struct C8PostInstance {
    bool on{false}, verify{false};
    u32 effect{0};
    Core::C8::PassIdentity id{};
    Core::C8::PassRecord ref;
    u64 captured_before{0};
};
thread_local C8PostInstance t_c8_post;
thread_local C8ZRun t_c8_post_run;
C8ZState& C8PZ() {
    static C8ZState state;
    return state;
}

bool C8PostBeginImpl(u32 effect) {
    namespace CC = Core::C8;
    C8PostInstance& in = t_c8_post;
    in.on = false;
    if (!CC::PassOn(CC::Pass::Post)) {
        return false;
    }
    C8ZState& z = C8PZ();
    const u32 slot = effect & 15;
    CC::Count(CC::Pass::Post, CC::Counter::ViewsAttempted);
    z.view_attempts[slot].fetch_add(1, std::memory_order_relaxed);
    const char* why = z.disabled.load(std::memory_order_relaxed) ? "family_disabled" : !CC::Live() ? "live_off" : nullptr;
    if (why != nullptr) {
        CC::Fallback(CC::Pass::Post, why);
        CC::NoteCoverage(CC::Pass::Post, slot, 0, false, 0);
        return false;
    }
    C8ZRun& run = t_c8_post_run;
    in.verify = !CC::PilotOn(CC::Pass::Post);
    run.Reset(in.verify ? 2 : 1, effect);
    run.family = CC::Pass::Post;
    run.stats = &z;
    run.vertex_input = effect == C8PostParticles || effect == C8PostElectricity; // (C8o: these draws read vertex buffer 0 through the input layout)
    run.per_draw_legacy = true;
    in.effect = effect;
    in.on = true;
    in.captured_before = Core::NativeDraw::ThreadCapturedDraws();
    if (in.verify) {
        in.id = {.pass = CC::Pass::Post, .image = 0, .epoch = 0, .frame = z.seq.fetch_add(1, std::memory_order_relaxed), .view = effect, .pass_index = 0};
        in.ref = CC::PassRecord{};
        in.ref.id = in.id;
        run.ref = &in.ref;
        run.ref_out.id = in.id;
        run.cand_out.id = in.id;
        run.scratch.resize(C8ZCtxBytes);
    }
    return true;
}

void C8PostAdapterImpl(u32 kind, u64 n) {
    namespace CC = Core::C8;
    if (!t_c8_post.on || n == 0) {
        return;
    }
    static constexpr CC::AdapterKind kinds[] = {CC::AdapterKind::VariantCache, CC::AdapterKind::UpdateSubresource, CC::AdapterKind::ClearRtv,
                                                CC::AdapterKind::TextureLookup}; // (C8o: 3, the particle draw's texture lookup)
    if (kind < std::size(kinds)) {
        CC::NoteAdapter(CC::Pass::Post, kinds[kind], n);
    }
}

void C8PostDrawImpl(u64 ctx, u32 count, u32 first, u64 site_ghidra, u64 draw_function) {
    namespace CC = Core::C8;
    namespace G = Core::Vkb::Graphics;
    using DrawFn = void(PS4_SYSV_ABI*)(u64, u32, u32);
    const auto legacy = [&] { reinterpret_cast<DrawFn>(draw_function)(ctx, count, first); };
    C8PostInstance& in = t_c8_post;
    if (!in.on) {
        legacy();
        return;
    }
    C8ZRun& run = t_c8_post_run;
    C8ZState& z = C8PZ();
    Target t;
    t.live = true;
    t.base = reinterpret_cast<u8*>(ctx);
    t.indexed_site = t.indirect_site = site_ghidra;
    t.c8_step = run.role == 2 ? run.count : run.emitted + run.legacy;
    if (!in.verify) {
        if (!run.native_off) { // the targets' flags and stamp, as the captured path's first draw with these targets leaves them (idempotent; A7's begin)
            std::array<u64, 7> rtv{};
            const u32 rtv_count = std::min<u32>(R<u32>(ctx + 0x4484), 7);
            for (u32 i = 0; i < rtv_count; ++i) {
                rtv[i] = R<u64>(ctx + 0x4488 + i * 8);
            }
            NativeDraw::TargetSideEffects(rtv_count, rtv.data(), R<u64>(ctx + 0x44d0), R<u32>(ctx + 0x47ac));
        }
        if (!C8ZHook(&run, t, 0, 3, count, first, 0)) {
            legacy(); // (refused: the legacy draw)
        }
        return;
    }
    // verify: the outcheck of this draw is decided before the reference draw (its targets are the ones bound now)
    bool oc_control = false;
    const bool aa = C8OC().aa;
    Core::Vkb::Stream::Outcheck::Check* oc = nullptr;
    (void)C8ZHook(&run, t, 0, 3, count, first, 0); // (the candidate's description and draw effects over a copy)
    if (CC::OutcheckOn(CC::Pass::Post)) {
        // C8m: a draw that hands work to the AA / frame generation / HDR output from its job (the game's SMAA edge weights: cleared instead of drawn while
        // our AA runs or with AA off; the final quad: the upscale) is not redrawn: the redraw (native, or A/A's legacy) would run the hand-over twice. Left
        // to verify; unknown (no variant yet) is left out too. Decided before Begin, so nothing is saved or restored around it.
        const C8ZDraw& d0 = run.draws[run.count];
        const int h = d0.built ? G::HandOverDraw(d0.desc) : -1;
        if (h != 0) {
            (h > 0 ? z.oc_handover_skipped : z.oc_handover_unknown).fetch_add(1, std::memory_order_relaxed);
            Core::Vkb::Stream::Outcheck::Skip(h > 0 ? "hand_over_draw" : "hand_over_unknown");
        } else {
            CC::PassIdentity oc_id = in.id;
            oc_id.view = in.effect | (std::min<u32>(run.count, 15) << 4) | (aa ? C8OutcheckAAView : 0); // (rev3: keyed by effect and draw step, so each SMAA step has its own evidence)
            oc = C8ZOutcheckBegin(ctx, oc_id, oc_control, z);
        }
    }
    {
        struct SinkScope {
            explicit SinkScope(CC::PassRecord* r) { G::SetReferenceSink(r); }
            ~SinkScope() { G::SetReferenceSink(nullptr); }
        } sink_scope{&in.ref};
        legacy();
    }
    (void)C8ZHook(&run, t, 1, 3, count, first, 0); // (DescribeNative, the pair, the boundary)
    if (oc != nullptr) {
        namespace O = Core::Vkb::Stream::Outcheck;
        O::Reference(oc);
        const C8ZDraw& d = run.draws[run.count - 1];
        const char kind = C8OC().control_kind;
        if (aa) {
            legacy(); // (the A/A control: the legacy draw again; its context draw counters count twice)
            O::Finish(oc);
        } else if (!d.built) {
            z.oc_aborted.fetch_add(1, std::memory_order_relaxed);
            O::Abort(oc, "not_described");
        } else if (oc_control && (kind == '2' || kind == '3')) {
            O::Finish(oc); // (the drop control: no native draw; rev3: for a one-draw check "drop the middle draw" drops that draw)
        } else if (![&] {
                       const G::Site site{.ghidra = site_ghidra, .family = static_cast<u8>(CC::Pass::Post)};
                       G::DrawDesc& dd = run.draws[run.count - 1].desc;
                       bool drawn = G::DrawNative(dd, site);
                       G::NativeWhy w{};
                       if (!drawn && !G::CanDrawNative(dd, &w) && w == G::NativeWhy::ObjectStale && C8ZRefreshStale(z, dd, 2)) { // (C8m)
                           drawn = G::DrawNative(dd, site);
                           z.stale_retry_ok[2].fetch_add(drawn ? 1 : 0, std::memory_order_relaxed);
                       }
                       return drawn;
                   }() ||
                   G::LastNativeDrop() == G::NativeDrop::Other) {
            z.oc_aborted.fetch_add(1, std::memory_order_relaxed);
            O::Abort(oc, "native_failed");
        } else {
            z.oc_native_draws.fetch_add(1, std::memory_order_relaxed);
            z.oc_native_passes.fetch_add(1, std::memory_order_relaxed);
            O::Finish(oc);
        }
    }
}

void C8PostEndImpl() {
    namespace CC = Core::C8;
    C8PostInstance& in = t_c8_post;
    if (!in.on) {
        return;
    }
    in.on = false;
    C8ZRun& run = t_c8_post_run;
    C8ZState& z = C8PZ();
    const u32 slot = in.effect & 15;
    const u64 captured = Core::NativeDraw::ThreadCapturedDraws() - in.captured_before;
    if (!in.verify) {
        const u32 draws = run.emitted + run.legacy;
        z.view_draws[slot].fetch_add(draws, std::memory_order_relaxed);
        if (run.emitted == 0) {
            z.refused_at_draw.fetch_add(draws != 0 ? 1 : 0, std::memory_order_relaxed);
            CC::Fallback(CC::Pass::Post, run.why != nullptr ? run.why : draws == 0 ? CC::Reason::EmptyView : "vkb_refused_at_draw");
            CC::NoteCoverage(CC::Pass::Post, slot, draws, false, 0);
            if (captured != 0) {
                CC::NoteLegacy(CC::Pass::Post, CC::LegacyKind::Recapture, captured, CC::LegacyScope::Fallback);
            }
            return;
        }
        if (captured != 0) {
            CC::NoteLegacy(CC::Pass::Post, CC::LegacyKind::Recapture, captured, CC::LegacyScope::NativeInstance); // (a draw left legacy, or a leak)
        }
        if (run.legacy != 0) {
            z.tail_passes.fetch_add(1, std::memory_order_relaxed);
            z.tail_draws.fetch_add(run.legacy, std::memory_order_relaxed);
        }
        z.native_draws.fetch_add(run.emitted, std::memory_order_relaxed);
        z.image_skips.fetch_add(run.image_skips, std::memory_order_relaxed);
        z.view_native_draws[slot].fetch_add(run.emitted, std::memory_order_relaxed);
        CC::Count(CC::Pass::Post, CC::Counter::ViewsEligible);
        CC::Count(CC::Pass::Post, CC::Counter::DrawsNative, run.emitted);
        if (run.failed) {
            z.submit_failed.fetch_add(1, std::memory_order_relaxed);
            z.disabled.store(true, std::memory_order_relaxed);
            std::scoped_lock lock{z.mutex};
            ++z.drops[run.drop_name != nullptr ? run.drop_name : "other"];
        } else if (run.legacy == 0) {
            z.native_passes.fetch_add(1, std::memory_order_relaxed);
            z.view_native[slot].fetch_add(1, std::memory_order_relaxed);
            CC::Count(CC::Pass::Post, CC::Counter::ViewsExecutedNative);
        }
        CC::NoteCoverage(CC::Pass::Post, slot, draws, true, run.emitted);
        return;
    }
    z.view_draws[slot].fetch_add(run.count, std::memory_order_relaxed);
    z.ref_issued.fetch_add(run.count, std::memory_order_relaxed);
    z.ref_captured.fetch_add(run.captured, std::memory_order_relaxed);
    CC::Count(CC::Pass::Post, CC::Counter::DrawsReference, run.count);
    if (run.captured != in.ref.draws.size()) {
        run.unresolved = true;
    }
    run.ref_out.unresolved = run.unresolved;
    run.cand_out.unresolved = run.unresolved;
    const bool described_all = run.described_all && run.count != 0;
    const u32 count = run.count;
    CC::Submit(CC::Side::Reference, std::move(run.ref_out));
    CC::Submit(CC::Side::Candidate, std::move(run.cand_out));
    if (described_all) {
        CC::Count(CC::Pass::Post, CC::Counter::ViewsEligible);
        CC::Count(CC::Pass::Post, CC::Counter::DrawsNative, count);
        z.view_native[slot].fetch_add(1, std::memory_order_relaxed);
        z.view_native_draws[slot].fetch_add(count, std::memory_order_relaxed);
        CC::NoteCoverage(CC::Pass::Post, slot, count, true, count);
    } else {
        CC::Fallback(CC::Pass::Post, count == 0 ? CC::Reason::EmptyView : "vkb_describe_refused");
        CC::NoteCoverage(CC::Pass::Post, slot, count, false, 0);
    }
}

// C8o: the item verify of a ported auto draw (native_zpass_gen.h C8ItemVerifyAutoDraw)
struct C8ItemVerifyStats {
    std::atomic<u64> instances{0}, paired{0}, describe_refused{0}, reference_not_one{0};
    std::mutex mutex;
    std::map<std::string, u64> refused_by; // why the port's image was not described
};
C8ItemVerifyStats& C8ItemV() {
    static C8ItemVerifyStats stats;
    return stats;
}
void C8ItemVerifyAutoDrawImpl(u32 effect, const u8* at_draw, u32 count, u64 site_ghidra, void (*engine)(void*), void* arg) {
    namespace CC = Core::C8;
    namespace G = Core::Vkb::Graphics;
    if (!CC::VerifyOn(CC::Pass::Post) || CC::PilotOn(CC::Pass::Post) || !CC::Live()) {
        engine(arg);
        return;
    }
    C8ZState& z = C8PZ();
    C8ItemVerifyStats& v = C8ItemV();
    const u32 view = effect | 0x100u;
    const CC::PassIdentity id{.pass = CC::Pass::Post, .image = 0, .epoch = 0, .frame = z.seq.fetch_add(1, std::memory_order_relaxed), .view = view, .pass_index = 0};
    CC::PassRecord ref;
    ref.id = id;
    {
        struct SinkScope {
            explicit SinkScope(CC::PassRecord* r) { G::SetReferenceSink(r); }
            ~SinkScope() { G::SetReferenceSink(nullptr); }
        } sink_scope{&ref};
        engine(arg); // (the reference; its draw makes what the description needs first: the fetch shader of the layout)
    }
    v.instances.fetch_add(1, std::memory_order_relaxed);
    CC::Count(CC::Pass::Post, CC::Counter::ViewsAttempted);
    thread_local C8ZRun run;
    run.Reset(0, effect);
    run.family = CC::Pass::Post;
    run.stats = &z;
    run.vertex_input = true;
    thread_local G::DrawDesc dd;
    const char* why = C8ZDesc(reinterpret_cast<u64>(at_draw), 3, count, 0, 0, run, dd);
    thread_local CC::DrawRecord described;
    described = CC::DrawRecord{};
    const bool have = why == nullptr && G::DescribeNative(dd, described);
    if (!have) {
        v.describe_refused.fetch_add(1, std::memory_order_relaxed);
        std::scoped_lock lock{v.mutex};
        ++v.refused_by[why != nullptr ? why : "describe_native"];
    }
    CC::PassRecord ref_out, cand_out;
    ref_out.id = id;
    cand_out.id = id;
    const auto put = [](CC::PassRecord& out, const CC::DrawRecord& src) {
        CC::DrawRecord& r = out.draws.emplace_back(src);
        r.epoch = out.id.epoch;
        r.frame = out.id.frame;
        r.view = out.id.view;
        r.pass_index = out.id.pass_index;
        r.ordinal = static_cast<u32>(out.draws.size() - 1);
    };
    if (ref.draws.size() != 1) {
        v.reference_not_one.fetch_add(1, std::memory_order_relaxed);
    }
    if (have && ref.draws.size() == 1) {
        put(ref_out, ref.draws[0]);
        put(cand_out, described);
        v.paired.fetch_add(1, std::memory_order_relaxed);
    } else {
        ref_out.unresolved = cand_out.unresolved = true;
    }
    (void)site_ghidra; // (the records carry no site: the reference's is the engine's own call 0x01cf22cd)
    CC::Count(CC::Pass::Post, CC::Counter::DrawsReference, ref.draws.size());
    CC::Submit(CC::Side::Reference, std::move(ref_out));
    CC::Submit(CC::Side::Candidate, std::move(cand_out));
}
bool C8ItemVerifyRecordsOnImpl() {
    namespace CC = Core::C8;
    return CC::VerifyOn(CC::Pass::Post) && !CC::PilotOn(CC::Pass::Post) && CC::Live();
}
void C8ItemVerifyDrawsImpl(u32 effect, const Core::C8::PassRecord& ref, const C8ItemDraw* draws, u32 draw_count, const u32 (*words)[3], u32 word_count) {
    namespace CC = Core::C8;
    namespace G = Core::Vkb::Graphics;
    if (!C8ItemVerifyRecordsOnImpl()) {
        return;
    }
    C8ZState& z = C8PZ();
    C8ItemVerifyStats& v = C8ItemV();
    v.instances.fetch_add(1, std::memory_order_relaxed);
    const CC::PassIdentity id{.pass = CC::Pass::Post, .image = 0, .epoch = 0, .frame = z.seq.fetch_add(1, std::memory_order_relaxed), .view = effect | 0x100u,
                              .pass_index = 0};
    CC::Count(CC::Pass::Post, CC::Counter::ViewsAttempted);
    CC::Count(CC::Pass::Post, CC::Counter::DrawsReference, ref.draws.size());
    CC::PassRecord ref_out, cand_out;
    ref_out.id = id;
    cand_out.id = id;
    const auto put = [](CC::PassRecord& out, const CC::DrawRecord& src) {
        CC::DrawRecord& r = out.draws.emplace_back(src);
        r.epoch = out.id.epoch;
        r.frame = out.id.frame;
        r.view = out.id.view;
        r.pass_index = out.id.pass_index;
        r.ordinal = static_cast<u32>(out.draws.size() - 1);
    };
    bool unresolved = ref.draws.size() != draw_count;
    if (unresolved) {
        v.reference_not_one.fetch_add(1, std::memory_order_relaxed); // (here: the reference's draw count is not the candidate's)
    }
    thread_local C8ZRun run;
    thread_local G::DrawDesc dd;
    thread_local CC::DrawRecord described;
    for (u32 i = 0; i < draw_count; ++i) {
        const C8ItemDraw& d = draws[i];
        run.Reset(0, effect);
        run.family = CC::Pass::Post;
        run.stats = &z;
        run.vertex_input = true;
        const char* why = C8ZDesc(reinterpret_cast<u64>(d.at_draw), 3, d.count, d.first, 0, run, dd);
        if (why == nullptr && d.cb_object != 0 && d.cb_bytes != nullptr && d.cb_size != 0) {
            for (G::SlotBinding& b : dd.slots) { // the per-draw renamed constant buffer as the bytes it was given for this draw
                if (b.kind == 3 && b.cb.kind == G::ConstRange::Kind::Engine && b.cb.buffer.object == d.cb_object) {
                    const u32 at = (static_cast<u32>(dd.constants.size()) + 255u) & ~255u;
                    dd.constants.resize(at + d.cb_size);
                    std::memcpy(dd.constants.data() + at, d.cb_bytes, d.cb_size);
                    b.cb = G::ConstRange{.kind = G::ConstRange::Kind::Owned, .offset = at, .size = d.cb_size, .buffer = b.cb.buffer};
                }
            }
        }
        described = CC::DrawRecord{};
        const bool have = why == nullptr && G::DescribeNative(dd, described);
        if (!have) {
            v.describe_refused.fetch_add(1, std::memory_order_relaxed);
            std::scoped_lock lock{v.mutex};
            ++v.refused_by[why != nullptr ? why : "describe_native"];
        }
        if (have && i < ref.draws.size()) {
            put(ref_out, ref.draws[i]);
            put(cand_out, described);
        } else {
            unresolved = true;
        }
    }
    for (u32 k = 0; k < word_count; ++k) {
        const u32 tag = 0x40000000u | 0x3f0000u | (words[k][0] & 0xffffu);
        ref_out.effects.push_back(C8Effect(tag, &words[k][1], 4));
        cand_out.effects.push_back(C8Effect(tag, &words[k][2], 4));
    }
    if (!unresolved) {
        v.paired.fetch_add(1, std::memory_order_relaxed);
    }
    ref_out.unresolved = cand_out.unresolved = unresolved;
    CC::Submit(CC::Side::Reference, std::move(ref_out));
    CC::Submit(CC::Side::Candidate, std::move(cand_out));
}

nlohmann::json C8ItemVerifyReport() {
    C8ItemVerifyStats& v = C8ItemV();
    nlohmann::json by = nlohmann::json::object();
    {
        std::scoped_lock lock{v.mutex};
        for (const auto& [k, n] : v.refused_by) {
            by[k] = n;
        }
    }
    return {{"instances", v.instances.load()}, {"paired", v.paired.load()}, {"describe_refused", v.describe_refused.load()},
            {"describe_refused_by", by}, {"reference_draws_not_one", v.reference_not_one.load()}};
}

// ------------------------------------------------------------------------------------------------------------------------------- the skinning loop (B3)
// FUN_01c93730(skin system S, scene F, async flag): for every skinned object of the scene (the list at F + 0x29e00) one skinning dispatch (CS_Skinning, 24 variants), then, for the objects
// with the normal flag, three more (CS_FixVertexNormal: clear, calculate, normalize). It talks to the device context only through virtual calls that are table writes
// (SetShader: ctx + 0x4670; SetConstantBuffers: ctx + 0x500; SetShaderResources: ctx + 0x1980; SetUnorderedAccessViews: ctx + 0x2098) and UpdateSubresource of its own constant block (S + 0x50),
// plus the dispatches. The generator makes the same table writes, the same constant blocks (compared byte by byte at every dispatch in the verify run), the same dispatches
// (through the dispatch hook, from the loop's own call sites). Decompiled and annotated in documents/tlg/native plan/stages/b3-skinning.md.
constexpr u64 SkinBegin = 0x01c93730, SkinEnd = 0x01c95550; // the loop and the next function
constexpr u64 GlobalDevice = 0x0689eed8;                    // DAT_0689eed8: the render device (the value)
constexpr u64 SkinSiteDispatch = 0x01c94f44, SkinSiteClear = 0x01c951ea, SkinSiteCalculate = 0x01c952f3, SkinSiteNormalize = 0x01c95426;
constexpr u32 SkinBlockOffset = 0x50, SkinBlockBytes = 0x120; // the constant block UpdateSubresource sends from S + 0x50 (the buffer's byte width is checked at the scan)

struct SkinNode {
    u64 node{};
    bool active{false}; // objects 1, 2 and 8 exist: the loop makes bone matrices and a dispatch for it
    u64 rd1{}, rd2{}, rd3{}, rd8{}, rd5{}, rd35{};
    u64 inner1{};
    u64 v20{}, v21{}, v59{}, v60{}, v63{}, v64{}, v65{}, v66{}, v69{}, v180{}, v50{};
    bool has_object4{false}, b70{false}, b74{false}, b75{false};
    u64 v_a0{0}; // SRV 8 (only with the object at +0x108)
    s32 count46{0};
    u32 variant{0};
    bool normals{false};
    u64 normals_rd{0}; // render data of the object at node + 0x20 (pass 3)
};

struct SkinPlan {
    bool scanned{false};
    bool no_work{false};
    std::vector<const char*> reasons;
    u64 device{0}, ctx{0}, system{0}, scene{0}, def{0}, context_global{0};
    u64 camera{0}, camera_object{0}, view{0};
    bool async{false};
    bool run_normals{false};
    std::vector<SkinNode> nodes;
    bool Ok() const { return scanned && reasons.empty(); }
    void Decline(const char* r) {
        for (const char* x : reasons) {
            if (x == r) {
                return;
            }
        }
        reasons.push_back(r);
    }
};

struct SkinScanArgs {
    SkinPlan* plan;
};

void ScanSkin(SkinScanArgs& a) {
    SkinPlan& p = *a.plan;
    p.device = R<u64>(Global(GlobalDevice));
    p.context_global = R<u64>(Global(GlobalContext));
    p.def = R<u64>(R<u64>(p.context_global + 0x38) + 0x20);
    // the graphics device context, or the async compute context (its tables differ: shader + 0x1d10, constant buffers + 0x21f8, shader resources + 0x1d18, unordered access + 0x2118)
    p.ctx = p.async ? R<u64>(R<u64>(p.device + 0x2c8) + 0x30258) : R<u64>(p.device + 0x2d8);
    const u64 first = R<u64>(p.scene + 0x29e00);
    if (first == 0) {
        p.no_work = true;
        p.scanned = true;
        return;
    }
    if (p.ctx == 0) {
        p.Decline("no device context");
        return;
    }
    const u64 S = p.system;
    for (const u32 offset : {0x1d0u, 0x230u, 0x340u, 0x360u, 0x380u}) {
        if (R<u64>(S + offset) == 0) {
            p.Decline("the system's constant buffers are not created");
            return;
        }
    }
    if (R<u32>(R<u64>(S + 0x1d0) + 0x180) < SkinBlockBytes) {
        p.Decline("the constant buffer is smaller than the block");
        return;
    }
    p.camera_object = R<u64>(R<u64>(p.context_global + 0x108) + 0x2c8);
    p.camera = R<u64>(R<u64>(R<u64>(p.context_global + 0x108) + 0x2e0) + 0x2c0);
    if (p.camera == 0 || p.camera_object == 0) {
        p.Decline("no camera");
        return;
    }
    const u64 slot_count = R<u32>(p.scene + 0x29dd0);
    p.view = 0;
    if (slot_count != 0) {
        u64 slot = p.scene + 0x5d0;
        for (u64 k = 1;; ++k) {
            const bool taken = R<s32>(R<u64>(slot + 0x290) + 0x40) != 0;
            if (!taken) {
                p.view = slot;
                break;
            }
            if (slot_count <= k) {
                break;
            }
            slot += 0xa60;
        }
    }
    const auto render_data = [&](u64 object) { return object != 0 ? R<u64>(object + 0x38) : 0ull; };
    const auto zero_or_default = [&](u64 object) { return object == p.def ? 0ull : object != 0 ? R<u64>(object + 0x38) : 0ull; };
    u32 guard = 0;
    for (u64 node = first; node != 0 && guard < 100000; node = R<u64>(node), ++guard) {
        SkinNode n;
        n.node = node;
        const u64 o1 = R<u64>(node + 8), o2 = R<u64>(node + 0x10), o3 = R<u64>(node + 0x18), o4 = R<u64>(node + 0x20), o5 = R<u64>(node + 0x28), o8 = R<u64>(node + 0x40),
                  o35 = R<u64>(node + 0x118);
        if (o1 != 0) {
            n.rd1 = render_data(o1);
            if (n.rd1 == 0) {
                p.Decline("mesh render data not created yet (the skinning loop creates it at first use)");
            }
        }
        if (o1 != 0 && o2 != 0) {
            n.rd2 = render_data(o2);
            if (n.rd2 == 0) {
                p.Decline("mesh render data not created yet (the skinning loop creates it at first use)");
            }
            if (o3 != 0) {
                n.rd3 = render_data(o3);
                if (n.rd3 == 0) {
                    p.Decline("mesh render data not created yet (the skinning loop creates it at first use)");
                }
            }
            if (o8 != 0) {
                n.rd8 = render_data(o8);
                if (n.rd8 == 0) {
                    p.Decline("mesh render data not created yet (the skinning loop creates it at first use)");
                }
            }
        }
        n.active = o1 != 0 && o2 != 0 && o8 != 0;
        if (n.active && !p.reasons.empty()) {
            p.nodes.push_back(n);
            continue;
        }
        if (n.active) {
            if (o5 != 0) {
                n.rd5 = render_data(o5);
                if (n.rd5 == 0) {
                    p.Decline("mesh render data not created yet (the skinning loop creates it at first use)");
                }
            }
            if (o35 != 0) {
                n.rd35 = render_data(o35);
                if (n.rd35 == 0) {
                    p.Decline("mesh render data not created yet (the skinning loop creates it at first use)");
                }
            }
            u64 object4_data = 0;
            if (o4 != 0) {
                object4_data = render_data(o4);
                if (object4_data == 0) {
                    p.Decline("mesh render data not created yet (the skinning loop creates it at first use)");
                }
            }
            if (!p.reasons.empty()) {
                p.nodes.push_back(n);
                continue;
            }
            n.inner1 = R<u64>(n.rd1 + 0x20);
            n.has_object4 = o4 != 0;
            u64 inner4 = 0;
            if (n.has_object4) {
                inner4 = R<u64>(object4_data + 0x20);
                const u32 count = R<u32>(inner4 + 0x68);
                if (count >= 9) {
                    const u64 array = R<u64>(inner4 + 0x60);
                    n.v69 = zero_or_default(R<u64>(array + 0x40));
                    if (count >= 0x24) {
                        n.v180 = zero_or_default(R<u64>(array + 0x118));
                    }
                    if (count >= 0xb) {
                        const u64 x = R<u64>(array + 0x50);
                        n.v50 = (x == p.def || x == 0) ? 0 : R<u64>(x + 0x38);
                    }
                }
            }
            if (n.inner1 == 0 || R<u64>(n.rd2 + 0x20) == 0) {
                p.Decline("render data without its inner object");
                p.nodes.push_back(n);
                continue;
            }
            if (R<u32>(n.inner1 + 0x68) > 0xb) {
                const u64 x = R<u64>(R<u64>(n.inner1 + 0x60) + 0x58);
                n.v63 = zero_or_default(x);
            }
            n.v20 = R<u64>(R<u64>(n.inner1 + 0x48) + 0x38);
            n.v21 = R<u64>(R<u64>(R<u64>(n.rd2 + 0x20) + 0x48) + 0x38);
            n.v59 = n.rd3 != 0 ? R<u64>(R<u64>(R<u64>(n.rd3 + 0x20) + 0x48) + 0x38) : 0;
            if (n.has_object4) {
                n.v66 = R<u64>(R<u64>(inner4 + 0x48) + 0x38);
                const u32 count = R<u32>(inner4 + 0x68);
                if (count >= 0x25) {
                    n.v60 = zero_or_default(R<u64>(R<u64>(inner4 + 0x60) + 0x120));
                    if (count >= 0x26) {
                        const u64 x = R<u64>(R<u64>(inner4 + 0x60) + 0x128);
                        n.v65 = (x == p.def || x == 0) ? 0 : R<u64>(x + 0x38);
                    }
                }
            }
            n.v64 = R<u64>(n.inner1 + 0x58) != 0 ? R<u64>(R<u64>(n.inner1 + 0x58) + 0x38) : 0;
            n.count46 = R<s32>(n.rd8 + 0x40);
            n.b74 = !p.async && R<u64>(node + 0xa0) != 0;
            n.b75 = n.v69 != 0 && R<u64>(n.v69 + 0x30) != 0;
            n.b70 = R<u64>(node + 0x108) != 0 && !n.b74;
            if (n.b70) {
                if (!n.has_object4) {
                    p.Decline("constants object without the object at +0x20");
                } else {
                    const u64 candidate = R<u64>(R<u64>(inner4 + 0x60) + 0x108);
                    if (candidate == p.def || candidate == 0 || R<u64>(candidate + 0x38) == 0) {
                        p.Decline("constants object without render data");
                    } else {
                        n.v_a0 = R<u64>(R<u64>(candidate + 0x38) + 0x28);
                    }
                }
            }
            const bool flag54 = (R<u32>(node + 0x54) >> 1 & 1) != 0;
            const bool o5set = n.rd5 != 0, o35set = n.rd35 != 0, o4set = n.has_object4;
            (void)o4set;
            u32 v;
            const bool all_three = n.rd5 != 0 && n.v64 != 0 && n.rd3 != 0;
            if (all_three) {
                v = (n.count46 == 0x40 ? 1u : 0u) | 0x5a;
            } else if (R<u64>(node + 0x108) == 0 || n.b74) {
                if (n.b74) {
                    if (n.b75) {
                        if (n.v180 == 0) {
                            v = (o35set ? 2u : 0u) + 0x4d;
                            if (n.count46 == 0x40) {
                                v = (o35set ? 2u : 0u) + 0x4e;
                            }
                        } else {
                            v = (o35set ? 2u : 0u) + 0x51;
                            if (n.count46 == 0x40) {
                                v = (o35set ? 2u : 0u) + 0x52;
                            }
                        }
                    } else {
                        v = 0x4c;
                        if (n.count46 != 0x40) {
                            v = (flag54 ? 1u : 0u) | 0x4a;
                        }
                    }
                } else if (n.count46 == 0x40) {
                    v = 0x49;
                    if (!flag54) {
                        u32 high = (n.v60 != 0 ? 1u : 0u) + 0x58;
                        v = (n.v60 != 0 ? 1u : 0u) | 0x56;
                        if (n.v180 != 0) {
                            v = high;
                        }
                    }
                } else {
                    v = 0x48;
                    if (!flag54) {
                        v = n.v60 != 0 ? 0x55u : 0x47u;
                    }
                }
                (void)o5set;
            } else {
                const u32 high = (n.v60 != 0 ? 1u : 0u) + 0x5e;
                v = (n.v60 != 0 ? 1u : 0u) | 0x5c;
                if (n.v180 != 0) {
                    v = high;
                }
            }
            n.variant = v;
            if (R<u64>(p.device + 0x1008 + u64{v} * 0x10) == 0) {
                p.Decline("shader variant not loaded");
            }
        }
        p.nodes.push_back(n);
    }
    if (guard >= 100000) {
        p.Decline("node list unreadable");
    }
    // pass 3: the normals
    p.run_normals = !p.async && R<u32>(p.camera + 0x24) != 0;
    if (p.run_normals) {
        for (SkinNode& n : p.nodes) {
            const u64 node = n.node;
            if (R<u64>(node + 0xa0) != 0 && (R<u8>(node + 0x54) & 8) != 0) {
                const u64 object = R<u64>(node + 0x20);
                if (object != 0) {
                    n.normals = true;
                    n.normals_rd = R<u64>(object + 0x38);
                    if (n.normals_rd == 0) {
                        p.Decline("mesh render data not created yet (the skinning loop creates it at first use)");
                    } else if (R<u64>(n.normals_rd + 0x20) == 0) {
                        p.Decline("render data without its inner object");
                    }
                }
            }
        }
        for (const u32 offset : {0x1448u, 0x1458u, 0x1468u}) {
            if (R<u64>(p.device + offset) == 0) {
                p.Decline("normal shader not loaded");
            }
        }
    }
    p.scanned = true;
}

/// The 4x4 inverse the loop makes of a node's matrix (node + 0xb0, row major) with the engine's own order of operations (read off the disassembly: cofactors as `(a*b - c*d) + e*f` per lane,
/// scaled by 1 / determinant with alternating signs); a determinant under 1e-5 gives the engine's constant block. `out` is 16 floats (S + 0xe0 .. 0x11f).
void SkinInverse(u64 node, float* out) {
    const float m00 = R<float>(node + 0xb0), m01 = R<float>(node + 0xb4), m02 = R<float>(node + 0xb8), m03 = R<float>(node + 0xbc);
    const float m10 = R<float>(node + 0xc0), m11 = R<float>(node + 0xc4), m12 = R<float>(node + 0xc8), m13 = R<float>(node + 0xcc);
    const float m20 = R<float>(node + 0xd0), m21 = R<float>(node + 0xd4), m22 = R<float>(node + 0xd8), m23 = R<float>(node + 0xdc);
    const float m30 = R<float>(node + 0xe0), m31 = R<float>(node + 0xe4), m32 = R<float>(node + 0xe8), m33 = R<float>(node + 0xec);
    const float a1 = m13 * m02 - m12 * m03;
    const float a2 = m23 * m02 - m22 * m03;
    const float x = m33 * m02 - m32 * m03;
    const float a3 = m23 * m12 - m22 * m13;
    const float b3 = m33 * m12 - m32 * m13;
    const float a5 = m33 * m22 - m32 * m23;
    const float c0 = (m11 * a5 - m21 * b3) + m31 * a3;
    const float c1 = (m31 * a2 - m21 * x) + m01 * a5;
    const float c2 = (m31 * a1 - m11 * x) + m01 * b3;
    const float c3 = (m21 * a1 - m11 * a2) + m01 * a3;
    const float sum_a = c2 * m20 + c0 * m00;
    const float sum_b = c1 * m10 + c3 * m30;
    const float det = sum_a - sum_b;
    const float abs_det = 0.0f < det ? det : sum_b - sum_a;
    const float threshold = R<float>(Global(0x024f15dc));
    if (!(threshold < abs_det)) {
        std::memcpy(out, reinterpret_cast<const void*>(Global(0x024ff720)), 32);      // S + 0xe0
        std::memcpy(out + 8, reinterpret_cast<const void*>(Global(0x024ff700)), 32); // S + 0x100
        return;
    }
    const float e1 = m11 * m00 - m01 * m10;
    const float e2 = m21 * m00 - m20 * m01;
    const float e3 = m31 * m00 - m30 * m01;
    const float e4 = m10 * m21 - m20 * m11;
    const float e5 = m10 * m31 - m30 * m11;
    const float e6 = m20 * m31 - m30 * m21;
    const float c4 = (m10 * a5 - m20 * b3) + m30 * a3;
    const float c5 = (m00 * a5 - m20 * x) + m30 * a2;
    const float c6 = (m00 * b3 - m10 * x) + m30 * a1;
    const float c7 = (m00 * a3 - m10 * a2) + m20 * a1;
    const float d0 = (e6 * m13 + e4 * m33) - e5 * m23;
    const float d1 = (e6 * m03 + e2 * m33) - e3 * m23;
    const float d2 = (e5 * m03 + e1 * m33) - e3 * m13;
    const float d3 = (e4 * m03 + e1 * m23) - e2 * m13;
    const float d4 = (e6 * m12 + e4 * m32) - e5 * m22;
    const float d5 = (e6 * m02 + e2 * m32) - e3 * m22;
    const float d6 = (e5 * m02 + e1 * m32) - e3 * m12;
    const float d7 = (e4 * m02 + e1 * m22) - e2 * m12;
    const float r = R<float>(Global(0x024f15e0)) / det;
    const float n = -r;
    out[0] = r * c0;
    out[1] = n * c1;
    out[2] = r * c2;
    out[3] = n * c3;
    out[4] = n * c4;
    out[5] = r * c5;
    out[6] = n * c6;
    out[7] = r * c7;
    out[8] = r * d0;
    out[9] = d1 * n;
    out[10] = r * d2;
    out[11] = d3 * n;
    out[12] = d4 * n;
    out[13] = r * d5;
    out[14] = d6 * n;
    out[15] = r * d7;
}

/// C8 async: the skinning family's run (defined with the family, after the instancing family); GenerateSkin tells it every table write, constant buffer
/// update, context wait and dispatch of the pass
struct C8SkRun;
void C8SkNote(C8SkRun& run, u32 what);
void C8SkUpdate(C8SkRun& run, u64 resource, const u8* source, u32 available);
bool C8SkDispatch(C8SkRun& run, const Target& t, u32 x, u64 site);
void C8SkAfter(C8SkRun& run);

/// `c8` (C8 async, the async context's pass only; null: the generator alone): the skinning family's run
struct M4SkinRun {
    const SkinPlan& plan;
    std::vector<frame_passes::skin::Command> commands;
    size_t cursor{};
    u64 mesh{};
    u32 matrix{};
    std::array<u64,15> srv{};
    std::array<u64,8> uav{};
    std::array<u64,3> cb{};
    struct Upload { u64 object; std::vector<u8> bytes; };
    std::array<Upload,3> updates{};
    u64 matrix_capacity{};
    bool Init(u64 matrix_bytes);
    void Update(u64 object,const u8* data,u32 limit);
    bool Issue(u32 groups,bool fenced,u64 site);
};

void GenerateSkin(Target& t, const SkinPlan& p, C8SkRun* c8 = nullptr, M4SkinRun* own = nullptr) {
    const u64 device = p.device, scene = p.scene, S_live = p.system;
    const u64 ctx = p.ctx;
    // the system object: live, the loop's own; verify, a private copy of the first 0x400 bytes (its staging area is written by the loop)
    std::array<u8, 0x400> shadow_system{};
    u8* sb = reinterpret_cast<u8*>(S_live);
    if (!t.live) {
        std::memcpy(shadow_system.data(), reinterpret_cast<const void*>(S_live), shadow_system.size());
        sb = shadow_system.data();
    }
    const auto sget = [&]<class T>(u32 offset) { T v; std::memcpy(&v, sb + offset, sizeof(T)); return v; };
    const auto sput = [&]<class T>(u32 offset, T value) { std::memcpy(sb + offset, &value, sizeof(T)); };
    const auto sput_from = [&](u32 offset, u64 source, u32 bytes) { std::memcpy(sb + offset, reinterpret_cast<const void*>(source), bytes); };
    // the ring index and the bone matrices
    const s32 old_index = sget.template operator()<s32>(0x40);
    const s32 index = (old_index + 1) % 4;
    if (t.live) {
        W<s32>(S_live + 0x40, index);
    }
    const u64 ring_memory = R<u64>(R<u64>(S_live + u64{static_cast<u32>(index)} * 8) + 0x30);
    u64 published_pose_bytes=0;
    if (t.live) {
        u32 offset = 0;
        for (const SkinNode& n : p.nodes) {
            if (n.active) {
                std::memcpy(reinterpret_cast<void*>(ring_memory + u64{offset} * 0x40), reinterpret_cast<const void*>(R<u64>(n.node + 0x48)), u64{R<u32>(n.node + 0x50)} << 6);
                offset += R<u32>(n.node + 0x50);
            }
        }
        published_pose_bytes=u64{offset}*64;
    }
    Core::Vkb::CoordTrace::PoseScope pose_scope{ring_memory,
        own && !p.async && published_pose_bytes<=own->matrix_capacity ? published_pose_bytes : 0};
    const std::array<u64, 3> cb_array{R<u64>(S_live + 0x1d0), R<u64>(S_live + 0x230), R<u64>(S_live + 0x340)};
    const u32 set_shader_offset = p.async ? 0x1d10 : 0x4670, cb_table = p.async ? 0x21f8 : 0x500, srv_table = p.async ? 0x1d18 : 0x1980, uav_table = p.async ? 0x2118 : 0x2098;
    const auto update_subresource = [&](u64 buffer, u32 source_offset, u32 bytes) {
        if (own) own->Update(buffer,sb+source_offset,0x400-source_offset);
        if (c8 != nullptr) { // (the bytes the update sends: the resource's size from the source; a dry run's source is its 0x400-byte copy)
            C8SkUpdate(*c8, buffer, sb + source_offset, t.live ? ~0u : static_cast<u32>(shadow_system.size()) - source_offset);
        }
        if (t.live) {
            Timed(CallId::SkinUpdate, [&] {
                ::Core::NativeDraw::UpdateSubresource(ctx, buffer, S_live + source_offset); // (C8 JS leaves: UpdateSubresource; the switch off: the virtual as before)
            });
        } else {
            std::vector<u8> block(bytes);
            std::memcpy(block.data(), sb + source_offset, bytes);
            t.blocks.push_back({S_live + source_offset, std::move(block)});
        }
    };
    const auto dispatch = [&](u32 x, bool fenced, u64 site) {
        if (t.live) {
            if (own && own->Issue(x,fenced,site)) { ++t.draws; return; }
            if (c8 == nullptr || !C8SkDispatch(*c8, t, x, site)) { // C8 async: taken natively, or the legacy dispatch (the verify's reference)
                Timed(CallId::DrawIssue, [&] { NativeDraw::IssueDispatch(ctx, x, 1, 1, fenced, site, p.async); });
                if (c8 != nullptr) {
                    C8SkAfter(*c8);
                }
            }
        } else {
            if (c8 != nullptr) {
                (void)C8SkDispatch(*c8, t, x, site); // (a dry run: described only)
            }
            t.marks.push_back({t.arena.size(), p.async ? 4u : 3u, x, 1, 1, t.Get<u64>(set_shader_offset), 0});
            t.marks.back().blocks = std::move(t.blocks);
            t.blocks.clear();
            t.marks.back().flag_source = p.context_global + 0x19c;
            t.marks.back().flag_block = S_live + 0x50;
        }
        ++t.draws;
    };
    const auto flush_wait = [&] {
        if (t.live) {
            if (c8 != nullptr) {
                C8SkNote(*c8, 1);
            }
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(R<u64>(R<u64>(ctx) + 0x78))(ctx);
        }
    };
    const auto note_put = [&] {
        if (c8 != nullptr) {
            C8SkNote(*c8, 0);
        }
    };
    const auto set_cb = [&](u32 start, u32 count, const u64* values) {
        if (own) std::copy_n(values,count,own->cb.begin()+start);
        t.Put(cb_table + start * 8, values, count * 8);
        note_put();
    };
    const auto set_srv = [&](u32 start, u32 count, const u64* values) {
        if (own) std::copy_n(values,count,own->srv.begin()+start);
        t.Put(srv_table + start * 8, values, count * 8);
        note_put();
    };
    const auto set_uav = [&](u32 start, u32 count, const u64* values) {
        if (own) std::copy_n(values,count,own->uav.begin()+start);
        t.Put(uav_table + start * 8, values, count * 8);
        note_put();
        if (p.async && t.live) {
            for (u32 i = 0; i < count; ++i) {
                if (values[i] != 0) {
                    W<u32>(values[i] + 0x88, 0xffffffffu); // the async context resets the counter index of every view it is given (no counter array)
                }
            }
        }
    };
    const auto set_shader = [&](u64 shader) {
        t.Set<u64>(set_shader_offset, shader);
        note_put();
    };
    // pass 2: one dispatch per object
    u32 matrix_offset = 0;
    const float one_e5 = R<float>(Global(0x024f15dc));
    for (const SkinNode& n : p.nodes) {
        if (!n.active) {
            continue;
        }
        const u64 node = n.node;
        if (own) { own->mesh=node; own->matrix=matrix_offset; }
        set_shader(R<u64>(device + 0x1008 + u64{n.variant} * 0x10));
        if (n.b70) {
            u32 dwords = R<u32>(node + 0x110);
            if (dwords > 0x3f) {
                dwords = 0x40;
            }
            sput_from(0x240, R<u64>(node + 0x108), dwords << 2);
            update_subresource(cb_array[2], 0x240, std::min<u32>(R<u32>(cb_array[2] + 0x180), 0x100));
        }
        if (p.view == 0) {
            const u64 cam = p.camera_object;
            const float f2 = R<float>(cam + 0x90), f3 = R<float>(cam + 0x98), f77 = -R<float>(cam + 0x94);
            sput.template operator()<float>(0x60, (f77 * R<float>(node + 0xb4) - f2 * R<float>(node + 0xb0)) - f3 * R<float>(node + 0xb8));
            sput.template operator()<float>(0x64, (f77 * R<float>(node + 0xc4) - f2 * R<float>(node + 0xc0)) - f3 * R<float>(node + 0xc8));
            sput.template operator()<float>(0x68, (f77 * R<float>(node + 0xd4) - f2 * R<float>(node + 0xd0)) - f3 * R<float>(node + 0xd8));
            sput.template operator()<u32>(0x6c, 0x3f800000u);
            sput_from(0x170, cam + 0xf0, 16);
        } else {
            const u64 view = p.view;
            sput_from(0x190, view + 0x80, 64);
            sput.template operator()<u32>(0x60, R<u32>(view + 0x2a0) ^ 0x80000000u);
            sput.template operator()<u32>(0x64, R<u32>(view + 0x2a4) ^ 0x80000000u);
            sput.template operator()<u32>(0x68, R<u32>(view + 0x2a8) ^ 0x80000000u);
            sput.template operator()<u32>(0x6c, R<u32>(view + 0x2ac));
            sput_from(0x170, view + 0x140, 16);
        }
        sput_from(0x180, p.camera + 0x30, 16);
        sput.template operator()<u32>(0x50, R<u32>(node + 0x30));
        sput.template operator()<u32>(0x54, R<u32>(node + 0x50));
        sput.template operator()<u32>(0x58, matrix_offset);
        sput.template operator()<u32>(0x5c, !(R<float>(p.context_global + 0x19c) < one_e5) ? 1u : 0u);
        const u64 camera_flags = R<u64>(p.camera + 0x40);
        sput.template operator()<u32>(0x70, static_cast<u32>(camera_flags));
        sput.template operator()<u32>(0x74, static_cast<u32>(camera_flags >> 32));
        sput.template operator()<u64>(0x78, 0);
        sput_from(0x90, node + 0xf0, 16);
        sput_from(0xa0, node + 0xb0, 64);
        {
            std::array<float, 16> inverse{};
            SkinInverse(node, inverse.data());
            std::memcpy(sb + 0xe0, inverse.data(), 64);
        }
        if (const u64 holder = R<u64>(node + 0xa0); holder != 0) {
            sput.template operator()<float>(0x80, 1.0f / R<float>(holder + 0x30));
            sput.template operator()<u32>(0x84, R<u32>(holder + 0x34));
            sput.template operator()<u32>(0x88, 0);
            sput.template operator()<u32>(0x8c, R<u32>(holder + 0x38));
            sput_from(0x120, node + 0x70, 16);
            const u64 w80 = R<u64>(node + 0x80), w88 = R<u64>(node + 0x88);
            sput.template operator()<u32>(0x130, static_cast<u32>(w80));
            sput.template operator()<u32>(0x134, static_cast<u32>(w80 >> 32));
            sput.template operator()<u32>(0x138, static_cast<u32>(w88));
            sput.template operator()<u32>(0x13c, R<u32>(holder + 0x48));
            sput_from(0x140, node + 0x90, 16);
            const u64 h40 = R<u64>(holder + 0x40), h58 = R<u64>(holder + 0x58);
            sput.template operator()<u32>(0x150, static_cast<u32>(h40));
            sput.template operator()<u32>(0x154, static_cast<u32>(h58));
            sput.template operator()<u32>(0x158, static_cast<u32>(h40 >> 32));
            sput.template operator()<u32>(0x15c, static_cast<u32>(h58 >> 32));
        }
        sput.template operator()<u32>(0x160, R<u32>(node + 0x100));
        sput.template operator()<u64>(0x164, 0);
        sput.template operator()<u32>(0x16c, 0);
        update_subresource(cb_array[0], 0x50, std::min<u32>(R<u32>(cb_array[0] + 0x180), SkinBlockBytes));
        matrix_offset += R<u32>(node + 0x50);
        set_cb(0, 3, cb_array.data());
        // the views and the targets
        std::array<u64, 11> srv{};
        srv[0] = R<u64>(n.v20 + 0x28);
        srv[1] = R<u64>(n.rd8 + 0x28);
        srv[2] = R<u64>(S_live + 0x20 + u64{static_cast<u32>(index)} * 8);
        srv[3] = n.v64 != 0 ? R<u64>(n.v64 + 0x28) : 0;
        srv[4] = n.v59 != 0 ? R<u64>(n.v59 + 0x28) : 0;
        if (const u64 holder = R<u64>(node + 0xa0); holder != 0) {
            const u64 data = HandleLookup(device, R<u64>(holder + 0x50));
            srv[5] = R<u64>(data + 0x48);
        }
        srv[6] = n.v63 != 0 ? R<u64>(n.v63 + 0x28) : 0;
        srv[7] = n.rd35 != 0 ? R<u64>(n.rd35 + 0x28) : 0;
        srv[8] = n.b70 ? n.v_a0 : 0;
        srv[9] = n.v180 != 0 ? R<u64>(n.v180 + 0x28) : 0;
        srv[10] = n.v60 != 0 ? R<u64>(n.v60 + 0x28) : 0;
        set_srv(4, 11, srv.data());
        std::array<u64, 8> uav{};
        uav[0] = R<u64>(n.v21 + 0x30);
        uav[2] = n.has_object4 ? R<u64>(n.v66 + 0x30) : 0;
        uav[3] = n.rd5 != 0 ? R<u64>(n.rd5 + 0x30) : 0;
        uav[5] = n.v69 != 0 ? R<u64>(n.v69 + 0x30) : 0;
        uav[6] = n.b70 ? R<u64>(n.v50 + 0x30) : 0;
        uav[7] = n.v65 != 0 ? R<u64>(n.v65 + 0x30) : 0;
        set_uav(0, 8, uav.data());
        dispatch((R<u32>(node + 0x34) + 0x3f) >> 6, false, SkinSiteDispatch);
    }
    flush_wait();
    {
        const std::array<u64, 11> zeros{};
        set_srv(0, 4, zeros.data());
        set_srv(4, 11, zeros.data());
        set_uav(0, 8, zeros.data());
        set_cb(0, 3, zeros.data());
        set_shader(0);
    }
    // pass 3
    if (p.run_normals) {
        for (const SkinNode& n : p.nodes) {
            if (!n.normals) {
                continue;
            }
            const u64 node = n.node;
            const u64 object = R<u64>(node + 0x20);
            if (own) own->mesh=node;
            const u64 rd = n.normals_rd;
            const u64 w38 = R<u64>(node + 0x38);
            const u32 triangles = static_cast<u32>(w38 >> 32), vertices = R<u32>(node + 0x34);
            sput.template operator()<u32>(0x350, static_cast<u32>(w38));
            sput.template operator()<u32>(0x354, 0);
            const u64 cb360 = R<u64>(S_live + 0x360);
            update_subresource(cb360, 0x350, std::min<u32>(R<u32>(cb360 + 0x180), 0x10));
            set_cb(0, 1, &cb360);
            const u64 uav380 = R<u64>(S_live + 0x380);
            set_uav(0, 1, &uav380);
            set_shader(R<u64>(device + 0x1448));
            const u32 groups = (vertices + 0x3f) >> 6;
            dispatch(groups, true, SkinSiteClear);
            const u64 inner = R<u64>(rd + 0x20);
            const std::array<u64, 2> srv_a{R<u64>(R<u64>(R<u64>(inner + 0x50) + 0x38) + 0x28), R<u64>(R<u64>(R<u64>(inner + 0x48) + 0x38) + 0x28)};
            set_srv(0, 2, srv_a.data());
            set_shader(R<u64>(device + 0x1458));
            dispatch(((triangles / 3) + 0x3f) >> 6, true, SkinSiteCalculate);
            const u64 zero = 0;
            set_uav(0, 1, &zero);
            const std::array<u64, 2> srv_b{R<u64>(S_live + 0x378), 0};
            set_srv(0, 2, srv_b.data());
            const u64 uav_normal = R<u64>(R<u64>(R<u64>(inner + 0x48) + 0x38) + 0x30);
            set_uav(0, 1, &uav_normal);
            set_shader(R<u64>(device + 0x1468));
            dispatch(groups, true, SkinSiteNormalize);
            set_uav(0, 1, &zero);
            const std::array<u64, 2> srv_c{};
            set_srv(0, 2, srv_c.data());
            (void)object;
        }
        flush_wait();
        const std::array<u64, 11> zeros{};
        set_srv(0, 11, zeros.data());
        set_uav(0, 8, zeros.data());
        const u64 zero = 0;
        set_cb(0, 1, &zero);
        set_shader(0);
    }
}

struct SConfig {
    bool on{false};
};
const SConfig& SCfg() {
    static const SConfig config = [] {
        SConfig c;
        const char* e = std::getenv("TLG_SKIN_GEN");
        c.on = e != nullptr ? *e != '0' : (GeneratorsDefaultOn() || OwnPassLoopsOn()); // A5: on under TLG_VKB again (was off since note 57); TLG_SKIN_GEN=0 turns it off
        return c;
    }();
    return config;
}

struct SStats {
    ViewStats v;
    u64 eligible{0};
    u64 loops_without_work{0};
};
SStats& SS() {
    static SStats stats;
    return stats;
}

// ------------------------------------------------------------------------------------------------------------------------------- B5: the wet simulation
// FUN_0199bf00(wet system W, device context C, scene F), a virtual of the wet system called once per frame per context (graphics or async compute): the wetness of the characters and
// objects in three phases (CS_WetElapse: the time step; CS_WetIntersect: every wet object's box against the system's boxes; CS_WetForce: the water modifier's force) and, when the
// CPU asked for it (system + 0x1b8 bit 2), the readback of the result (CopyResource into a staging resource, Map, memcpy, Unmap). Like the skinning loop it talks to the context through
// virtuals that are table writes (SetConstantBuffers + 0x28, SetShader + 0x38, SetShaderResources + 0x40, SetUnorderedAccessViews + 0x48), UpdateSubresource (+ 0xd0) of its own constant
// blocks and the dispatches (+ 0x58, return addresses 0x199c529, 0x199d14b, 0x199d728); what is not a table write (a PM4 packet through + 0xb8, the wait + 0x78, CopyResource / Map /
// Unmap + 0x88 / 0x90 / 0xc8) is called through the same virtuals in the live run. Its locks (the system's at + 0x70, the job lists' at + 0x1b4, a ticket at + 0x250) are taken only in the
// live run. Decompiled and annotated in documents/tlg/native plan/stages/b5-wet.md.
constexpr u64 WetBegin = 0x0199bf00, WetEnd = 0x0199dba5;
constexpr u64 WetSiteElapse = 0x0199c529, WetSiteIntersect = 0x0199d14b, WetSiteForce = 0x0199d728;

struct WetPlan {
    bool scanned{false};
    bool no_work{false};
    bool async{false};
    std::vector<const char*> reasons;
    u64 system{0}, ctx{0}, scene{0}, device{0}, context_global{0};
    bool Ok() const { return scanned && reasons.empty(); }
    void Decline(const char* r) {
        for (const char* x : reasons) {
            if (x == r) {
                return;
            }
        }
        reasons.push_back(r);
    }
};

struct WetScanArgs {
    WetPlan* plan;
};

constexpr u32 WetSystemsMax = 64, WetJobsMax = 4096;

void ScanWet(WetScanArgs& a) {
    WetPlan& p = *a.plan;
    const u64 Wsys = p.system;
    p.scanned = true;
    p.device = R<u64>(Global(GlobalDevice));
    p.context_global = R<u64>(Global(GlobalContext));
    if (R<s32>(Wsys + 0x68) == 0 || !(1e-5f <= R<float>(p.context_global + 0x19c))) {
        p.no_work = true; // the function does nothing
        return;
    }
    if (p.device == 0 || p.context_global == 0) {
        p.Decline("no device");
        return;
    }
    // the context the system is called with is one of the frame's contexts, not always the device's current one: its class (graphics or async compute) is its vtable
    const u64 graphics = R<u64>(p.device + 0x2d8);
    const u64 asc_holder = R<u64>(p.device + 0x2c8);
    const u64 asc = asc_holder != 0 ? R<u64>(asc_holder + 0x30258) : 0;
    const u64 vtable = R<u64>(p.ctx);
    if (graphics != 0 && vtable == R<u64>(graphics)) {
        p.async = false;
    } else if (asc != 0 && vtable == R<u64>(asc)) {
        p.async = true;
    } else {
        static std::atomic<u32> logged{0};
        if (logged.fetch_add(1) < 3) {
            TLG_LOG(GEN, Warn, "wet: context {:#x} (vtable {:#x}), graphics {:#x} (vtable {:#x}), async {:#x}", p.ctx, vtable, graphics, graphics != 0 ? R<u64>(graphics) : 0, asc);
        }
        p.Decline("a device context the generator does not know");
        return;
    }
    if (R<u64>(Wsys + 0x90) == 0) {
        p.Decline("the wet system's constant buffer is not created");
        return;
    }
    const u32 count = R<u32>(Wsys + 0x58);
    const u64 systems = R<u64>(Wsys + 0x50);
    if (count > WetSystemsMax || (count != 0 && systems == 0)) {
        p.Decline("the system list is not plausible");
        return;
    }
    const u64 def = R<u64>(R<u64>(p.context_global + 0x38) + 0x20);
    const u64 water = R<u64>(p.scene + 0x31ed0);
    const bool water_on = water != 0 && R<s32>(water + 0x48) != 0;
    if (water_on && R<u64>(water + 0x38) == 0) {
        p.Decline("render data not created yet (the wet loop creates it at first use)");
    }
    const auto has_rd = [&](u64 object) { return object != 0 && R<u64>(object + 0x38) != 0; };
    for (u32 i = 0; i < count; ++i) {
        const u64 s = R<u64>(systems + i * 8);
        if (s == 0) {
            p.Decline("the system list is not plausible");
            return;
        }
        if (R<s32>(s + 0x30) == 0) {
            continue;
        }
        if (R<u64>(s + 0x120) == 0 || R<u64>(s + 0x190) == 0) {
            p.Decline("a system's constant buffer is not created");
            return;
        }
        if (R<s32>(s + 0x1d4) == 0) {
            continue;
        }
        const u32 jobs = R<u32>(s + 0x1a8);
        const u64 list = R<u64>(s + 0x1a0);
        if (jobs > WetJobsMax || (jobs != 0 && list == 0)) {
            p.Decline("the job list is not plausible");
            return;
        }
        const bool readback = (R<u32>(s + 0x1b8) & 4) != 0;
        if (readback) {
            // the CPU readback (CopyResource, Map, memcpy, Unmap) is written in GenerateWet but no scene of the regression set asks for it, so it has never been verified: the engine keeps it
            Core::RareEvents::Note("wet_cpu_readback", fmt::format("wet system {:#x}, flags {:#x}, {} jobs: the generator declined, the engine's loop did the readback", s, R<u32>(s + 0x1b8), jobs));
            p.Decline("a CPU readback is pending (the engine's loop does it until the generator's is verified)");
            return;
        }
        for (u32 j = 0; j < jobs; ++j) {
            const u64 e = list + u64{j} * 0x20;
            const u64 object = R<u64>(e);
            if (object == 0) {
                p.Decline("a job without its object");
                return;
            }
            const u64 x = R<u64>(object + 0x48);
            const u64 y = R<u64>(R<u64>(object + 0x60) + 0x60);
            if (!has_rd(x) || !has_rd(y)) {
                p.Decline("render data not created yet (the wet loop creates it at first use)");
                return;
            }
            if (R<u32>(object + 0x68) > 0xd) {
                const u64 c = R<u64>(R<u64>(object + 0x60) + 0x68);
                if (c != def && c != 0) {
                    if (!has_rd(c)) {
                        p.Decline("render data not created yet (the wet loop creates it at first use)");
                        return;
                    }
                    if (readback) {
                        const u64 staging = R<u64>(e + 8);
                        if (staging == 0 || R<u64>(e + 0x10) == 0) {
                            p.Decline("the readback destination is not allocated yet (the wet loop allocates it at first use)");
                            return;
                        }
                        if (!has_rd(staging)) {
                            p.Decline("render data not created yet (the wet loop creates it at first use)");
                            return;
                        }
                    }
                }
            }
        }
    }
}

/// The ticket the engine's FUN_0120d030 takes on a system (+ 0x250): the counter moves only while its high half is zero.
void WetTicketAcquire(u64 address) {
    auto* word = reinterpret_cast<std::atomic<u32>*>(address);
    for (u32 spin = 0;; ++spin) {
        u32 expected = word->load(std::memory_order_relaxed) & 0xffffu;
        if (word->compare_exchange_strong(expected, (expected & 0xffffu) + 1u, std::memory_order_acq_rel)) {
            return;
        }
        if (spin > 64) {
            SwitchToThread();
        }
    }
}

/// A lock word the engine spins on (0 free, 1 taken): the wet system's (+ 0x70) and the job lists' (+ 0x1b4, FUN_0199dbd0).
void WetLockAcquire(u64 address) {
    auto* word = reinterpret_cast<std::atomic<s32>*>(address);
    for (u32 spin = 0;; ++spin) {
        s32 expected = 0;
        if (word->compare_exchange_strong(expected, 1, std::memory_order_acq_rel)) {
            return;
        }
        if (spin > 64) {
            SwitchToThread();
        }
    }
}

void WetLockRelease(u64 address) {
    auto* word = reinterpret_cast<std::atomic<s32>*>(address);
    s32 expected = 1;
    word->compare_exchange_strong(expected, 0, std::memory_order_acq_rel);
}

std::atomic<u64> wet_skipped_jobs{0};
std::array<std::atomic<u64>, 4> wet_dispatches{}; // by phase: elapse, intersect, force; and the readbacks done
std::atomic<u64> s_raced_wet_color{0};

/// The blocks of the wet loop as functions of the engine's objects, so the verify run can build them again when it compares (the objects are rewritten by the game's thread).
void WetBuildStep(u64 s, u64 G, std::array<u8, 16>& block) {
    block = {};
    const u32 step = R<u32>(s + 0x1c8);
    const u32 time = R<u32>(G + 0x19c);
    std::memcpy(block.data(), &step, 4);
    std::memcpy(block.data() + 4, &time, 4);
}

void WetBuildIntersect(u64 s, u64 P, u64 object, u64 B, std::array<u8, 0xc0>& block) {
    block = {};
    // the block at s + 0x60 .. 0x11f
    const auto put32 = [&](u32 at, u32 v) { std::memcpy(block.data() + (at - 0x60), &v, 4); };
    const auto putf = [&](u32 at, float v) { std::memcpy(block.data() + (at - 0x60), &v, 4); };
    const auto put64 = [&](u32 at, u64 v) { std::memcpy(block.data() + (at - 0x60), &v, 8); };
    const auto Pf = [&](u32 o) { return R<float>(P + o); };
    const auto Bf = [&](u32 o) { return R<float>(B + o); };
    const u64 c1c0 = R<u64>(s + 0x1c0);
    put32(0x60, R<u32>(s + 0x1bc));
    put32(0x64, static_cast<u32>(c1c0));
    put32(0x68, static_cast<u32>(c1c0 >> 32));
    put64(0x6c, 0);
    put64(0x74, 0);
    put32(0x7c, 0);
    putf(0x80, 1.0f / R<float>(object + 0xa0));
    putf(0x84, 1.0f / R<float>(object + 0xa4));
    put32(0x88, R<u32>(object + 0x60));
    put32(0x8c, R<u32>(object + 0x68));
    // the four rows of the object's matrix and the system's two 4x4 factors, in the engine's operation order
    float row[4][4];
    for (u32 r = 0; r < 4; ++r) {
        for (u32 c = 0; c < 4; ++c) {
            row[r][c] = Bf(0xb0 + r * 0x10 + c * 4);
        }
    }
    const float P70 = Pf(0x70), P74 = Pf(0x74), P78 = Pf(0x78), P7c = Pf(0x7c), P80 = Pf(0x80), P84 = Pf(0x84), P88 = Pf(0x88), P8c = Pf(0x8c), P90 = Pf(0x90), P94 = Pf(0x94),
                P98 = Pf(0x98), P9c = Pf(0x9c), Pa0 = Pf(0xa0), Pa4 = Pf(0xa4), Pa8 = Pf(0xa8), Pac = Pf(0xac);
    // the engine adds the four products as (row 1 + row 0) + (row 2 + row 3) (read off the disassembly: ymm lanes and scalar chains, not the decompiler's left to right sum)
    const auto tree = [](float r1, float r0, float r2, float r3) { return (r1 + r0) + (r2 + r3); };
    for (u32 c = 0; c < 4; ++c) {
        putf(0x90 + c * 4, tree(row[1][c] * P74, row[0][c] * P70, row[2][c] * P78, row[3][c] * P7c));
        putf(0xa0 + c * 4, tree(P84 * row[1][c], P80 * row[0][c], P88 * row[2][c], P8c * row[3][c]));
    }
    const float Pm[4][2] = {{P94, P90}, {P98, P9c}, {Pa4, Pa0}, {Pa8, Pac}};
    for (u32 c = 0; c < 4; ++c) {
        putf(0xb0 + c * 4, tree(P94 * row[1][c], P90 * row[0][c], P98 * row[2][c], P9c * row[3][c]));
        putf(0xc0 + c * 4, tree(Pa4 * row[1][c], Pa0 * row[0][c], Pa8 * row[2][c], Pac * row[3][c]));
    }
    (void)Pm;
    for (u32 k = 0; k < 4; ++k) {
        put64(0xd0 + k * 8, R<u64>(B + 0x70 + k * 8));
        put64(0xf0 + k * 8, R<u64>(B + 0x90 + k * 8));
    }
    put32(0x110, R<u32>(B + 0x150));
    put32(0x114, R<u32>(B + 0x160));
    put32(0x118, R<u32>(B + 0x158));
    put32(0x11c, R<u32>(B + 0x168));
}

void WetBuildForce(u64 s, u64 P, u64 water, std::array<u8, 0x54>& block) {
    block = {};
    // the block at s + 0x130: the system's parameters, the water's value and the colour
    for (u32 k = 0; k < 8; ++k) {
        const u32 from = k < 4 ? 0x70 + k * 8 : 0x90 + (k - 4) * 8; // 0x70 0x78 0x80 0x88, then 0x90 0x98 0xa0 0xa8
        const u64 v = R<u64>(P + from);
        std::memcpy(block.data() + k * 8, &v, 8);
    }
    const u32 water_value = R<u32>(water + 0x48);
    std::memcpy(block.data() + 0x50, &water_value, 4);
    const float f = R<float>(s + 0x258) * std::bit_cast<float>(0x3b808081u);
    const u32 packed = R<u32>(s + 0x254);
    const std::array<u32, 4> channels{static_cast<u32>(R<u8>(s + 0x256)), static_cast<u32>(R<u8>(s + 0x255)), packed, packed >> 24};
    const float scale[4] = {f, f, f, std::bit_cast<float>(0x3b808081u)};
    for (u32 c = 0; c < 4; ++c) {
        const float v = scale[c] * static_cast<float>(static_cast<s32>(channels[c] & 0xffu));
        std::memcpy(block.data() + 0x40 + c * 4, &v, 4);
    }
}

/// `c8` (C8 async, the async context's pass only; null: the generator alone): the wet family's run
void GenerateWet(Target& t, const WetPlan& p, C8SkRun* c8 = nullptr) {
    const u64 Wsys = p.system, F = p.scene, device = p.device, ctx = p.ctx, G = p.context_global;
    const bool live = t.live;
    using Virtual = u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64, u64, u64);
    const auto vcall = [&](u32 slot, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5) { return reinterpret_cast<Virtual>(R<u64>(R<u64>(ctx) + slot))(ctx, a1, a2, a3, a4, a5, 0); };
    const u32 set_shader_offset = p.async ? 0x1d10 : 0x4670, cb_table = p.async ? 0x21f8 : 0x500, srv_table = p.async ? 0x1d18 : 0x1980, uav_table = p.async ? 0x2118 : 0x2098;
    const auto note = [&](u32 what) { // C8 async: a counted adapter call of the live run (0 a table write, 1 the wait, 2 a PM4 packet, 3 a readback)
        if (c8 != nullptr) {
            C8SkNote(*c8, what);
        }
    };
    const auto set_cb = [&](u32 start, u32 count, const u64* values) {
        t.Put(cb_table + start * 8, values, count * 8);
        note(0);
    };
    const auto set_srv = [&](u32 start, u32 count, const u64* values) {
        t.Put(srv_table + start * 8, values, count * 8);
        note(0);
    };
    const auto set_uav = [&](u32 start, u32 count, const u64* values) {
        t.Put(uav_table + start * 8, values, count * 8);
        note(0);
        if (p.async && live) {
            for (u32 i = 0; i < count; ++i) {
                if (values[i] != 0) {
                    W<u32>(values[i] + 0x88, 0xffffffffu); // the async context resets the counter index of every view it is given (no counter array)
                }
            }
        }
    };
    // table entries with the object word each was read from, so the verify run can tell a word the engine's other threads replaced between the two reads
    struct Src {
        u64 value;
        u64 owner;
        u32 offset;
    };
    const auto put_table = [&](u32 table, u32 start, std::initializer_list<Src> sources, bool uav) {
        u32 i = 0;
        for (const Src& src : sources) {
            t.direct_object = src.owner;
            t.direct_offset = src.offset;
            t.Put(table + (start + i) * 8, &src.value, 8);
            t.direct_object = 0;
            if (uav && p.async && live && src.value != 0) {
                W<u32>(src.value + 0x88, 0xffffffffu);
            }
            ++i;
        }
        note(0);
    };
    const auto put_cb = [&](u32 start, std::initializer_list<Src> sources) { put_table(cb_table, start, sources, false); };
    const auto put_srv = [&](u32 start, std::initializer_list<Src> sources) { put_table(srv_table, start, sources, false); };
    const auto put_uav = [&](u32 start, std::initializer_list<Src> sources) { put_table(uav_table, start, sources, true); };
    const auto set_shader = [&](u64 shader) {
        t.Set<u64>(set_shader_offset, shader);
        note(0);
    };
    u32 wet_kind = 0;
    u64 wet_system = 0, wet_object = 0, wet_water = 0, wet_block = 0;
    const auto dispatch = [&](u32 x, u64 site) {
        wet_dispatches[site == WetSiteElapse ? 0 : site == WetSiteIntersect ? 1 : 2].fetch_add(1, std::memory_order_relaxed);
        if (live) {
            if (c8 == nullptr || !C8SkDispatch(*c8, t, x, site)) { // C8 async: taken natively, or the legacy dispatch (the verify's reference)
                Timed(CallId::DrawIssue, [&] { NativeDraw::IssueDispatch(ctx, x, 1, 1, false, site, p.async); });
                if (c8 != nullptr) {
                    C8SkAfter(*c8);
                }
            }
        } else {
            if (c8 != nullptr) {
                (void)C8SkDispatch(*c8, t, x, site); // (a dry run: described only)
            }
            t.marks.push_back({t.arena.size(), p.async ? 4u : 3u, x, 1, 1, t.Get<u64>(set_shader_offset), 0});
            t.marks.back().blocks = std::move(t.blocks);
            t.blocks.clear();
            Mark& mk = t.marks.back();
            mk.wet_kind = wet_kind;
            mk.wet_system = wet_system;
            mk.wet_object = wet_object;
            mk.wet_water = wet_water;
            mk.wet_block = wet_block;
            mk.wet_context_global = G;
        }
        ++t.draws;
    };
    const auto wait = [&] {
        if (live) {
            note(1);
            vcall(0x78, 0, 0, 0, 0, 0);
        }
    };
    // UpdateSubresource of a staged block: the engine writes its fields into its own memory and the virtual copies the destination's byte width from there. The live run does the same;
    // the verify run keeps the bytes for the comparison at the next dispatch (a block staged again at the same address replaces the pending one: no dispatch consumed it)
    // C8 async: the bytes the update sends (the resource's byte width from `source`) for the run's owned constants. A dry run does not write the engine's
    // memory: its snapshot is the memory with the blocks the run staged so far laid over it, in order.
    std::vector<std::pair<u64, std::vector<u8>>> dry_staged;
    std::vector<u8> snapshot;
    const auto c8_update = [&](u64 resource, u64 source, const u8* bytes, u32 size) {
        if (live) {
            C8SkUpdate(*c8, resource, reinterpret_cast<const u8*>(source), ~0u);
            return;
        }
        dry_staged.push_back({source, std::vector<u8>(bytes, bytes + size)});
        const u32 need = R<u32>(resource + 0x180);
        snapshot.resize(need);
        std::memcpy(snapshot.data(), reinterpret_cast<const void*>(source), need);
        for (const auto& [address, block] : dry_staged) {
            const u64 from = std::max<u64>(address, source), to = std::min<u64>(address + block.size(), source + need);
            if (from < to) {
                std::memcpy(snapshot.data() + (from - source), block.data() + (from - address), to - from);
            }
        }
        C8SkUpdate(*c8, resource, snapshot.data(), need);
    };
    const auto update = [&](u64 resource, u64 source, const u8* bytes, u32 size) {
        if (live) {
            std::memcpy(reinterpret_cast<void*>(source), bytes, size);
            if (c8 != nullptr) {
                c8_update(resource, source, bytes, size);
            }
            Timed(CallId::WetUpdate, [&] { ::Core::NativeDraw::UpdateSubresource(ctx, resource, source); }); // (C8 JS leaves)
        } else {
            if (c8 != nullptr) {
                c8_update(resource, source, bytes, size);
            }
            const u32 n = std::min<u32>(R<u32>(resource + 0x180), size);
            for (auto& [address, block] : t.blocks) {
                if (address == source) {
                    block.assign(bytes, bytes + n);
                    return;
                }
            }
            t.blocks.push_back({source, std::vector<u8>(bytes, bytes + n)});
        }
    };
    const auto lock_list = [&](u64 s) {
        if (live) {
            WetLockAcquire(s + 0x1b4);
        }
    };
    const auto unlock_list = [&](u64 s) {
        if (live) {
            WetLockRelease(s + 0x1b4);
        }
    };
    const auto render_data = [&](u64 object) -> u64 {
        const u64 rd = object != 0 ? R<u64>(object + 0x38) : 0;
        if (rd == 0 && live) {
            wet_skipped_jobs.fetch_add(1, std::memory_order_relaxed); // created between the scan and now: the engine would create it here
        }
        return rd;
    };
    const auto skip_gt = [](float a, float b) { return a > b; };
    const auto skip_lt = [](float a, float b) { return !(a >= b); };

    if (live) {
        W<s32>(Wsys + 0x74, 2);
    }
    const float dt = R<float>(G + 0x19c);
    const u64 ring = static_cast<u64>(static_cast<s64>(R<s32>(Wsys + 0x78)) ^ 1);
    const u64 list_count_at = Wsys + 0xa8 + ring * 0x18;
    // the objects with render data that is in use (the list the engine builds before it starts)
    std::vector<u64> wet_objects;
    if (const u32 n = R<u32>(list_count_at); n != 0) {
        const u64 array = R<u64>(Wsys + 0xa0 + ring * 0x18);
        for (u32 i = 0; i < n; ++i) {
            const u64 object = R<u64>(array + u64{i} * 0x10);
            const u64 rd = R<u64>(object + 0x38);
            if (rd != 0 && R<s32>(rd + 0x30) != 0) {
                wet_objects.push_back(object);
            }
        }
    }
    const u64 systems = R<u64>(Wsys + 0x50);
    const u32 system_count = R<u32>(Wsys + 0x58);
    const u64 constants = R<u64>(Wsys + 0x90);
    put_cb(0, {{constants, Wsys, 0x90}});
    if (live) {
        WetLockAcquire(Wsys + 0x70);
        note(2);
        vcall(0xb8, 0xd8, 0, 0, 0, 0);
    }
    set_shader(R<u64>(device + 0x1168));
    // ---- phase 1: the time step
    if (system_count != 0) {
        bool any = false;
        for (u32 i = 0; i < system_count; ++i) {
            const u64 s = R<u64>(systems + u64{i} * 8);
            if (R<s32>(s + 0x30) == 0) {
                continue;
            }
            std::array<u8, 16> block{};
            WetBuildStep(s, G, block);
            update(constants, Wsys + 0x80, block.data(), 16);
            wet_kind = 1;
            wet_system = s;
            wet_block = Wsys + 0x80;
            any = true;
            if (R<s32>(s + 0x1d4) != 0) {
                lock_list(s);
                const u32 jobs = R<u32>(s + 0x1a8);
                const u64 list = R<u64>(s + 0x1a0);
                for (u32 j = 0; j < jobs; ++j) {
                    const u64 e = list + u64{j} * 0x20;
                    const u64 object = R<u64>(e);
                    const s32 amount = R<s32>(e + 0x18);
                    const u64 rd_a = render_data(R<u64>(object + 0x48));
                    const u64 rd_b = render_data(R<u64>(R<u64>(object + 0x60) + 0x60));
                    if (rd_a == 0 || rd_b == 0) {
                        continue;
                    }
                    put_cb(1, {{R<u64>(s + 0x120), s, 0x120}});
                    put_srv(0, {{R<u64>(rd_a + 0x28), rd_a, 0x28}});
                    put_uav(0, {{R<u64>(rd_b + 0x30), rd_b, 0x30}});
                    dispatch((static_cast<u32>(amount) + 0xffu) >> 8, WetSiteElapse);
                }
                unlock_list(s);
            }
        }
        if (any) {
            wait();
        }
    }
    (void)dt;
    // ---- phase 2: the objects' boxes against the systems' boxes
    if (R<u32>(list_count_at) != 0) {
        set_shader(R<u64>(device + 0x1178));
        if (system_count != 0) {
            bool any = false;
            for (u32 i = 0; i < system_count; ++i) {
                const u64 s = R<u64>(systems + u64{i} * 8);
                if (R<s32>(s + 0x30) == 0) {
                    continue;
                }
                const u64 P = R<u64>(s + 0x28);
                if (R<s32>(s + 0x1d4) != 0 && P != 0 && !wet_objects.empty()) {
                    const u64 box = (static_cast<u64>(static_cast<s64>(R<s32>(s + 0x54)) ^ 1)) * 0x20;
                    const u64 hi = s + 0x220 + box, lo = s + 0x210 + box;
                    for (const u64 object : wet_objects) {
                        const u64 B = R<u64>(R<u64>(object + 0x38) + 0x28);
                        if (B == 0 || (R<u8>(B + 0x24) & 1) == 0) {
                            continue;
                        }
                        if (skip_gt(R<float>(B + 0x170), R<float>(hi)) || skip_lt(R<float>(B + 0x180), R<float>(lo)) || skip_gt(R<float>(B + 0x174), R<float>(hi + 4)) ||
                            skip_lt(R<float>(B + 0x184), R<float>(lo + 4)) || skip_gt(R<float>(B + 0x178), R<float>(hi + 8)) || skip_lt(R<float>(B + 0x188), R<float>(lo + 8))) {
                            continue;
                        }
                        std::array<u8, 0xc0> block{};
                        WetBuildIntersect(s, P, object, B, block);
                        update(R<u64>(s + 0x120), s + 0x60, block.data(), 0xc0);
                        wet_kind = 2;
                        wet_system = s;
                        wet_object = object;
                        wet_block = s + 0x60;
                        // the second shader resource: the object's wetness texture or the default one
                        u64 handle;
                        const u64 texture = R<u64>(object + 0x40);
                        if (texture == 0 || static_cast<u32>(R<u64>(texture + 0x50)) == 0 || (R<u64>(texture + 0x50) >> 32) == 0 || R<s32>(texture + 0x30) == 0 || R<s32>(texture + 0x58) == 0) {
                            handle = R<u64>(object + 0xf0);
                        } else {
                            handle = R<u64>(R<u64>(texture + 0x108) + 0x108);
                        }
                        if (handle == 0) {
                            handle = R<u64>(R<u64>(G + 0x38) + 0x38);
                        }
                        const u64 looked = HandleLookup(device, handle);
                        lock_list(s);
                        const u32 jobs = R<u32>(s + 0x1a8);
                        const u64 list = R<u64>(s + 0x1a0);
                        for (u32 j = 0; j < jobs; ++j) {
                            const u64 e = list + u64{j} * 0x20;
                            const u64 job = R<u64>(e);
                            const s32 amount = R<s32>(e + 0x18);
                            const u64 rd_a = render_data(R<u64>(job + 0x48));
                            const u64 rd_b = render_data(R<u64>(R<u64>(job + 0x60) + 0x60));
                            if (rd_a == 0 || rd_b == 0 || looked == 0) {
                                continue;
                            }
                            put_cb(1, {{R<u64>(s + 0x120), s, 0x120}});
                            put_srv(0, {{R<u64>(rd_a + 0x28), rd_a, 0x28}, {R<u64>(looked + 0x48), looked, 0x48}});
                            put_uav(0, {{R<u64>(rd_b + 0x30), rd_b, 0x30}});
                            dispatch((static_cast<u32>(amount) + 0xffu) >> 8, WetSiteIntersect);
                        }
                        unlock_list(s);
                    }
                }
                any = true;
            }
            if (any) {
                wait();
            }
        }
    }
    // ---- phase 3: the water modifier's force, and the readback
    const u64 water = R<u64>(F + 0x31ed0);
    if (water != 0 && R<s32>(water + 0x48) != 0 && system_count != 0) {
        const u64 def = R<u64>(R<u64>(G + 0x38) + 0x20);
        // exp-shadow-scene, default off: no force in the list can act: its dispatches would write what they read (wetness/rule.h). The list is the one the upload is made from
        const bool idle = live && Core::Vkb::Wet::Idle(R<u64>(water + 0x50), R<u32>(water + 0x48));
        bool any = false;
        for (u32 i = 0; i < system_count; ++i) {
            const u64 s = R<u64>(systems + u64{i} * 8);
            if (R<s32>(s + 0x30) == 0) {
                continue;
            }
            any = true;
            const u64 P = R<u64>(s + 0x28);
            if (R<s32>(s + 0x1d4) == 0 || P == 0) {
                continue;
            }
            const u64 box = (static_cast<u64>(static_cast<s64>(R<s32>(s + 0x54)) ^ 1)) * 0x20;
            const u64 hi = s + 0x220 + box, lo = s + 0x210 + box;
            const bool inside = !(skip_gt(R<float>(F + 0x31eb0), R<float>(hi)) || skip_lt(R<float>(F + 0x31ec0), R<float>(lo)) || skip_gt(R<float>(F + 0x31eb4), R<float>(hi + 4)) ||
                                  skip_lt(R<float>(F + 0x31ec4), R<float>(lo + 4)) || skip_gt(R<float>(F + 0x31eb8), R<float>(hi + 8)) || skip_lt(R<float>(F + 0x31ec8), R<float>(lo + 8)));
            u32 flags = 0;
            if (inside || ((flags = R<u32>(s + 0x1b8)) & 4) != 0) {
                if (live) {
                    WetTicketAcquire(s + 0x250);
                }
                lock_list(s);
                const u32 jobs = R<u32>(s + 0x1a8);
                const u64 list = R<u64>(s + 0x1a0);
                for (u32 j = 0; j < jobs; ++j) {
                    const u64 e = list + u64{j} * 0x20;
                    const u64 object = R<u64>(e);
                    u64 second = 0;
                    if (R<u32>(object + 0x68) > 0xd) {
                        const u64 c = R<u64>(R<u64>(object + 0x60) + 0x68);
                        second = c != def ? c : 0;
                    }
                    set_shader(R<u64>(device + 0x1188 + (second != 0 ? 0x10 : 0)));
                    const s32 amount = R<s32>(e + 0x18);
                    std::array<u8, 0x54> block{};
                    WetBuildForce(s, P, water, block);
                    update(R<u64>(s + 0x190), s + 0x130, block.data(), 0x54);
                    const u64 rd_a = render_data(R<u64>(object + 0x48));
                    const u64 rd_w = render_data(water);
                    const u64 rd_b = render_data(R<u64>(R<u64>(object + 0x60) + 0x60));
                    const u64 rd_c = second != 0 ? render_data(second) : 0;
                    if (rd_a == 0 || rd_w == 0 || rd_b == 0 || (second != 0 && rd_c == 0)) {
                        continue;
                    }
                    put_cb(1, {{R<u64>(s + 0x190), s, 0x190}});
                    put_uav(0, {{R<u64>(rd_b + 0x30), rd_b, 0x30}, {second != 0 ? R<u64>(rd_c + 0x30) : 0, second != 0 ? rd_c : 0, 0x30}});
                    put_srv(0, {{R<u64>(rd_a + 0x28), rd_a, 0x28}, {R<u64>(rd_w + 0x28), rd_w, 0x28}});
                    wet_kind = 3;
                    wet_system = s;
                    wet_water = water;
                    wet_block = s + 0x130;
                    if (const u32 groups = (static_cast<u32>(amount) + 0xffu) >> 8; !live || !Core::Vkb::Wet::LeaveOut(idle, groups)) {
                        dispatch(groups, WetSiteForce);
                    }
                }
                if (live) {
                    reinterpret_cast<std::atomic<s32>*>(s + 0x250)->fetch_sub(1, std::memory_order_acq_rel);
                }
                if ((R<u32>(s + 0x1b8) & 4) != 0) {
                    wait();
                }
                unlock_list(s);
                flags = R<u32>(s + 0x1b8);
            }
            if ((flags & 4) != 0) {
                lock_list(s);
                const u32 jobs = R<u32>(s + 0x1a8);
                const u64 list = R<u64>(s + 0x1a0);
                for (u32 j = 0; live && j < jobs; ++j) {
                    const u64 e = list + u64{j} * 0x20;
                    const u64 object = R<u64>(e);
                    if (R<u32>(object + 0x68) <= 0xd) {
                        continue;
                    }
                    const u64 c = R<u64>(R<u64>(object + 0x60) + 0x68);
                    if (c == def || c == 0) {
                        continue;
                    }
                    const u64 rd_c = render_data(c);
                    const u64 staging = R<u64>(e + 8);
                    const u64 destination = R<u64>(e + 0x10);
                    const u32 dwords = R<u32>(e + 0x18);
                    const u64 rd_s = staging != 0 ? render_data(staging) : 0;
                    if (rd_c == 0 || rd_s == 0 || destination == 0) {
                        continue;
                    }
                    wet_dispatches[3].fetch_add(1, std::memory_order_relaxed);
                    note(3);
                    vcall(0x88, R<u64>(rd_s + 0x20), R<u64>(rd_c + 0x20), 0, 0, 0);
                    u64 mapped[2] = {}; // the engine's mapped-subresource record is 16 bytes (pointer, row pitch, depth pitch)
                    const u64 status = reinterpret_cast<Virtual>(R<u64>(R<u64>(ctx) + 0x90))(ctx, R<u64>(rd_s + 0x20), 0, 1, 0, reinterpret_cast<u64>(mapped), 0);
                    if (static_cast<s32>(status) >= 0) {
                        std::memcpy(reinterpret_cast<void*>(destination), reinterpret_cast<const void*>(mapped[0]), u64{dwords} << 2);
                        vcall(0xc8, R<u64>(rd_s + 0x20), 0, 0, 0, 0);
                    }
                }
                if (live) {
                    W<u8>(s + 0x1b8, static_cast<u8>(R<u8>(s + 0x1b8) & 0xfbu));
                }
                unlock_list(s);
            }
        }
        if (any) {
            wait();
            if (live) {
                note(2);
                vcall(0xb8, 0, 0, 0, 0, 0);
            }
        }
    }
    // ---- the end: the lock, and the views are cleared
    if (live) {
        WetLockRelease(Wsys + 0x70);
    }
    const std::array<u64, 2> zeros{};
    set_srv(0, 2, zeros.data());
    set_uav(0, 2, zeros.data());
}

struct WConfig {
    bool on{false};
};
const WConfig& WCfg() {
    static const WConfig config = [] {
        WConfig c;
        const char* e = std::getenv("TLG_WET_GEN");
        c.on = e != nullptr ? *e != '0' : (GeneratorsDefaultOn() || OwnPassLoopsOn()); // A5: on under TLG_VKB again (was off since note 57); TLG_WET_GEN=0 turns it off
        return c;
    }();
    return config;
}

struct WStats {
    ViewStats v;
    u64 eligible{0};
    u64 loops_without_work{0};
};
WStats& WS() {
    static WStats stats;
    return stats;
}

// ------------------------------------------------------------------------------------------------------------------------------- B4: GPU instancing (cull and sort)
// FUN_01ee5130(H = the instance holder, F = the scene): the systems of the scene's instance list (F + 0x29e10) feed the GPU instancing path. Per frame: the holder's constant block, the
// per system ring updates (a memcpy of the CPU copy into the next mapped buffer of a ring of two and UpdateSubresource of it), the systems' uploads (FUN_01c458b0), then the dispatches:
// loop 1 (per system, shader index system + 0xa0), loop 2 (system + 0xa4, with the views and the shader cleared after it and the resource copies the flags 0x20000000 / 0x2000000 ask for),
// and, when the scene's pass mask F[0] is not zero, the scene constant block (F + 0 .. 0x5af copied to H + 0x10 and sent), loop 3 (one dispatch of 9 x count groups per system,
// device + 0x1368), the nine-pass loop 4 (a counter block H + 0x5d0 per pass and system, device + 0x1008 + system + 0xac), a wait and loop 5 (device + 0x1378). The context virtuals are
// table writes (graphics context: shader + 0x4670, constant buffers + 0x500, shader resources + 0x1980, unordered access views + 0x2098), UpdateSubresource and the dispatches
// (return addresses 0x1ee8a76, 0x1ee8ec4, 0x1ee94fc, 0x1ee95c5, 0x1ee9a35). First uses (the holder's objects, a system's render object and buffers, the rebuild flag) are the engine's.
// Decompiled and annotated in documents/tlg/native plan/stages/b4-instance.md.
constexpr u64 InstBegin = 0x01ee5130, InstEnd = 0x01ee9ac8;
constexpr u64 InstSite1 = 0x01ee8a76, InstSite2 = 0x01ee8ec4, InstSite3 = 0x01ee94fc, InstSite4 = 0x01ee95c5, InstSite5 = 0x01ee9a35;

struct InstPlan {
    bool scanned{false};
    bool no_work{false};
    std::vector<const char*> reasons;
    u64 holder{0}, scene{0}, device{0}, ctx{0};
    bool Ok() const { return scanned && reasons.empty(); }
    void Decline(const char* r) {
        for (const char* x : reasons) {
            if (x == r) {
                return;
            }
        }
        reasons.push_back(r);
    }
};

struct InstScanArgs {
    InstPlan* plan;
};

constexpr u32 InstSystemsMax = 4096;
std::array<std::atomic<u64>, 5> inst_dispatches{}; // by loop: 1, 2, 3, 4, 5

void ScanInst(InstScanArgs& a) {
    InstPlan& p = *a.plan;
    const u64 H = p.holder, F = p.scene;
    p.scanned = true;
    if (R<u64>(F + 0x29e10) == 0) {
        p.no_work = true;
        return;
    }
    p.device = R<u64>(Global(GlobalDevice));
    p.ctx = p.device != 0 ? R<u64>(p.device + 0x2d8) : 0;
    if (p.device == 0 || p.ctx == 0) {
        p.Decline("no device context");
        return;
    }
    const u64 object = R<u64>(H);
    const u64 block = R<u64>(H + 8);
    if (object == 0 || block == 0 || R<u64>(object + 0x38) == 0 || R<u64>(block + 0x10) == 0 || R<u64>(block) == 0) {
        p.Decline("the instance holder is not set up yet (the loop creates its objects at first use)");
        return;
    }
    u32 guard = 0;
    for (u64 node = R<u64>(F + 0x29e10); node != 0; node = R<u64>(node), ++guard) {
        if (guard > InstSystemsMax) {
            p.Decline("the system list is not plausible");
            return;
        }
        const u64 sys = R<u64>(node + 8);
        if (sys == 0) {
            p.Decline("a system without its object");
            return;
        }
        const u32 flags = R<u32>(sys + 0x40);
        const u64 rd = R<u64>(sys + 0x38);
        if (NativePhysicsTrico::DbgViewCheckOn()) {
            NativePhysicsTrico::DbgInstNote(sys, (flags & 0x40000000u) != 0 ? "B4 scan sees the mark (declines: the engine loop refreshes)" : "B4 scan visits");
        }
        if (NativePhysicsTrico::InstPendingClaimed(sys)) {
            p.Decline("a system with a source change published after the refresh claimed its mark (TLG_INST_CLAIM)");
            return;
        }
        if (static_cast<s32>(flags) < 0 || rd == 0 || (flags & 0x40000000u) != 0) {
            p.Decline("a system's render object is not ready (the loop creates or rebuilds it)");
            return;
        }
        if (R<u64>(rd + 0x28) == 0) {
            p.Decline("a system's render object is not ready (the loop creates or rebuilds it)");
            return;
        }
        if ((flags & 0x20000000u) != 0 && R<u64>(rd + 0x2a0) == 0) {
            p.Decline("a resource copy target is not created yet (the loop creates it at first use)");
            return;
        }
        if ((flags & 0x2000000u) != 0 && R<u64>(rd + 0x2a8) == 0) {
            p.Decline("a resource copy target is not created yet (the loop creates it at first use)");
            return;
        }
        const s32 count = R<s32>(R<u64>(rd + 0x28) + 0x48);
        if (count != 0 && (R<u8>(sys + 0x43) & 1) == 0 && (R<u32>(sys + 0xa0) != 0 || R<u32>(sys + 0xa4) != 0)) {
            // loops 1 and 2: the shapes the engine asserts on are declined (no views, too many views)
            const u32 srvs = R<u32>(rd + 0xa8), uavs = R<u32>(rd + 0xc0);
            if (srvs == 0 || srvs >= 0x80 || uavs == 0 || uavs > 8) {
                p.Decline("a system with a view count the engine asserts on");
                return;
            }
        }
        if (count != 0 && R<u32>(F) != 0) {
            // loop 4: the views of the nine passes
            const s32 n = R<s32>(rd + 0x38);
            const u64 current = R<u64>(R<u64>(rd + 0xb8) + u64{R<u32>(rd + 0x20)} * 8);
            if (n < 0 || n >= 0x7f || R<u32>(rd + 0x50) + 2 > 8 || current == 0) {
                p.Decline("a system with a view count the engine asserts on");
                return;
            }
        }
    }
}


// ------------------------------------------------------------------------------------------------------------------------------- C8h: the instancing producer
// C8h (native plan/c8/c8f-dispatch-native-contract.md section 5.5; TLG_C8_PASSES=instancing with TLG_C8_MODE=verify|outcheck|pilot; default off, not in
// `all`): the dispatches of GenerateInst as explicit descriptions (Core::Vkb::Compute::DispatchDesc), issued with DispatchNative.
//   description  per dispatch, from the generator's own writes: a shadow of the compute tables (ctx + 0x500 .. 0x20d8 and the shader word + 0x4670) taken
//                from the context when the pass starts and updated by every put / set_shader of the generator (the slots it never writes, the samplers among
//                them, stay as the context held them: nothing else writes them during the pass). A constant buffer the pass updated (UpdateSubresource, or
//                the dry run's staged block) is bound as owned bytes, the snapshot of what the update sent (the resource's size from its source, at the
//                update), naming the object; one the pass did not update is the engine's (bound where it renamed it). Counter starts: ctx + 0x20d8 per UAV
//                slot as the pass starts (the generator never writes them: inherited from the last SetCsUavs), GDS base ctx + 0x130b8. Groups as the game
//                asks (the backend widens the grid_x module itself; the record keeps the game's 1 x 1 x 1).
//   pilot        GenerateInst runs live (its context words, ring copies, UpdateSubresource, uploads, copies and waits are the engine-visible work of the pass:
//                the counted adapters ctx_setter (table words), update_subresource; the copies and uploads are the loop's own engine calls) and each
//                dispatch is replaced: the pending Maps taken, DispatchNative, DispatchContextEffects (stamps, a buffer UAV's view + 0x84, ctx + 0x4f18,
//                ctx + 0x34 / + 0x3c). A refusal: that dispatch and the rest of the pass legacy (at the first: the pass's fallback; later: the leak gate).
//                A Submit failure switches the family off.
//   verify       GenerateInst runs live with the compute reference sink; per dispatch, before it: the description and the candidate's effects over a copy of
//                the context; after it: DescribeNative, the reference's record, and the boundary (the copy against the context, bytes 0 .. 0x13100; the
//                noted object words against the objects now). Paired in dispatch order.
//   outcheck     a sampled verify instance. A dry run first (GenerateInst on a private copy of the context, nothing engine-visible) gives the descriptions
//                and the targets: the buffers behind every UAV the pass binds (texture UAVs by view), the pass's GDS counter range when a dispatch binds the
//                GDS. Then the reference (the live verify run), R, the targets back, the live run's descriptions replayed natively, N.
//                TLG_C8_OUTCHECK_CONTROL=aa (the A/A control, buffer targets only): before the live run, the dry run's descriptions twice natively from the
//                same pre-state (N1 as the reference, N2), then the pre-state back (Meta::poison with no ranges) and the live run; a difference there is
//                inherent to the shaders (append order), before any native compare is trusted. TLG_C8_OUTCHECK_CONTROL=1..4: the first owned byte of
//                the first dispatch flipped in the native replay (a positive control).
constexpr u32 C8IcCtxBytes = 0x13100;          // (the context words the backend reads end at + 0x130e8)
constexpr u32 C8IcShadowBytes = 0x4678;        // the compute tables (+ 0x500 .. 0x20f8) and the shader word (+ 0x4670)
constexpr u64 C8IcView = 0x7d00, C8IcViewAA = 0x7daa; // outcheck Meta.view keys
// C8h: at most this many targets per check (every one saved, restored and compared); images also take a shadow image of the stream's pool (16). The memory
// is the stream's budget (TLG_C8_OUTCHECK_MB: four copies of every buffer target), which skips a larger check itself (counted by the stream).
constexpr u32 C8IcMaxTargets = 512, C8IcMaxImageTargets = 16;

/// One run of the family over the pass (thread-local): role 1 pilot, 2 verify reference, 3 dry run (descriptions only)
struct C8IcRun {
    u32 role{0};
    u64 ctx{0};
    std::vector<u8> shadow;                                   // the compute tables as the generator left them
    std::array<u32, 8> counts{};                              // ctx + 0x20d8 as the pass starts
    u32 gds_base{0};
    std::unordered_map<u64, std::pair<u32, u32>> updated;     // constant buffer object -> (offset, size) of its last update's bytes in `bytes`
    std::vector<u8> bytes;
    std::vector<Core::Vkb::Compute::DispatchDesc> descs;      // per dispatch, in order (verify, dry run)
    std::vector<std::array<u32, 3>> groups;
    std::vector<u64> sites;
    bool short_update{false};                                 // a dry-run staged block shorter than its resource (its descriptions cannot be replayed)
    // pilot
    bool native_off{false}, failed{false};
    u32 emitted{0}, legacy{0};
    const char* why{nullptr};
    // verify
    Core::C8::PassRecord* ref{nullptr};
    Core::C8::PassRecord ref_out, cand_out;
    size_t records_before{0};
    std::vector<u8> scratch;
    std::vector<std::pair<u64, u32>> writes;
    bool described_all{true}, unresolved{false};
    u32 captured{0}, issued{0}, puts{0}, updates{0};
    // C8 native leaves (TLG_C8_NATIVE_LEAVES=1): the pass's UpdateSubresource calls made natively / still by the engine (pilot), table words written / found
    // already holding the value (pilot: the native leaf skips the write)
    u32 leaf_updates{0}, engine_updates{0}, leaf_puts{0}, leaf_puts_same{0};
    // outcheck (C8h2): the targets and meta planned from the dry run; the check begins at the pass's first dispatch (after the generator's CPU work before it:
    // the holder and ring updates and the systems' uploads, which write buffers the dispatches read), so that the restored pre-state is the one both compared
    // passes start from
    std::vector<Core::Vkb::Stream::Outcheck::Target> oc_targets;
    Core::Vkb::Stream::Outcheck::Meta oc_meta{};
    Core::Vkb::Stream::Outcheck::Check* oc{nullptr};
    bool oc_planned{false}, oc_started{false};
    void Reset(u32 r, u64 c) {
        role = r, ctx = c;
        shadow.assign(reinterpret_cast<const u8*>(c), reinterpret_cast<const u8*>(c) + C8IcShadowBytes);
        for (u32 s = 0; s < 8; ++s) {
            counts[s] = R<u32>(c + 0x20d8 + 4 * s);
        }
        gds_base = R<u32>(c + 0x130b8);
        updated.clear(), bytes.clear(), descs.clear(), groups.clear(), sites.clear();
        short_update = false;
        native_off = failed = false;
        emitted = legacy = 0;
        why = nullptr;
        ref = nullptr;
        ref_out = {}, cand_out = {};
        records_before = 0;
        writes.clear();
        described_all = true, unresolved = false;
        captured = issued = puts = updates = 0;
        leaf_updates = engine_updates = leaf_puts = leaf_puts_same = 0;
        oc_targets.clear();
        oc_meta = {};
        oc = nullptr;
        oc_planned = oc_started = false;
    }
};
thread_local C8IcRun t_c8_ic;

struct C8IcState {
    std::atomic<u64> seq{0};
    std::atomic<bool> disabled{false};
    std::atomic<u64> passes{0}, native_passes{0}, native_dispatches{0}, submit_failed{0}, refused_at_first{0}, tail_passes{0}, tail_dispatches{0};
    std::atomic<u64> ref_issued{0}, ref_captured{0}, described{0}, describe_refused{0}, variant_missing{0}, unresolved{0};
    std::atomic<u64> boundary_dispatches{0}, boundary_differs{0}, object_words_differ{0};
    std::atomic<u64> adapter_puts{0}, adapter_updates{0}, owned_blocks{0}, engine_blocks{0}, inherited_counts{0};
    // C8 native leaves (TLG_C8_NATIVE_LEAVES=1): pilot: native updates / engine updates left (another resource shape) / native table words (of which the
    // value was already there); verify: leaf compares, context differences, device differences, not modelled (the engine's only)
    std::atomic<u64> leaf_updates{0}, leaf_engine_updates{0}, leaf_puts{0}, leaf_puts_same{0};
    std::atomic<u64> leaf_compared{0}, leaf_ctx_differs{0}, leaf_device_differs{0}, leaf_not_modelled{0};
    std::atomic<u64> oc_seen{0}, oc_sampled{0}, oc_native_passes{0}, oc_aa_passes{0}, oc_aborted{0}, oc_gds_targets{0};
    std::atomic<u64> oc_begun{0}, oc_targets{0}, oc_target_bytes{0}, oc_targets_max{0}, oc_target_bytes_max{0}, oc_controls{0}; // checks begun: targets and bytes compared
    std::atomic<u64> oc_not_begun{0}, oc_aa_final_native{0}, oc_aa_final_failed{0}, oc_multiset_targets{0};
    struct LabelStats {
        u64 targets{}, bytes{}, min_bytes{~0ull}, max_bytes{}, multiset{};
    };
    std::map<u32, LabelStats> by_label; // (mutex) the targets of begun checks by label (loop << 4 | UAV slot)
    std::array<std::atomic<u64>, static_cast<size_t>(Core::Vkb::Compute::NativeWhy::Count)> refusals{};
    std::mutex mutex;
    std::map<u32, u64> diff_offsets; // the first differing context offset of a boundary difference -> dispatches (at most 64 offsets)
};
C8IcState& C8Ic() {
    static C8IcState state;
    return state;
}
Core::Vkb::Graphics::ObjectRef C8IcRef(u64 object) {
    if (object == 0 || !IsHeapPointer(object) || (object & 7) != 0) {
        return {}; // (an unused slot can hold any word: never dereferenced, as the backend's SlotObject)
    }
    return {.object = object, .id = R<u64>(object + 0x10), .pointer_gen = Core::Vkb::ObjectPointerGen(object)};
}
const char* C8IcWhy(Core::Vkb::Compute::NativeWhy why) {
    static constexpr const char* names[] = {"vkb_not_ready", "vkb_no_shader", "vkb_variant_missing", "vkb_slot_missing", "vkb_flat_unresolved",
                                            "vkb_unsupported", "vkb_hand_over", "vkb_object_stale", "vkb_queue_mismatch", "vkb_zero_groups"};
    const u32 i = static_cast<u32>(why);
    return i < std::size(names) ? names[i] : "vkb_unknown";
}
/// The generator wrote a table word (`address` inside the shadow; 8 bytes)
void C8IcPut(C8IcRun& run, u32 address, u64 value) {
    if (address + 8 <= run.shadow.size()) {
        std::memcpy(run.shadow.data() + address, &value, 8);
        ++run.puts;
    }
}
/// The pass updated constant buffer `resource` with `size` bytes at `source` (the snapshot the update sends: the resource's own size)
void C8IcUpdate(C8IcRun& run, u64 resource, const u8* source, u32 size) {
    ++run.updates;
    const u32 need = R<u32>(resource + 0x180);
    if (size < need) {
        run.short_update = true;
        run.updated.erase(resource); // (bound as the engine's: only a live run's update is complete)
        return;
    }
    const u32 at = static_cast<u32>(run.bytes.size());
    run.bytes.insert(run.bytes.end(), source, source + need);
    run.updated[resource] = {at, need};
}
// ------------------------------------------------------------------------------------------------------------------------------- C8 native leaves: instancing
// TLG_C8_NATIVE_LEAVES=1 with TLG_C8_PASSES=instancing. The generator's UpdateSubresource of a dynamic constant buffer (resource + 0x124 == 1, + 0x188 bit 2;
// the context's virtual + 0xd0 is JsDeviceContext_UpdateSubresource 0x02480f90, whose buffer branch is: + 0x2c = ctx + 0x47ac, a frame ring block of + 0x180
// bytes (AllocFrameGarlic 0x02476350, align 0x10), the source copied, the descriptor words + 0x60 / 0x64 / 0x68 / 0x6c, a new version + 0x160) made natively
// (WriteRename, as W3's resource set leaf); another shape, or another virtual, calls the engine (a counted adapter). The port hook of 0x02480f90 does nothing
// for this shape (the engine's function runs), so nothing it announces is skipped. Verify: before the engine's call the expected bytes (the source) and a
// copy of the context; after it the context (every byte of 0 .. 0x13100: the leaf writes none) and the buffer (C8LeafBufferDiff); a difference enters the
// instance's records (tag 0x3d << 16 | leaf ordinal: reference the code, candidate 0), so the instance is a mismatch.
constexpr u64 C8IcDeviceUpdate = 0x02480f90; // JsDeviceContext_UpdateSubresource
bool C8IcLeafModelled(u64 ctx, u64 resource) {
    return resource != 0 && IsHeapPointer(resource) && R<s32>(resource + 0x124) == 1 && (R<u8>(resource + 0x188) & 4) != 0 && R<u32>(resource + 0x180) != 0 &&
           R<u64>(R<u64>(ctx) + 0xd0) == Global(C8IcDeviceUpdate);
}
/// The native leaf: what the engine's buffer branch writes (resource modelled: C8IcLeafModelled)
void C8IcLeafUpdate(u64 ctx, u64 resource, u64 source) {
    const u32 size = R<u32>(resource + 0x180);
    const u64 holder = R<u64>(Global(GlobalDeviceHolder));
    const u64 block = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64)>(Global(FunctionAllocFrameGarlic))(R<u64>(holder + 0x10238), size, 0x10);
    std::memcpy(reinterpret_cast<void*>(block), reinterpret_cast<const void*>(source), size);
    WriteRename(resource, block, size, R<u32>(ctx + 0x47ac));
}
/// Verify: the engine's update (`engine`) checked against the native leaf's expected effects; 0 equal (or not modelled), else the difference code
template <class Engine>
u32 C8IcLeafVerifyUpdate(u64 ctx, u64 resource, u64 source, Engine&& engine) {
    C8IcState& z = C8Ic();
    if (!C8IcLeafModelled(ctx, resource)) {
        z.leaf_not_modelled.fetch_add(1, std::memory_order_relaxed);
        engine();
        return 0;
    }
    const u32 size = R<u32>(resource + 0x180);
    thread_local std::vector<u8> expected, copy;
    expected.assign(reinterpret_cast<const u8*>(source), reinterpret_cast<const u8*>(source) + size);
    copy.assign(reinterpret_cast<const u8*>(ctx), reinterpret_cast<const u8*>(ctx) + C8LeafCtxBytes);
    const s64 version_before = R<s64>(resource + 0x160);
    const u32 stamp = R<u32>(ctx + 0x47ac);
    engine();
    z.leaf_compared.fetch_add(1, std::memory_order_relaxed);
    u32 code = C8LeafCtxDiff(reinterpret_cast<const u8*>(ctx), copy.data());
    if (code != 0) {
        z.leaf_ctx_differs.fetch_add(1, std::memory_order_relaxed);
        C8LeafDiffer("ic_update", "ctx", code & 0x7fffffffu);
        return code;
    }
    if (const u32 dev = C8LeafBufferDiff(resource, size, version_before, stamp, expected.data()); dev != 0) {
        z.leaf_device_differs.fetch_add(1, std::memory_order_relaxed);
        C8LeafDiffer("ic_update", "device", dev);
        return 0x40000000u | dev;
    }
    return 0;
}

// ------------------------------------------------------------------------------------------------------------------------------- C8 native leaves: ViewConstants
// TLG_C8_NATIVE_LEAVES=1 (native plan/c8/c8q-view-constants-leaf.md): RenderDev_UpdateViewConstants 0x01c90e20 (block, ctx, view, previous, lod) as port code:
// the body is an instruction-level translation of the engine's (native_view_constants_body.inc, generated from out/eboot.elf), so its floats are the engine's
// bit for bit (one IEEE single operation per instruction in its operand order, no contraction: the build has no FMA target and the operations are
// contract-off); its last call, UpdateSubresource(ctx, block + 0x2b0, 0, 0, block), is the instancing leaf's native rename when the buffer has that shape
// (C8IcLeafModelled), else the engine's virtual (a counted adapter). Verify: the body over a copy of the block (the buffer update dry: its bytes kept), then
// the engine's call; compared: the block's 0x2b0 bytes, the context (0 .. 0x13100), the buffer (C8LeafBufferDiff against the dry bytes).
struct C8VcStats {
    std::atomic<u64> native{0}, native_engine_update{0}, engine{0}, compared{0}, block_differs{0}, ctx_differs{0}, device_differs{0}, not_modelled{0};
};
C8VcStats& C8Vc() {
    static C8VcStats stats;
    return stats;
}
using C8VcUpdate = void (*)(void* user, u64 ctx, u64 buffer, u64 block);
#if defined(__GNUC__) && !defined(__clang__)
__attribute__((optimize("fp-contract=off")))
#endif
void C8VcBody(u64 block, u64 ctx, u64 view, u32 previous, float lod, C8VcUpdate update_fn, void* user) {
#if defined(__clang__)
#pragma clang fp contract(off)
#endif
    using V8 = std::array<u32, 8>;
    std::array<V8, 16> y{};
    alignas(32) std::array<u8, 0x180> stack{};
    u64 rax = 0, rcx = previous, rdx = view, rbx = 0, rsi = ctx, rdi = block, rbp = 0, r8 = 0, r9 = 0, r10 = 0, r11 = 0, r12 = 0, r13 = 0, r14 = 0, r15 = 0;
    u64 rsp = reinterpret_cast<u64>(stack.data());
    bool zf = false, cf = false;
    y[0][0] = std::bit_cast<u32>(lod);
    const auto G = [](u64 ghidra) { return Global(ghidra); };
    const auto F = [](u32 bits) { return std::bit_cast<float>(bits); };
    const auto ld32 = [](u64 a) { u32 v; std::memcpy(&v, reinterpret_cast<const void*>(a), 4); return v; };
    const auto ld64 = [](u64 a) { u64 v; std::memcpy(&v, reinterpret_cast<const void*>(a), 8); return v; };
    const auto st32 = [](u64 a, u64 v) { const u32 x = static_cast<u32>(v); std::memcpy(reinterpret_cast<void*>(a), &x, 4); };
    const auto st64 = [](u64 a, u64 v) { std::memcpy(reinterpret_cast<void*>(a), &v, 8); };
    const auto ld = [](V8& t, u64 a, int lanes) { std::memcpy(t.data(), reinterpret_cast<const void*>(a), 4ull * lanes); };
    const auto st = [](const V8& t, u64 a, int lanes) { std::memcpy(reinterpret_cast<void*>(a), t.data(), 4ull * lanes); };
    const auto fop = [](u32 a, u32 b, char op) -> u32 {
        volatile float x = std::bit_cast<float>(a), z = std::bit_cast<float>(b); // (volatile: each operation alone, never fused or reordered)
        float r;
        switch (op) {
        case '*': r = x * z; break;
        case '+': r = x + z; break;
        case '-': r = x - z; break;
        default: r = x / z; break;
        }
        return std::bit_cast<u32>(r);
    };
    const auto flt = [](u32 a, u32 b) { return std::bit_cast<float>(a) < std::bit_cast<float>(b); };
    const auto update = [&](u64 c, u64 buffer, u64 source) { update_fn(user, c, buffer, source); };
    (void)rbx, (void)rbp, (void)r12, (void)r13, (void)r14, (void)r15, (void)F;
#include "native_view_constants_body.inc"
}
/// The engine's ViewConstants (the reference, and the fallback)
void C8VcEngine(u64 block, u64 ctx, u64 view, u32 previous, float lod) {
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u32, float)>(Global(0x01c90e20))(block, ctx, view, previous, lod);
}
} // namespace

/// C8 native leaves: see C8VcBody. `family` (a Core::C8::Pass value): the leaf runs only with TLG_C8_NATIVE_LEAVES=1, the family on and Live(): its pilot
/// makes the native leaf (an engine update left is noted as the family's ViewConstants adapter), verify / outcheck the engine's call checked against it.
/// Otherwise the engine's call, as before.
void C8ViewConstants(u64 block, u64 ctx, u64 view, u32 previous, float lod, u32 family) {
    namespace CC = Core::C8;
    const CC::Pass pass = static_cast<CC::Pass>(family);
    C8VcStats& st = C8Vc();
    if (!C8NativeLeavesOn() || !CC::PassOn(pass) || !CC::Live()) {
        C8VcEngine(block, ctx, view, previous, lod);
        return;
    }
    if (CC::PilotOn(pass)) {
        struct U {
            bool engine{false};
        } u;
        C8VcBody(block, ctx, view, previous & 0xff, lod,
                 [](void* user, u64 c, u64 buffer, u64 source) {
                     if (C8IcLeafModelled(c, buffer)) {
                         C8IcLeafUpdate(c, buffer, source);
                     } else {
                         static_cast<U*>(user)->engine = true;
                         ::Core::NativeDraw::UpdateSubresource(c, buffer, source); // (C8 JS leaves: UpdateSubresource; the switch off: the virtual as before)
                     }
                 },
                 &u);
        st.native.fetch_add(1, std::memory_order_relaxed);
        if (u.engine) {
            st.native_engine_update.fetch_add(1, std::memory_order_relaxed);
            CC::NoteAdapter(pass, CC::AdapterKind::ViewConstants);
        }
        return;
    }
    // verify: the leaf over a copy of the block (the update dry), then the engine's call, compared
    const u64 buffer = R<u64>(block + 0x2b0);
    if (!C8IcLeafModelled(ctx, buffer)) {
        st.not_modelled.fetch_add(1, std::memory_order_relaxed);
        st.engine.fetch_add(1, std::memory_order_relaxed);
        C8VcEngine(block, ctx, view, previous, lod);
        return;
    }
    const u32 size = R<u32>(buffer + 0x180);
    const u32 span = std::max<u32>(0x2b8, size);
    thread_local std::vector<u8> copy, ctx_copy, expected;
    copy.assign(reinterpret_cast<const u8*>(block), reinterpret_cast<const u8*>(block) + span);
    struct D {
        std::vector<u8>* expected;
        u32 size;
        bool called{false};
    } d{&expected, size};
    C8VcBody(reinterpret_cast<u64>(copy.data()), ctx, view, previous & 0xff, lod,
             [](void* user, u64, u64, u64 source) {
                 D& dd = *static_cast<D*>(user);
                 dd.expected->assign(reinterpret_cast<const u8*>(source), reinterpret_cast<const u8*>(source) + dd.size);
                 dd.called = true;
             },
             &d);
    ctx_copy.assign(reinterpret_cast<const u8*>(ctx), reinterpret_cast<const u8*>(ctx) + C8LeafCtxBytes);
    const s64 version_before = R<s64>(buffer + 0x160);
    const u32 stamp = R<u32>(ctx + 0x47ac);
    C8VcEngine(block, ctx, view, previous, lod);
    st.engine.fetch_add(1, std::memory_order_relaxed);
    st.compared.fetch_add(1, std::memory_order_relaxed);
    if (std::memcmp(reinterpret_cast<const void*>(block), copy.data(), 0x2b0) != 0) {
        u32 at = 0;
        while (at + 4 <= 0x2b0 && std::memcmp(reinterpret_cast<const u8*>(block) + at, copy.data() + at, 4) == 0) {
            at += 4;
        }
        st.block_differs.fetch_add(1, std::memory_order_relaxed);
        C8LeafDiffer("view_constants", "block", at);
    } else if (const u32 code = C8LeafCtxDiff(reinterpret_cast<const u8*>(ctx), ctx_copy.data()); code != 0) {
        st.ctx_differs.fetch_add(1, std::memory_order_relaxed);
        C8LeafDiffer("view_constants", "ctx", code & 0x7fffffffu);
    } else if (const u32 dev = !d.called ? 8u : C8LeafBufferDiff(buffer, size, version_before, stamp, expected.data()); dev != 0) {
        st.device_differs.fetch_add(1, std::memory_order_relaxed);
        C8LeafDiffer("view_constants", "device", dev);
    }
}
void C8SpotViewConstants(u64 block, u64 ctx, u64 view, u32 previous, float lod) {
    C8ViewConstants(block, ctx, view, previous, lod, static_cast<u32>(Core::C8::Pass::Spot));
}
nlohmann::json C8ViewConstantsReport() {
    const C8VcStats& st = C8Vc();
    const auto v = [](const std::atomic<u64>& a) { return a.load(std::memory_order_relaxed); };
    return {{"on", C8NativeLeavesOn()}, {"native", v(st.native)}, {"native_engine_update", v(st.native_engine_update)}, {"engine", v(st.engine)},
            {"verify_compared", v(st.compared)}, {"verify_block_differs", v(st.block_differs)}, {"verify_ctx_differs", v(st.ctx_differs)},
            {"verify_device_differs", v(st.device_differs)}, {"verify_not_modelled", v(st.not_modelled)}};
}
namespace {

/// The description of the dispatch about to be made, from the shadow
void C8IcDescribe(C8IcRun& run, u32 x, u32 y, u32 z, Core::Vkb::Compute::DispatchDesc& d) {
    namespace CP = Core::Vkb::Compute;
    namespace CG = Core::Vkb::Graphics;
    C8IcState& st = C8Ic();
    const auto word = [&](u32 address) { u64 v = 0; std::memcpy(&v, run.shadow.data() + address, 8); return v; };
    d.Clear();
    d.queue = CP::DispatchDesc::Queue::Graphics;
    d.x = x, d.y = y, d.z = z;
    d.cs = C8IcRef(word(0x4670));
    d.gds_base = run.gds_base;
    for (u32 s = 0; s < 128; ++s) {
        if (const CG::ObjectRef r = C8IcRef(word(0x1980 + s * 8)); r.object != 0) {
            d.slots.push_back({.kind = 1, .slot = static_cast<u8>(s), .object = r});
        }
    }
    for (u32 s = 0; s < 16; ++s) {
        if (const CG::ObjectRef r = C8IcRef(word(0x2000 + s * 8)); r.object != 0) {
            d.slots.push_back({.kind = 2, .slot = static_cast<u8>(s), .object = r});
        }
    }
    for (u32 s = 0; s < 16; ++s) {
        const CG::ObjectRef r = C8IcRef(word(0x500 + s * 8));
        if (r.object == 0) {
            continue;
        }
        if (const auto it = run.updated.find(r.object); it != run.updated.end()) {
            const u32 at = static_cast<u32>(d.constants.size());
            d.constants.insert(d.constants.end(), run.bytes.begin() + it->second.first, run.bytes.begin() + it->second.first + it->second.second);
            d.slots.push_back({.kind = 3, .slot = static_cast<u8>(s), .cb = {.kind = CG::ConstRange::Kind::Owned, .offset = at, .size = it->second.second, .buffer = r}});
            st.owned_blocks.fetch_add(1, std::memory_order_relaxed);
        } else {
            d.slots.push_back({.kind = 3, .slot = static_cast<u8>(s), .cb = {.kind = CG::ConstRange::Kind::Engine, .buffer = r}});
            st.engine_blocks.fetch_add(1, std::memory_order_relaxed);
        }
    }
    for (u32 s = 0; s < 8; ++s) {
        if (const CG::ObjectRef r = C8IcRef(word(0x2098 + s * 8)); r.object != 0) {
            d.slots.push_back({.kind = 4, .slot = static_cast<u8>(s), .object = r, .initial_count = run.counts[s]});
            st.inherited_counts.fetch_add(run.counts[s] != ~0u ? 1 : 0, std::memory_order_relaxed);
        }
    }
}
/// The family's part of a dispatch of the generator (before it). True: taken (natively, or recorded only by a dry run): the legacy dispatch is not made.
void C8IcOutcheckStart(C8IcRun& run);
bool C8IcDispatch(C8IcRun& run, u32 x, u32 y, u32 z, u64 site) {
    namespace CP = Core::Vkb::Compute;
    namespace CG = Core::Vkb::Graphics;
    namespace CC = Core::C8;
    if ((run.role == 2 || run.role == 4) && run.oc_planned && !run.oc_started) {
        C8IcOutcheckStart(run); // (the pass's first dispatch: the pre-state saved here)
    }
    if (run.role == 4) { // the A/A's first native pass: the live generator's dispatches natively (as the pilot), the descriptions kept for the second
        C8IcDescribe(run, x, y, z, run.descs.emplace_back());
        run.groups.push_back({x, y, z}), run.sites.push_back(site);
        if (run.native_off) {
            ++run.legacy;
            return false;
        }
        NativeDraw::FlushPendingMaps();
        const CP::DispatchResult res = CP::DispatchNativeEx(run.descs.back(), CG::Site{.ghidra = site, .family = static_cast<u8>(CC::Pass::Instancing)}); // (rev3 C1)
        if (res.outcome != CG::DrawOutcome::Recorded) {
            run.native_off = true;
            ++run.legacy;
            return res.outcome == CG::DrawOutcome::Dropped; // (dropped while resolved: not issued again; refused: this one and the rest legacy)
        }
        ++run.emitted;
        NativeDraw::DispatchContextEffects(run.ctx, x, y, z, false, true);
        return true;
    }
    if (run.role == 3) {
        C8IcDescribe(run, x, y, z, run.descs.emplace_back());
        run.groups.push_back({x, y, z}), run.sites.push_back(site);
        return true;
    }
    if (run.role == 1) {
        if (run.native_off) {
            ++run.legacy;
            return false;
        }
        thread_local CP::DispatchDesc desc;
        C8IcDescribe(run, x, y, z, desc);
        NativeDraw::FlushPendingMaps(); // (TakeDispatch takes this thread's pending Map before each dispatch)
        const CP::DispatchResult res = CP::DispatchNativeEx(desc, CG::Site{.ghidra = site, .family = static_cast<u8>(CC::Pass::Instancing)}); // (rev3 C2 / C4)
        if (res.outcome == CG::DrawOutcome::Rejected) {
            run.why = run.why != nullptr ? run.why : res.why == CP::NativeWhy::Count ? "vkb_refused_at_dispatch" : C8IcWhy(res.why);
            run.native_off = true;
            ++run.legacy;
            return false; // (this dispatch and the rest of the pass legacy)
        }
        ++run.emitted;
        if (res.outcome == CG::DrawOutcome::Dropped) { // (dropped on THIS thread: no other worker's drop can move it)
            run.failed = true;
            run.native_off = true;
        }
        NativeDraw::DispatchContextEffects(run.ctx, x, y, z, false, true);
        return true;
    }
    if (run.role == 2) {
        C8IcDescribe(run, x, y, z, run.descs.emplace_back());
        run.groups.push_back({x, y, z}), run.sites.push_back(site);
        std::memcpy(run.scratch.data(), reinterpret_cast<const void*>(run.ctx), C8IcCtxBytes);
        run.writes.clear();
        NativeDraw::DispatchContextEffects(reinterpret_cast<u64>(run.scratch.data()), x, y, z, false, false, &run.writes);
        run.records_before = run.ref->draws.size();
    }
    return false;
}
Core::C8::SideEffect C8IcEffect(u32 tag, const void* bytes, u32 size) {
    u32 low = 0;
    if (size <= 4) {
        std::memcpy(&low, bytes, size);
    } else {
        low = static_cast<u32>(Core::C8::Hash64(bytes, size));
    }
    return {Core::C8::Effect::Other, (u64{tag} << 32) | low};
}
/// Verify, after the reference's dispatch: the pair and the boundary entries
void C8IcAfter(C8IcRun& run) {
    namespace CP = Core::Vkb::Compute;
    namespace CC = Core::C8;
    if (run.role != 2) {
        return;
    }
    C8IcState& z = C8Ic();
    const u32 i = run.issued++;
    const bool captured = run.ref->draws.size() != run.records_before;
    run.captured += captured ? 1 : 0;
    const auto put = [](CC::PassRecord& out, const CC::DrawRecord& src) {
        CC::DrawRecord& r = out.draws.emplace_back(src);
        r.epoch = out.id.epoch;
        r.frame = out.id.frame;
        r.view = out.id.view;
        r.pass_index = out.id.pass_index;
        r.ordinal = static_cast<u32>(out.draws.size() - 1);
    };
    thread_local CC::DrawRecord described;
    described = CC::DrawRecord{};
    const CP::DispatchDesc& d = run.descs.back();
    bool have = CP::DescribeNative(d, described), placeholder = false; // (after the reference: it compiled the variant if the module had none)
    (have ? z.described : z.describe_refused).fetch_add(1, std::memory_order_relaxed);
    if (!have) {
        run.described_all = false;
        CP::NativeWhy w{};
        if (!CP::CanDispatchNative(d, &w) && w == CP::NativeWhy::VariantMissing && captured) {
            described = CC::DrawRecord{}; // the reference's variant exists now and the candidate's key finds none: the keys differ (a mismatch)
            const std::array<u32, 8> words = {0x10u, d.x, d.y, d.z, 0u, 0u, 0xffffffffu, 0xffffffffu};
            described.SetState(words.data(), static_cast<u32>(words.size()));
            described.args = {d.x, d.y, 0, d.z, CC::ArgsKind::Dispatch};
            placeholder = true;
            z.variant_missing.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (captured && (have || placeholder)) {
        put(run.ref_out, run.ref->draws[run.records_before]);
        put(run.cand_out, described);
    } else {
        run.unresolved = true;
        z.unresolved.fetch_add(1, std::memory_order_relaxed);
    }
    z.boundary_dispatches.fetch_add(1, std::memory_order_relaxed);
    const u8* live = reinterpret_cast<const u8*>(run.ctx);
    const u8* cand = run.scratch.data();
    u32 cand_word = 0, ref_word = 0;
    if (std::memcmp(live, cand, C8IcCtxBytes) != 0) {
        u32 at = 0;
        while (at + 4 <= C8IcCtxBytes && std::memcmp(live + at, cand + at, 4) == 0) {
            at += 4;
        }
        std::memcpy(&cand_word, cand + at, 4);
        std::memcpy(&ref_word, live + at, 4);
        cand_word ^= 0x80000000u | at;
        ref_word ^= 0x80000000u | at;
        z.boundary_differs.fetch_add(1, std::memory_order_relaxed);
        std::scoped_lock lock{z.mutex};
        if (z.diff_offsets.size() < 64 || z.diff_offsets.contains(at)) {
            ++z.diff_offsets[at];
        }
    }
    const u32 tag = 0x40000000u | 0x3e0000u | (i & 0xffffu);
    run.cand_out.effects.push_back(C8IcEffect(tag, &cand_word, 4));
    run.ref_out.effects.push_back(C8IcEffect(tag, &ref_word, 4));
    thread_local std::vector<u64> cand_words, ref_words;
    cand_words.clear(), ref_words.clear();
    for (const auto& [address, value] : run.writes) {
        cand_words.insert(cand_words.end(), {address, u64{value}});
        ref_words.insert(ref_words.end(), {address, u64{R<u32>(address)}});
    }
    if (cand_words != ref_words) {
        z.object_words_differ.fetch_add(1, std::memory_order_relaxed);
    }
    const u32 object_tag = 0x40000000u | 0x3f0000u | (i & 0xffffu);
    run.cand_out.effects.push_back(C8IcEffect(object_tag, cand_words.data(), static_cast<u32>(cand_words.size() * 8)));
    run.ref_out.effects.push_back(C8IcEffect(object_tag, ref_words.data(), static_cast<u32>(ref_words.size() * 8)));
}
void GenerateInst(Target& t, const InstPlan& p, C8IcRun* c8 = nullptr);

/// `c8` (C8h; null: the generator alone): the instancing family's run, told every table word, constant buffer update and dispatch of the pass
void GenerateInst(Target& t, const InstPlan& p, C8IcRun* c8) {
    const u64 H = p.holder, F = p.scene, D = p.device, ctx = p.ctx;
    const bool live = t.live;
    using Virtual = u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64, u64, u64);
    const auto vcall = [&](u32 slot, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5) { return reinterpret_cast<Virtual>(R<u64>(R<u64>(ctx) + slot))(ctx, a1, a2, a3, a4, a5, 0); };
    constexpr u32 ShaderWord = 0x4670, CbTable = 0x500, SrvTable = 0x1980, UavTable = 0x2098;
    struct Src {
        u64 value;
        u64 owner;
        u32 offset;
    };
    // a table entry with the engine word it was read from, so the verify run can tell a word the engine's other threads replaced between the two reads
    const auto put = [&](u32 address, const Src& src) {
        if (c8 != nullptr && live && c8->role == 1 && C8NativeLeavesOn()) { // (C8 native leaves: the pilot's table word; the value already there is not written again)
            ++c8->leaf_puts;
            if (t.Get<u64>(address) == src.value) {
                ++c8->leaf_puts_same;
            } else {
                t.Put(address, &src.value, 8);
            }
            C8IcPut(*c8, address, src.value);
            return;
        }
        t.direct_object = src.owner;
        t.direct_offset = src.offset;
        t.Put(address, &src.value, 8);
        t.direct_object = 0;
        if (c8 != nullptr) {
            C8IcPut(*c8, address, src.value);
        }
    };
    const auto set_shader = [&](u64 shader) {
        t.Set<u64>(ShaderWord, shader);
        if (c8 != nullptr) {
            C8IcPut(*c8, ShaderWord, shader);
        }
    };
    u32 inst_kind = 0;
    // the verify run does not toggle the systems' current buffer (the loop does, before its dispatches): the generator keeps its own copy of the value it would have left
    std::unordered_map<u64, u32> current_buffer;
    const auto current_of = [&](u64 rd) -> u32 {
        const auto it = current_buffer.find(rd);
        return it != current_buffer.end() ? it->second : R<u32>(rd + 0x20);
    };
    const auto dispatch = [&](u32 x, u32 y, u32 z, u64 site) {
        if (c8 != nullptr && c8->role == 3) { // (C8h dry run: the description only, no statistics)
            (void)C8IcDispatch(*c8, x, y, z, site);
            ++t.draws;
            return;
        }
        inst_dispatches[site == InstSite1 ? 0 : site == InstSite2 ? 1 : site == InstSite3 ? 2 : site == InstSite4 ? 3 : 4].fetch_add(1, std::memory_order_relaxed);
        if (site == InstSite1) {
            Core::RareEvents::Note("instancing_loop1", fmt::format("a dispatch of loop 1 ({}, {} x {} x {}), shader {:#x}: written from the engine's code, never verified before", live ? "generated" : "verify shadow", x, y, z, t.Get<u64>(ShaderWord)));
        }
        if (c8 != nullptr && C8IcDispatch(*c8, x, y, z, site)) { // C8h: taken natively
            ++t.draws;
            return;
        }
        if (live) {
            Timed(CallId::DrawIssue, [&] { NativeDraw::IssueDispatch(ctx, x, y, z, false, site, false); });
            if (c8 != nullptr) {
                C8IcAfter(*c8);
            }
        } else {
            t.marks.push_back({t.arena.size(), 3u, x, y, z, t.Get<u64>(ShaderWord), 0});
            t.marks.back().blocks = std::move(t.blocks);
            t.blocks.clear();
            t.marks.back().site = site;
        }
        ++t.draws;
        (void)inst_kind;
    };
    const auto wait = [&] {
        if (live) {
            vcall(0x78, 0, 0, 0, 0, 0);
        }
    };
    // UpdateSubresource of a staged block: live, the bytes are in the engine's memory and the virtual copies from there; the verify run keeps (address, bytes) for the comparison at the next
    // dispatch (a block staged again at the same address replaces the pending one)
    const auto stage = [&](u64 resource, u64 source, const u8* bytes, u32 size) {
        if (!live) {
            if (c8 != nullptr) {
                C8IcUpdate(*c8, resource, bytes, size);
            }
            const u32 n = std::min<u32>(R<u32>(resource + 0x180), size);
            for (auto& [address, block] : t.blocks) {
                if (address == source) {
                    block.assign(bytes, bytes + n);
                    return;
                }
            }
            t.blocks.push_back({source, std::vector<u8>(bytes, bytes + n)});
        }
    };
    const auto update_live = [&](u64 resource, u64 source) {
        if (c8 != nullptr) { // (C8h: the bytes this update sends, the resource's size from `source`, as the engine copies them)
            C8IcUpdate(*c8, resource, reinterpret_cast<const u8*>(source), R<u32>(resource + 0x180));
        }
        if (c8 != nullptr && live && C8NativeLeavesOn() && c8->role == 1 && C8IcLeafModelled(ctx, resource)) {
            C8IcLeafUpdate(ctx, resource, source); // (C8 native leaves: the pilot's update made natively)
            ++c8->leaf_updates;
            return;
        }
        if (c8 != nullptr && live && C8NativeLeavesOn() && c8->role == 2) { // (C8 native leaves, verify: the engine's update against the leaf)
            const u32 ordinal = c8->leaf_updates++;
            const u32 code = C8IcLeafVerifyUpdate(ctx, resource, source, [&] { vcall(0xd0, resource, 0, 0, source, 0); });
            const u32 zero = 0, tag = 0x3d0000u | (ordinal & 0xffffu);
            c8->ref_out.effects.push_back(C8IcEffect(tag, &code, 4));
            c8->cand_out.effects.push_back(C8IcEffect(tag, &zero, 4));
            return;
        }
        if (c8 != nullptr) {
            ++c8->engine_updates;
        }
        ::Core::NativeDraw::UpdateSubresource(ctx, resource, source); // (C8 JS leaves; the switch off: the virtual as before)
    };
    const auto upload_flush = [&](u64 rd, u64 object) {
        if (live) {
            reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Global(0x01c458b0))(rd, ctx, object, 0);
        }
    };
    const auto nodes = [&](auto&& fn) {
        for (u64 node = R<u64>(F + 0x29e10); node != 0; node = R<u64>(node)) {
            fn(node, R<u64>(node + 8));
        }
    };

    // ---- the holder's constant block and the first two table words
    const u64 holder_object = R<u64>(H);
    const u64 holder_block = R<u64>(H + 8);
    const u64 holder_rd = R<u64>(holder_object + 0x38);
    upload_flush(holder_rd, holder_object);
    {
        const u64 destination = R<u64>(holder_block + 0x10);
        const u64 source = R<u64>(holder_block);
        const u32 size = R<u32>(holder_block + 8);
        if (live) {
            update_live(destination, source);
        } else {
            std::vector<u8> bytes(size);
            std::memcpy(bytes.data(), reinterpret_cast<const void*>(source), size);
            stage(destination, source, bytes.data(), size);
        }
        put(CbTable, {destination, holder_block, 0x10});
        put(SrvTable, {R<u64>(holder_rd + 0x28), holder_rd, 0x28});
    }
    // ---- the systems' ring updates and uploads
    nodes([&](u64, u64 sys) {
        const u64 rd = R<u64>(sys + 0x38);
        if (R<s32>(R<u64>(rd + 0x28) + 0x48) == 0) {
            return;
        }
        const u32 flags = R<u32>(sys + 0x40);
        if ((flags & 0x1000000u) == 0) {
            if (live) {
                W<u8>(rd + 0x20, static_cast<u8>(R<u8>(rd + 0x20) ^ 1));
            } else {
                current_buffer[rd] = R<u32>(rd + 0x20) ^ 1u;
            }
        }
        const u64 rings[3] = {R<u64>(rd + 0xd0), R<u64>(rd + 0x98), R<u64>(rd + 0x60)};
        for (u32 i = 0; i < 3; ++i) {
            const u64 A = rings[i];
            if (A == 0 || (i > 0 && A == rings[0])) {
                continue;
            }
            const s32 index = R<s32>(A + 0x28);
            const u64 destination = R<u64>(A + 0x18 + static_cast<u64>(static_cast<s64>(index)) * 8);
            const u64 source = R<u64>(A + 8);
            const s32 size = R<s32>(A + 0x10);
            const u64 block = R<u64>(A);
            if (live) {
                std::memcpy(reinterpret_cast<void*>(destination), reinterpret_cast<const void*>(source), static_cast<size_t>(static_cast<s64>(size)));
                W<u64>(block, destination);
                update_live(R<u64>(block + 0x10), destination);
                W<u8>(A + 0x28, static_cast<u8>(R<u8>(A + 0x28) ^ 1));
            } else {
                std::vector<u8> bytes(static_cast<size_t>(size));
                std::memcpy(bytes.data(), reinterpret_cast<const void*>(source), bytes.size());
                stage(R<u64>(block + 0x10), destination, bytes.data(), static_cast<u32>(size));
            }
        }
        for (const u32 array : {0xa0u, 0x68u, 0x30u}) {
            const u32 count = R<u32>(rd + array + 8);
            for (u32 k = 0; k < count; ++k) {
                const u64 entry = R<u64>(R<u64>(rd + array) + u64{k} * 8);
                if (entry != 0) {
                    upload_flush(R<u64>(entry + 0x38), entry);
                }
            }
        }
    });
    // ---- loops 1 and 2: per system, its views, its shader, one dispatch
    const auto fill_views = [&](u64 sys, u64 rd, u32 shader_index, bool clear_after, u64 site) {
        const u64 ring0 = R<u64>(rd + 0xd0);
        const u64 cb1 = ring0 != 0 ? R<u64>(R<u64>(ring0) + 0x10) : 0;
        const u32 n = R<u32>(rd + 0xa8);
        std::array<Src, 128> srv{};
        for (u32 i = 0; i < n; ++i) {
            const u64 entry = R<u64>(R<u64>(rd + 0xa0) + u64{i} * 8);
            srv[i] = {entry != 0 ? R<u64>(R<u64>(entry + 0x38) + 0x28) : 0, entry != 0 ? R<u64>(entry + 0x38) : 0, 0x28};
        }
        const u32 m = R<u32>(rd + 0xc0);
        std::array<Src, 8> uav{};
        for (u32 i = 0; i < m && i < 8; ++i) {
            const u32 index = i < 2 ? (current_of(rd) ^ i) : i;
            const u64 entry = R<u64>(R<u64>(rd + 0xb8) + u64{index} * 8);
            uav[i] = {entry != 0 ? R<u64>(entry + 0x30) : 0, entry, 0x30};
        }
        put(CbTable + 8, {cb1, ring0 != 0 ? R<u64>(ring0) : 0, 0x10});
        for (u32 i = 0; i < m && i < 8; ++i) {
            put(UavTable + i * 8, uav[i]);
        }
        for (u32 i = 0; i < n; ++i) {
            put(SrvTable + 8 + i * 8, srv[i]);
        }
        set_shader(R<u64>(D + 0x1008 + u64{shader_index} * 0x10));
        const s32 count = R<s32>(R<u64>(rd + 0x28) + 0x48);
        dispatch((static_cast<u32>(count) + 0x3fu) >> 6, 1, 1, site);
        if (clear_after) {
            const u64 zero = 0;
            put(CbTable + 8, {0, 0, 0});
            for (u32 i = 0; i < n; ++i) {
                put(SrvTable + 8 + i * 8, {0, 0, 0});
            }
            for (u32 i = 0; i < m && i < 8; ++i) {
                put(UavTable + i * 8, {0, 0, 0});
            }
            (void)zero;
            set_shader(0);
        }
    };
    nodes([&](u64, u64 sys) {
        const u64 rd = R<u64>(sys + 0x38);
        if ((R<u8>(sys + 0x43) & 1) != 0 || R<s32>(R<u64>(rd + 0x28) + 0x48) == 0 || R<u32>(sys + 0xa0) == 0) {
            return;
        }
        fill_views(sys, rd, R<u32>(sys + 0xa0), false, InstSite1);
        if ((R<u8>(sys + 0x42) & 0x80) != 0 && live) {
            W<u32>(sys + 0xa0, 0);
        }
    });
    nodes([&](u64, u64 sys) {
        const u64 rd = R<u64>(sys + 0x38);
        if ((R<u8>(sys + 0x43) & 1) != 0 || R<s32>(R<u64>(rd + 0x28) + 0x48) == 0 || R<u32>(sys + 0xa4) == 0) {
            return;
        }
        fill_views(sys, rd, R<u32>(sys + 0xa4), true, InstSite2);
        u32 flags = R<u32>(sys + 0x40);
        if ((flags & 0x20000000u) != 0) {
            if (live) {
                W<u32>(sys + 0x40, flags & ~0x20000000u);
                vcall(0x88, R<u64>(rd + 0x2a0), R<u64>(rd + 0x2b0), 0, 0, 0);
                W<u32>(rd + 0x2d0, 1);
            }
            flags &= ~0x20000000u;
        }
        if ((flags & 0x2000000u) != 0 && live) {
            Core::RareEvents::Note("instancing_flag_0x2000000", fmt::format("system {:#x}, flags {:#x}: the second resource copy of loop 2 (never verified before)", sys, flags));
            W<u32>(sys + 0x40, flags & ~0x2000000u);
            vcall(0x88, R<u64>(rd + 0x2a8), R<u64>(rd + 0x2b8), 0, 0, 0);
            W<u32>(rd + 0x2d0, 1);
        }
    });
    // ---- the scene's pass mask: the scene block and loops 3 to 5
    const u32 mask = R<u32>(F);
    if (mask != 0) {
        {
            const u64 destination = R<u64>(H + 0x5c0);
            g_inst_scene_block = H + 0x10;
            g_inst_scene_source = F;
            if (live) {
                std::memcpy(reinterpret_cast<void*>(H + 0x10), reinterpret_cast<const void*>(F), 0x5b0);
                update_live(destination, H + 0x10);
            } else {
                stage(destination, H + 0x10, reinterpret_cast<const u8*>(F), 0x5b0);
            }
            put(CbTable + 0x20, {destination, H, 0x5c0});
            put(CbTable + 0x28, {R<u64>(H + 0x5f0), H, 0x5f0});
        }
        nodes([&](u64, u64 sys) {
            if (sys == 0) {
                return;
            }
            const u64 rd = R<u64>(sys + 0x38);
            if (rd == 0 || R<s32>(R<u64>(rd + 0x28) + 0x48) == 0) {
                return;
            }
            set_shader(R<u64>(D + 0x1368));
            put(UavTable, {R<u64>(rd + 0x118), rd, 0x118});
            dispatch(9, R<u32>(rd + 0x298), 1, InstSite3);
        });
        wait();
        for (u32 k = 0; k < 9; ++k) {
            if (((mask >> (k & 0x1f)) & 1) == 0) {
                continue;
            }
            nodes([&](u64, u64 sys) {
                if (sys == 0) {
                    return;
                }
                const u64 rd = R<u64>(sys + 0x38);
                if (rd == 0) {
                    return;
                }
                const s32 count = R<s32>(R<u64>(rd + 0x28) + 0x48);
                if (count == 0) {
                    return;
                }
                // the counter block: H + 0x5d4 = count - 1, H + 0x5d8 = the pass
                const u64 destination = R<u64>(H + 0x5f0);
                const u32 width = std::min<u32>(R<u32>(destination + 0x180), 0x20);
                std::array<u8, 0x20> block{};
                std::memcpy(block.data(), reinterpret_cast<const void*>(H + 0x5d0), 0x20);
                const u32 counter = static_cast<u32>(count - 1);
                std::memcpy(block.data() + 4, &counter, 4);
                std::memcpy(block.data() + 8, &k, 4);
                if (live) {
                    W<u32>(H + 0x5d4, counter);
                    W<u32>(H + 0x5d8, k);
                    update_live(destination, H + 0x5d0);
                } else {
                    stage(destination, H + 0x5d0, block.data(), width);
                }
                // views: shader resource 0 is the object's current buffer, then its list; unordered access 0 / 1 / then its list
                const u32 current = current_of(rd);
                const u64 first = R<u64>(R<u64>(rd + 0xb8) + u64{current} * 8);
                put(SrvTable, {R<u64>(first + 0x28), first, 0x28});
                const s32 n = R<s32>(rd + 0x38);
                for (s32 i = 0; i < n; ++i) {
                    const u64 entry = R<u64>(R<u64>(rd + 0x30) + u64{static_cast<u32>(i)} * 8);
                    put(SrvTable + 8 + static_cast<u32>(i) * 8, {entry != 0 ? R<u64>(R<u64>(entry + 0x38) + 0x28) : 0, entry != 0 ? R<u64>(entry + 0x38) : 0, 0x28});
                }
                put(UavTable, {R<u64>(rd + 0x118), rd, 0x118});
                put(UavTable + 8, {R<u64>(rd + 0x168 + u64{k} * 8), rd, 0x168 + k * 8});
                const u32 extra = R<u32>(rd + 0x50);
                for (u32 i = 0; i < extra; ++i) {
                    const u32 index = i < 2 ? (current ^ i) : i;
                    const u64 entry = R<u64>(R<u64>(rd + 0x48) + u64{index} * 8);
                    put(UavTable + (i + 2) * 8, {entry != 0 ? R<u64>(entry + 0x30) : 0, entry, 0x30});
                }
                if (const u64 ring = R<u64>(rd + 0x60); ring != 0) {
                    put(CbTable + 0x30, {R<u64>(R<u64>(ring) + 0x10), R<u64>(ring), 0x10});
                }
                u32 shader_index = R<u32>(sys + 0xac);
                if (shader_index == 0) {
                    shader_index = 0x33;
                }
                set_shader(R<u64>(D + 0x1008 + u64{shader_index} * 0x10));
                dispatch(1, 1, 1, InstSite4);
            });
        }
        wait();
        nodes([&](u64, u64 sys) {
            if (sys == 0) {
                return;
            }
            const u64 rd = R<u64>(sys + 0x38);
            if (rd == 0 || R<s32>(R<u64>(rd + 0x28) + 0x48) == 0 || R<u32>(rd + 0x298) <= 1) {
                return;
            }
            set_shader(R<u64>(D + 0x1378));
            put(UavTable, {R<u64>(rd + 0x118), rd, 0x118});
            dispatch(9, R<u32>(rd + 0x298) - 1, 1, InstSite5);
        });
        put(SrvTable, {0, 0, 0});
        put(UavTable, {0, 0, 0});
        put(UavTable + 8, {0, 0, 0});
    }
    put(CbTable, {0, 0, 0});
    put(SrvTable, {0, 0, 0});
}
/// The descriptions natively, in order (outcheck replays). False: one was refused or dropped (`emitted` says how many went).
bool C8IcReplay(const std::vector<Core::Vkb::Compute::DispatchDesc>& descs, const std::vector<u64>& sites, u32& emitted) {
    namespace CP = Core::Vkb::Compute;
    namespace CG = Core::Vkb::Graphics;
    emitted = 0;
    for (size_t i = 0; i < descs.size(); ++i) {
        NativeDraw::FlushPendingMaps();
        if (CP::DispatchNativeEx(descs[i], CG::Site{.ghidra = sites[i], .family = static_cast<u8>(Core::C8::Pass::Instancing)}).outcome != CG::DrawOutcome::Recorded) {
            return false; // (rev3 C3)
        }
        ++emitted;
    }
    return true;
}

struct C8IcOutcheckConfig {
    u64 every{32};
    bool control{false}, aa{false}, every_control{false};
    char control_kind{'1'}; ///< '1' the first owned byte flipped, '2' every native dispatch dropped, '3' the middle native dispatch dropped ('4': '2' at every check)
};
const C8IcOutcheckConfig& C8IcOC() {
    static const C8IcOutcheckConfig cfg = [] {
        C8IcOutcheckConfig c;
        if (const char* e = std::getenv("TLG_C8_OUTCHECK_EVERY"); e != nullptr && e[0] != 0) {
            c.every = std::max<u64>(std::strtoull(e, nullptr, 10), 1);
        }
        const std::string k = [] { const char* e = std::getenv("TLG_C8_OUTCHECK_CONTROL"); return e != nullptr ? std::string{e} : std::string{}; }();
        c.aa = k == "aa";
        c.control = !c.aa && !k.empty() && k[0] >= '1' && k[0] <= '4';
        c.control_kind = c.control ? (k[0] == '4' ? '2' : k[0]) : '1';
        c.every_control = c.control && k[0] == '4';
        Core::C8::SetOutcheckReport(&Core::Vkb::Stream::Outcheck::Report);
        return c;
    }();
    return cfg;
}

/// Outcheck, before the reference: the dry run's descriptions, the targets from them, saved. Null: not checked (counted).
/// The loop of a dispatch site (1 .. 5; 0: unknown)
u32 C8IcLoopOf(u64 site) {
    return site == InstSite1 ? 1u : site == InstSite2 ? 2u : site == InstSite3 ? 3u : site == InstSite4 ? 4u : site == InstSite5 ? 5u : 0u;
}
/// TLG_C8_IC_MULTISET="label:spec,...": the targets of `label` (loop << 4 | UAV slot, as reported; decimal or 0x hex) compared as sorted multisets, set from
/// the A/A's differences (only where it shows order dependence): spec `*` the whole target as one multiset, `N` aligned segments of N dwords, `a+b` exact but
/// for dwords [a, a + b) compared as one multiset. Every other target exact.
struct C8IcMs {
    u32 label{}, segment{}, first{}, count{};
    bool whole{};
};
/// The list of a multiset switch (`e`: its value; null: none)
std::vector<C8IcMs> C8ParseMultiset(const char* e) {
    std::vector<C8IcMs> out;
    for (const char* p = e; p != nullptr && *p != 0;) {
        char* end = nullptr;
        const unsigned long label = std::strtoul(p, &end, 0);
        if (end == p || *end != ':') {
            break;
        }
        C8IcMs m{.label = static_cast<u32>(label)};
        if (end[1] == '*') {
            m.whole = true;
            end += 2;
        } else {
            const unsigned long a = std::strtoul(end + 1, &end, 10);
            if (*end == '+') {
                m.first = static_cast<u32>(a);
                m.count = static_cast<u32>(std::strtoul(end + 1, &end, 10));
            } else {
                m.segment = static_cast<u32>(a);
            }
        }
        out.push_back(m);
        p = *end == ',' ? end + 1 : end;
    }
    return out;
}
const std::vector<C8IcMs>& C8IcMultiset() {
    static const std::vector<C8IcMs> list = C8ParseMultiset(std::getenv("TLG_C8_IC_MULTISET"));
    return list;
}
/// A buffer target's multiset ranges from a list (the entry of its label; none: exact)
void C8ApplyMultiset(const std::vector<C8IcMs>& list, Core::Vkb::Stream::Outcheck::Target& target) {
    for (const C8IcMs& m : list) {
        if (m.label == target.label) {
            const u32 dwords = static_cast<u32>(target.size / 4);
            target.multiset_dwords = m.whole ? 0 : m.segment;
            target.multiset_first = m.whole ? 0 : std::min(m.first, dwords);
            target.multiset_count = m.whole ? dwords : std::min(m.count, dwords - target.multiset_first);
        }
    }
}
/// Outcheck, before the pass: the dry run's descriptions, the targets from them (labelled loop << 4 | UAV slot by their first binding), into `run`. False:
/// not checked (counted). The check itself begins at the pass's first dispatch (C8IcOutcheckStart).
bool C8IcOutcheckPlan(const InstPlan& plan, C8IcRun& dry, C8IcRun& run, const Core::C8::PassIdentity& id, bool& control, bool& aa) {
    namespace O = Core::Vkb::Stream::Outcheck;
    namespace CP = Core::Vkb::Compute;
    namespace CC = Core::C8;
    C8IcState& z = C8Ic();
    const C8IcOutcheckConfig& cfg = C8IcOC();
    const u64 seen = z.oc_seen.fetch_add(1, std::memory_order_relaxed);
    if (seen >= 8 && seen % cfg.every != 0) {
        return false;
    }
    aa = cfg.aa;
    // the dry run: the generator over a private copy of the context (no engine-visible write, no dispatch), the descriptions recorded
    std::vector<u8> copy(reinterpret_cast<const u8*>(plan.ctx), reinterpret_cast<const u8*>(plan.ctx) + CtxBytes);
    dry.Reset(3, plan.ctx);
    Target t;
    t.live = false;
    t.base = copy.data();
    GenerateInst(t, plan, &dry);
    if (dry.descs.empty()) {
        O::Skip("no_dispatches");
        return false;
    }
    std::vector<O::Target>& targets = run.oc_targets;
    targets.clear();
    bool gds = false, images = false;
    for (size_t di = 0; di < dry.descs.size(); ++di) {
        const CP::DispatchDesc& d = dry.descs[di];
        CP::NativeWhy w{};
        if (!CP::CanDispatchNative(d, &w)) {
            O::Skip(C8IcWhy(w));
            return false;
        }
        thread_local CC::DrawRecord rec;
        rec = CC::DrawRecord{};
        if (!CP::DescribeNative(d, rec)) {
            O::Skip("describe_refused");
            return false;
        }
        for (u32 b = 0; b < rec.binding_count && b < rec.bindings.size(); ++b) {
            gds |= rec.bindings[b].slot == 0x700 && rec.bindings[b].kind == static_cast<u8>(CC::BindKind::Other);
        }
        const u32 loop = C8IcLoopOf(dry.sites[di]);
        for (const CP::SlotRef& s : d.slots) {
            if (s.kind != 4) {
                continue;
            }
            const u64 view = s.object.object;
            O::Target target{};
            target.label = loop << 4 | s.slot;
            if (R<u32>(view + 0x44) == 1) { // a buffer view: its range of its buffer
                const u64 buffer = R<u64>(view + 0x30);
                const u64 bytes = buffer != 0 ? R<u32>(buffer + 0x180) : 0;
                u64 offset = 0, size = bytes;
                Core::Vkb::ViewRange(view, false, buffer, bytes, offset, size);
                if (buffer == 0 || size == 0) {
                    O::Skip("uav_buffer_unknown");
                    return false;
                }
                target.buffer = buffer, target.offset = offset, target.size = size & ~u64{3};
                C8ApplyMultiset(C8IcMultiset(), target);
            } else {
                target.view_id = R<u64>(view + 0x10);
                images = true;
            }
            const bool known = std::any_of(targets.begin(), targets.end(), [&](const O::Target& k) {
                return k.view_id == target.view_id && k.buffer == target.buffer && k.offset == target.offset && k.size == target.size;
            });
            if (!known) {
                targets.push_back(target);
            }
        }
    }
    if (gds && !aa) {
        if (dry.gds_base + 32 <= (64u << 10)) {
            targets.push_back(O::Target{.offset = dry.gds_base, .size = 32, .gds = true, .label = 0xf00}); // (the counters of UAV slots 0 .. 7: gds_base + 4 slot)
            z.oc_gds_targets.fetch_add(1, std::memory_order_relaxed);
        }
    }
    const u64 image_targets = static_cast<u64>(std::count_if(targets.begin(), targets.end(), [](const O::Target& k) { return k.view_id != 0; }));
    if (targets.empty() || targets.size() > C8IcMaxTargets || image_targets > C8IcMaxImageTargets) {
        O::Skip(targets.empty() ? "no_targets" : image_targets > C8IcMaxImageTargets ? "too_many_image_targets" : "too_many_targets");
        return false;
    }
    if (aa && (gds || images)) {
        O::Skip("aa_needs_buffer_targets"); // (the A/A puts the pre-state back with Meta::poison, which takes engine buffers only)
        return false;
    }
    const u64 k = z.oc_sampled.fetch_add(1, std::memory_order_relaxed);
    control = !aa && cfg.control && (cfg.every_control || k % 4 == 3);
    run.oc_meta = O::Meta{.frame = Core::DebugServer::PresentCount(), .view = aa ? C8IcViewAA : C8IcView, .seq = id.frame, .control = control, .poison = aa};
    run.oc_planned = true;
    return true;
}
/// Outcheck at the pass's first dispatch: this thread's pending Maps taken first (as the dispatch's TakeDispatch would), then the targets saved
void C8IcOutcheckStart(C8IcRun& run) {
    namespace O = Core::Vkb::Stream::Outcheck;
    C8IcState& z = C8Ic();
    run.oc_started = true;
    NativeDraw::FlushPendingMaps();
    const char* why = nullptr;
    run.oc = O::Begin(std::span<const O::Target>{run.oc_targets.data(), run.oc_targets.size()}, run.oc_meta, why);
    if (run.oc == nullptr) {
        z.oc_not_begun.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    u64 bytes = 0;
    {
        std::scoped_lock lock{z.mutex};
        for (const O::Target& t : run.oc_targets) {
            bytes += t.size;
            auto& l = z.by_label[t.label];
            ++l.targets;
            l.bytes += t.size;
            l.min_bytes = std::min<u64>(l.min_bytes, t.size);
            l.max_bytes = std::max<u64>(l.max_bytes, t.size);
            const bool ms = t.multiset_dwords != 0 || t.multiset_count != 0;
            l.multiset += ms ? 1 : 0;
            z.oc_multiset_targets.fetch_add(ms ? 1 : 0, std::memory_order_relaxed);
        }
    }
    const auto raise = [](std::atomic<u64>& m, u64 value) {
        u64 cur = m.load(std::memory_order_relaxed);
        while (value > cur && !m.compare_exchange_weak(cur, value, std::memory_order_relaxed)) {
        }
    };
    z.oc_begun.fetch_add(1, std::memory_order_relaxed);
    z.oc_targets.fetch_add(run.oc_targets.size(), std::memory_order_relaxed);
    z.oc_target_bytes.fetch_add(bytes, std::memory_order_relaxed);
    raise(z.oc_targets_max, run.oc_targets.size());
    raise(z.oc_target_bytes_max, bytes);
    z.oc_controls.fetch_add(run.oc_meta.control ? 1 : 0, std::memory_order_relaxed);
}

/// The pass under the family (plan.Ok()). Always completes the pass: natively, or legacy with a fallback reason.
void C8Instancing(Target& live, const InstPlan& plan) {
    namespace CP = Core::Vkb::Compute;
    namespace CC = Core::C8;
    namespace O = Core::Vkb::Stream::Outcheck;
    C8IcState& z = C8Ic();
    z.passes.fetch_add(1, std::memory_order_relaxed);
    CC::Count(CC::Pass::Instancing, CC::Counter::ViewsAttempted);
    const auto legacy = [&](const char* why) {
        CC::Fallback(CC::Pass::Instancing, why);
        GenerateInst(live, plan);
        CC::NoteCoverage(CC::Pass::Instancing, 0, static_cast<u64>(live.draws), false, 0);
    };
    if (z.disabled.load(std::memory_order_relaxed)) {
        return legacy("family_disabled");
    }
    if (!CC::Live()) {
        return legacy("live_off");
    }
    C8IcRun& run = t_c8_ic;
    if (CC::PilotOn(CC::Pass::Instancing)) {
        run.Reset(1, plan.ctx);
        GenerateInst(live, plan, &run);
        if (run.emitted == 0) {
            z.refused_at_first.fetch_add(1, std::memory_order_relaxed);
            CC::Fallback(CC::Pass::Instancing, run.why != nullptr ? run.why : "no_dispatches");
            CC::NoteCoverage(CC::Pass::Instancing, 0, static_cast<u64>(live.draws), false, 0);
            return;
        }
        if (C8NativeLeavesOn()) { // (C8 native leaves: the table words are the port's own writes; only the engine's updates left stay adapters)
            CC::NoteAdapter(CC::Pass::Instancing, CC::AdapterKind::UpdateSubresource, run.engine_updates);
            z.adapter_updates.fetch_add(run.engine_updates, std::memory_order_relaxed);
            z.leaf_updates.fetch_add(run.leaf_updates, std::memory_order_relaxed);
            z.leaf_engine_updates.fetch_add(run.engine_updates, std::memory_order_relaxed);
            z.leaf_puts.fetch_add(run.leaf_puts, std::memory_order_relaxed);
            z.leaf_puts_same.fetch_add(run.leaf_puts_same, std::memory_order_relaxed);
        } else {
            CC::NoteAdapter(CC::Pass::Instancing, CC::AdapterKind::CtxSetter, run.puts);
            CC::NoteAdapter(CC::Pass::Instancing, CC::AdapterKind::UpdateSubresource, run.updates);
            z.adapter_puts.fetch_add(run.puts, std::memory_order_relaxed);
            z.adapter_updates.fetch_add(run.updates, std::memory_order_relaxed);
        }
        z.native_dispatches.fetch_add(run.emitted, std::memory_order_relaxed);
        if (run.legacy != 0) {
            z.tail_passes.fetch_add(1, std::memory_order_relaxed);
            z.tail_dispatches.fetch_add(run.legacy, std::memory_order_relaxed);
            CC::NoteLegacy(CC::Pass::Instancing, CC::LegacyKind::Recapture, run.legacy, CC::LegacyScope::NativeInstance); // (the leak gate)
        }
        CC::Count(CC::Pass::Instancing, CC::Counter::ViewsEligible);
        CC::Count(CC::Pass::Instancing, CC::Counter::DrawsNative, run.emitted);
        if (run.failed) {
            z.submit_failed.fetch_add(1, std::memory_order_relaxed);
            z.disabled.store(true, std::memory_order_relaxed);
        } else if (run.legacy == 0) {
            z.native_passes.fetch_add(1, std::memory_order_relaxed);
            CC::Count(CC::Pass::Instancing, CC::Counter::ViewsExecutedNative);
        }
        CC::NoteCoverage(CC::Pass::Instancing, 0, static_cast<u64>(live.draws), true, run.emitted);
        return;
    }
    // Verify (outcheck included)
    const CC::PassIdentity id{.pass = CC::Pass::Instancing, .image = 0, .epoch = 0, .frame = z.seq.fetch_add(1, std::memory_order_relaxed), .view = 0, .pass_index = 0};
    bool oc_control = false, oc_aa = false;
    thread_local C8IcRun dry;
    run.Reset(2, plan.ctx);
    const bool oc_planned = CC::OutcheckOn(CC::Pass::Instancing) && C8IcOutcheckPlan(plan, dry, run, id, oc_control, oc_aa);
    if (oc_planned && oc_aa) {
        // the A/A control, from the true pre-state at the pass's first dispatch: the live generator with its dispatches native (N1, the reference side), the
        // pre-state back, the same descriptions again (N2), the pre-state back (Meta::poison), and the descriptions once more for the frame's output
        run.role = 4;
        GenerateInst(live, plan, &run);
        O::Check* const oc = run.oc;
        if (oc != nullptr) {
            u32 emitted = 0;
            if (run.legacy != 0) {
                z.oc_aborted.fetch_add(1, std::memory_order_relaxed);
                O::Abort(oc, "native_refused_at_dispatch"); // (R back: the first pass's output, partly legacy, is the frame's)
            } else {
                O::Reference(oc);
                if (!C8IcReplay(run.descs, run.sites, emitted)) {
                    z.oc_aborted.fetch_add(1, std::memory_order_relaxed);
                    O::Abort(oc, "native_failed"); // (R back: the first native pass's output)
                } else {
                    z.oc_aa_passes.fetch_add(1, std::memory_order_relaxed);
                    O::Finish(oc); // (the pre-state back: Meta::poison)
                    const bool final_ok = C8IcReplay(run.descs, run.sites, emitted);
                    (final_ok ? z.oc_aa_final_native : z.oc_aa_final_failed).fetch_add(1, std::memory_order_relaxed);
                }
            }
        }
        CC::Fallback(CC::Pass::Instancing, "outcheck_aa"); // (an A/A pass: not a verify instance)
        CC::NoteCoverage(CC::Pass::Instancing, 0, static_cast<u64>(live.draws), false, 0);
        return;
    }
    CC::PassRecord ref;
    ref.id = id;
    run.ref = &ref;
    run.ref_out.id = id;
    run.cand_out.id = id;
    run.scratch.resize(C8IcCtxBytes);
    {
        struct SinkScope {
            explicit SinkScope(CC::PassRecord* r) { CP::SetReferenceSink(r); }
            ~SinkScope() { CP::SetReferenceSink(nullptr); }
        } sink_scope{&ref};
        GenerateInst(live, plan, &run);
    }
    if (O::Check* const oc = run.oc; oc != nullptr) {
        O::Reference(oc);
        std::vector<u8>* flip = nullptr;
        // the positive controls: '1' the first owned byte of the first dispatch with owned bytes flipped; '2' no native dispatch (N is the restored pre-state:
        // every target the pass writes differs); '3' the middle dispatch left out
        const char kind = oc_control ? C8IcOC().control_kind : '0';
        if (kind == '1') {
            for (CP::DispatchDesc& d : run.descs) {
                if (!d.constants.empty()) {
                    flip = &d.constants;
                    break;
                }
            }
        }
        if (flip != nullptr) {
            (*flip)[0] ^= 0x01;
        }
        u32 emitted = 0;
        bool ok = true;
        if (kind == '2') {
            ok = true; // (nothing issued)
        } else if (kind == '3' && run.descs.size() > 1) {
            const size_t middle = run.descs.size() / 2;
            const CP::DispatchDesc dropped = std::move(run.descs[middle]);
            const u64 dropped_site = run.sites[middle];
            run.descs.erase(run.descs.begin() + static_cast<std::ptrdiff_t>(middle));
            run.sites.erase(run.sites.begin() + static_cast<std::ptrdiff_t>(middle));
            ok = C8IcReplay(run.descs, run.sites, emitted);
            run.descs.insert(run.descs.begin() + static_cast<std::ptrdiff_t>(middle), dropped);
            run.sites.insert(run.sites.begin() + static_cast<std::ptrdiff_t>(middle), dropped_site);
        } else {
            ok = C8IcReplay(run.descs, run.sites, emitted);
        }
        if (flip != nullptr) {
            (*flip)[0] ^= 0x01;
        }
        if (!ok) {
            z.oc_aborted.fetch_add(1, std::memory_order_relaxed);
            O::Abort(oc, emitted == 0 ? "native_refused_at_dispatch" : "native_failed");
        } else {
            z.oc_native_passes.fetch_add(1, std::memory_order_relaxed);
            O::Finish(oc);
        }
    }
    z.ref_issued.fetch_add(run.issued, std::memory_order_relaxed);
    z.ref_captured.fetch_add(run.captured, std::memory_order_relaxed);
    CC::Count(CC::Pass::Instancing, CC::Counter::DrawsReference, run.issued);
    if (run.captured != ref.draws.size() || run.issued != run.descs.size()) {
        run.unresolved = true; // (records the hook did not see issued, or a dispatch it did not see: not expected)
    }
    run.ref_out.unresolved = run.unresolved;
    run.cand_out.unresolved = run.unresolved;
    const bool described_all = run.described_all;
    const u32 issued = run.issued;
    CC::Submit(CC::Side::Reference, std::move(run.ref_out));
    CC::Submit(CC::Side::Candidate, std::move(run.cand_out));
    if (described_all) {
        CC::Count(CC::Pass::Instancing, CC::Counter::ViewsEligible);
        CC::Count(CC::Pass::Instancing, CC::Counter::DrawsNative, issued);
        CC::NoteCoverage(CC::Pass::Instancing, 0, issued, true, issued);
    } else {
        CC::Fallback(CC::Pass::Instancing, "vkb_describe_refused"); // (the reference ran: it was the fallback)
        CC::NoteCoverage(CC::Pass::Instancing, 0, issued, false, 0);
    }
}

nlohmann::json C8InstancingReport() {
    C8IcState& z = C8Ic();
    const auto v = [](const std::atomic<u64>& a) { return a.load(std::memory_order_relaxed); };
    nlohmann::json by_label = nlohmann::json::object(); // label (loop << 4 | UAV slot) -> the targets of begun checks
    {
        std::scoped_lock lock{z.mutex};
        for (const auto& [label, l] : z.by_label) {
            by_label[fmt::format("{:#x}", label)] = {{"loop", label >> 4}, {"uav_slot", label & 15}, {"targets", l.targets}, {"bytes", l.bytes},
                                                     {"min_bytes", l.targets != 0 ? l.min_bytes : 0}, {"max_bytes", l.max_bytes}, {"multiset", l.multiset}};
        }
    }
    nlohmann::json offsets = nlohmann::json::object();
    {
        std::scoped_lock lock{z.mutex};
        for (const auto& [at, n] : z.diff_offsets) {
            offsets[fmt::format("{:#x}", at)] = n;
        }
    }
    return {{"disabled_by_submit_failure", z.disabled.load(std::memory_order_relaxed)},
            {"passes", v(z.passes)},
            {"pilot", {{"passes_native", v(z.native_passes)}, {"dispatches_native", v(z.native_dispatches)}, {"submit_failed", v(z.submit_failed)},
                       {"refused_at_first_dispatch", v(z.refused_at_first)}, {"legacy_tail_passes", v(z.tail_passes)}, {"legacy_tail_dispatches", v(z.tail_dispatches)}}},
            {"descriptions", {{"owned_blocks", v(z.owned_blocks)}, {"engine_blocks", v(z.engine_blocks)}, {"inherited_counts", v(z.inherited_counts)}}},
            {"adapters", {{"table_words", v(z.adapter_puts)}, {"update_subresource", v(z.adapter_updates)}}},
            {"native_leaves", {{"on", C8NativeLeavesOn()}, {"updates_native", v(z.leaf_updates)}, {"updates_engine", v(z.leaf_engine_updates)},
                               {"table_words", v(z.leaf_puts)}, {"table_words_unchanged", v(z.leaf_puts_same)}, {"verify_compared", v(z.leaf_compared)},
                               {"verify_ctx_differs", v(z.leaf_ctx_differs)}, {"verify_device_differs", v(z.leaf_device_differs)},
                               {"verify_not_modelled", v(z.leaf_not_modelled)}}},
            {"verify", {{"reference_dispatches_issued", v(z.ref_issued)}, {"reference_dispatches_captured", v(z.ref_captured)}, {"described", v(z.described)},
                        {"describe_refused", v(z.describe_refused)}, {"variant_missing", v(z.variant_missing)}, {"unresolved", v(z.unresolved)},
                        {"boundary_dispatches", v(z.boundary_dispatches)}, {"boundary_differs", v(z.boundary_differs)},
                        {"object_words_differ", v(z.object_words_differ)}, {"boundary_diff_offsets", offsets}}},
            {"outcheck", {{"seen", v(z.oc_seen)}, {"sampled", v(z.oc_sampled)}, {"native_passes", v(z.oc_native_passes)}, {"aa_passes", v(z.oc_aa_passes)},
                          {"aborted", v(z.oc_aborted)}, {"gds_targets", v(z.oc_gds_targets)}, {"begun", v(z.oc_begun)}, {"controls", v(z.oc_controls)},
                          {"targets_per_check_mean", v(z.oc_begun) != 0 ? static_cast<double>(v(z.oc_targets)) / static_cast<double>(v(z.oc_begun)) : 0.0},
                          {"targets_per_check_max", v(z.oc_targets_max)},
                          {"target_bytes_per_check_mean", v(z.oc_begun) != 0 ? static_cast<double>(v(z.oc_target_bytes)) / static_cast<double>(v(z.oc_begun)) : 0.0},
                          {"target_bytes_per_check_max", v(z.oc_target_bytes_max)}, {"not_begun", v(z.oc_not_begun)},
                          {"aa_final_native", v(z.oc_aa_final_native)}, {"aa_final_failed", v(z.oc_aa_final_failed)},
                          {"multiset_targets", v(z.oc_multiset_targets)}, {"targets_by_label", by_label}}}};
}

// ------------------------------------------------------------------------------------------------------------------------------- C8 async: the skinning and wet families
// The async families: a generator's pass on the async compute context with its dispatches through Compute::DispatchNative (DispatchDesc::Queue::Async;
// native plan/c8/c8-async-skin-contract.md, c8-async-wet-contract.md). The run (C8SkRun), its description, dispatch, verify pairing, replay and outcheck plan
// are shared; C8AsyncPass drives one pass of a family (C8AsyncFamily: its Pass, counters, outcheck keys). Skin: GenerateSkin with SkinPlan::async (B3),
// TLG_C8_PASSES=skin. Wet: GenerateWet with WetPlan::async (B5), TLG_C8_PASSES=wet; its PM4 packets (+ 0xb8) and readbacks (CopyResource, Map, Unmap) stay
// the engine's calls in the live run, in their place between the dispatches (counted adapters pm4_packet, readback).
// The skinning loop's pass on the async compute context (GenerateSkin with SkinPlan::async; B3) under TLG_C8_PASSES=skin. The first family on the async queue:
// its dispatches go through Compute::DispatchNative with DispatchDesc::Queue::Async (native plan/c8/c8-async-skin-contract.md).
//   description  per dispatch, from the async context `jcc` as the generator left it at that dispatch (a dry run: its private copy): the shader + 0x1d10, the
//                four slot tables (resources + 0x1d18, 32; samplers + 0x2178; constant buffers + 0x21f8; unordered access views + 0x2118, with the counter starts
//                + 0x2158), the counter base + 0x22f8, the words the async layout reads (the staging table + 0x138 for the shader's table size, the counter
//                range + 0x1940, the immediate + 0x1944, the global table + 0x118) and the game queue (AsyncContextQueue: + 0x1c88, issue 74). A constant
//                buffer the pass updated is bound as owned bytes (the snapshot the update sent: the resource's size from the source, at the update); the
//                others as the engine's.
//   pilot        GenerateSkin runs live (its table words, ring copies, UpdateSubresource and the context wait are the engine-visible work of the pass: the
//                counted adapters ctx_setter, update_subresource, context_wait) and each dispatch is replaced: DispatchNative (only while jcc + 0x1c7c is set,
//                as TagAsc dispatches), then AsyncContextEffects (TagAsc's AscSideEffects). A refusal: that dispatch and the rest of the pass legacy (at the
//                first: the pass's fallback; later: the leak gate). A Submit failure switches the family off.
//   verify       GenerateSkin runs live with the async reference sink; per dispatch, before it: the description and the candidate's effects over a copy of
//                the context; after it: DescribeNative, the reference's record and the boundary (the copy against the context, bytes 0 .. 0x2300; the noted
//                object words against the objects now). Paired in dispatch order.
//   outcheck     a sampled verify instance, as the instancing family's (C8IcOutcheckPlan): a dry run gives the descriptions and the targets (the buffers behind
//                every UAV the pass binds, labelled by UAV slot; texture UAVs by view; the GDS counter range when a dispatch binds the GDS); the check begins
//                at the pass's first dispatch (after the bone matrices went into the ring); every copy is made on the pass's async queue (Meta::queue), so it
//                is released with the pass's dispatches in stream order. TLG_C8_OUTCHECK_CONTROL=aa first (the A/A control: skinning may append or
//                accumulate in an order the GPU picks); TLG_C8_SKIN_MULTISET="slot:spec,..." as TLG_C8_IC_MULTISET, by UAV slot.
constexpr u32 C8SkCtxBytes = 0x2300; // (the async context's words the backend and TagAsc read and write end at + 0x22ff)
constexpr u64 C8SkView = 0x5c00, C8SkViewAA = 0x5caa; // outcheck Meta.view keys
constexpr u32 C8SkMaxTargets = 512, C8SkMaxImageTargets = 16;

/// One run of the family over the pass (thread-local): role 1 pilot, 2 verify reference, 3 dry run (descriptions only), 4 the A/A's first native pass
struct C8SkState;
struct C8SkRun {
    // the family (set once by its driver; Reset keeps them): the Pass, its counters, the outcheck label of a dispatch site (label << 4 | UAV slot)
    Core::C8::Pass pass{Core::C8::Pass::Skin};
    C8SkState* state{nullptr};
    u32 (*label_of)(u64 site){nullptr};
    u32 role{0};
    u64 ctx{0};   // the async context (jcc)
    u32 queue{0}; // its game queue (issue 74)
    std::unordered_map<u64, std::pair<u32, u32>> updated; // constant buffer object -> (offset, size) of its last update's bytes in `bytes`
    std::vector<u8> bytes;
    std::vector<Core::Vkb::Compute::DispatchDesc> descs; // per dispatch, in order (verify, dry run, A/A)
    std::vector<u64> sites;
    std::vector<std::array<u32, 3>> groups;
    // pilot
    bool native_off{false}, failed{false};
    u32 emitted{0}, legacy{0}, idle{0}; // idle: dispatches the context did not record (jcc + 0x1c7c clear: effects only, as TagAsc)
    const char* why{nullptr};
    u32 puts{0}, updates{0}, waits{0}, pm4{0}, readbacks{0}; // the counted adapters of the live run
    // verify
    Core::C8::PassRecord* ref{nullptr};
    Core::C8::PassRecord ref_out, cand_out;
    size_t records_before{0};
    std::vector<u8> scratch;
    std::vector<std::pair<u64, u32>> writes;
    bool described_all{true}, unresolved{false};
    u32 captured{0}, issued{0};
    // outcheck
    std::vector<Core::Vkb::Stream::Outcheck::Target> oc_targets;
    Core::Vkb::Stream::Outcheck::Meta oc_meta{};
    Core::Vkb::Stream::Outcheck::Check* oc{nullptr};
    bool oc_planned{false}, oc_started{false};
    void Reset(u32 r, u64 c) {
        role = r, ctx = c;
        queue = NativeDraw::AsyncContextQueue(c);
        updated.clear(), bytes.clear(), descs.clear(), sites.clear(), groups.clear();
        native_off = failed = false;
        emitted = legacy = idle = 0;
        why = nullptr;
        puts = updates = waits = pm4 = readbacks = 0;
        ref = nullptr;
        ref_out = {}, cand_out = {};
        records_before = 0;
        writes.clear();
        described_all = true, unresolved = false;
        captured = issued = 0;
        oc_targets.clear();
        oc_meta = {};
        oc = nullptr;
        oc_planned = oc_started = false;
    }
};

struct C8SkState {
    std::atomic<u64> seq{0};
    std::atomic<bool> disabled{false};
    std::atomic<u64> passes{0}, not_async{0}, dry_faulted{0}, targets_changed{0}, adapter_pm4{0}, adapter_readbacks{0}, native_passes{0}, native_dispatches{0}, idle_dispatches{0}, submit_failed{0}, refused_at_first{0}, tail_passes{0},
        tail_dispatches{0};
    std::atomic<u64> ref_issued{0}, ref_captured{0}, described{0}, describe_refused{0}, variant_missing{0}, unresolved{0};
    std::atomic<u64> boundary_dispatches{0}, boundary_differs{0}, object_words_differ{0};
    std::atomic<u64> adapter_puts{0}, adapter_updates{0}, adapter_waits{0}, owned_blocks{0}, engine_blocks{0}, short_updates{0}, inherited_counts{0},
        staging_dwords{0};
    std::atomic<u64> oc_seen{0}, oc_sampled{0}, oc_native_passes{0}, oc_aa_passes{0}, oc_aborted{0}, oc_gds_targets{0};
    std::atomic<u64> oc_begun{0}, oc_targets{0}, oc_target_bytes{0}, oc_targets_max{0}, oc_target_bytes_max{0}, oc_controls{0};
    std::atomic<u64> oc_not_begun{0}, oc_aa_final_native{0}, oc_aa_final_failed{0}, oc_multiset_targets{0};
    std::map<u32, u64> queues; // (mutex) the game queues the passes ran on -> passes
    std::map<u32, u64> diff_offsets; // (mutex) the first differing context offset of a boundary difference -> dispatches (at most 64 offsets)
    std::map<std::string, u64> refusals; // (mutex) the pilot's first refusal of a pass -> passes
    std::mutex mutex;
};
C8SkState& C8Sk() {
    static C8SkState state;
    return state;
}
const std::vector<C8IcMs>& C8SkMultiset() {
    static const std::vector<C8IcMs> list = C8ParseMultiset(std::getenv("TLG_C8_SKIN_MULTISET"));
    return list;
}
/// A counted adapter call of the live run: 0 a table write, 1 the context's wait (+ 0x78), 2 a PM4 packet (+ 0xb8), 3 a readback (CopyResource, Map, Unmap)
void C8SkNote(C8SkRun& run, u32 what) {
    ++(what == 0 ? run.puts : what == 1 ? run.waits : what == 2 ? run.pm4 : run.readbacks);
}
/// The pass updated constant buffer `resource` from `source` (`available` bytes readable there: a dry run's copy is 0x400 bytes)
void C8SkUpdate(C8SkRun& run, u64 resource, const u8* source, u32 available) {
    ++run.updates;
    const u32 need = R<u32>(resource + 0x180);
    if (need == 0 || need > available) {
        run.updated.erase(resource); // (bound as the engine's: the snapshot would be incomplete)
        run.state->short_updates.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const u32 at = static_cast<u32>(run.bytes.size());
    run.bytes.insert(run.bytes.end(), source, source + need);
    run.updated[resource] = {at, need};
}
/// (r3p11) The description of an async dispatch from the async context's words at `base` (the context itself, or a dry run's copy): the shader (`cs`: given
/// explicitly, else the context's 0x1d10), the layout words, the staging dwords, SRV 0x1d18[32], samplers 0x2178[16], UAV 0x2118[8] with their counts, and CB
/// 0x21f8[16] through `cb` (null: each as the engine's buffer, Kind::Engine). Returns the staging dwords copied. Shared by the skinning family (C8SkDescribe)
/// and the AO downstream check (C8AoDownstream).
using C8AsyncCbFn = void (*)(void* self, const Core::Vkb::Graphics::ObjectRef& r, u32 slot, Core::Vkb::Compute::DispatchDesc& d);
u32 C8AsyncDescribeWords(const u8* base, u64 cs, u32 x, u32 y, u32 queue, Core::Vkb::Compute::DispatchDesc& d, C8AsyncCbFn cb, void* self,
                         u64* inherited_counts = nullptr) {
    namespace CP = Core::Vkb::Compute;
    namespace CG = Core::Vkb::Graphics;
    const auto word = [&](u32 address) { u64 v = 0; std::memcpy(&v, base + address, 8); return v; };
    const auto word32 = [&](u32 address) { u32 v = 0; std::memcpy(&v, base + address, 4); return v; };
    d.Clear();
    d.queue = CP::DispatchDesc::Queue::Async;
    d.async_queue = queue;
    d.x = x, d.y = y, d.z = 1;
    d.cs = C8IcRef(cs != 0 ? cs : word(0x1d10));
    d.gds_base = word32(0x22f8);
    d.counter_range = word32(0x1940);
    d.immediate = word32(0x1944);
    d.global_table = word(0x118);
    u32 staging = 0;
    if (d.cs.object != 0 && IsHeapPointer(R<u64>(d.cs.object + 0x120))) {
        staging = std::min<u32>(R<u16>(d.cs.object + 0x130), 0x600);
        d.staging.resize(staging);
        std::memcpy(d.staging.data(), base + 0x138, staging * sizeof(u32));
    }
    for (u32 s = 0; s < 32; ++s) {
        if (const CG::ObjectRef r = C8IcRef(word(0x1d18 + s * 8)); r.object != 0) {
            d.slots.push_back({.kind = 1, .slot = static_cast<u8>(s), .object = r});
        }
    }
    for (u32 s = 0; s < 16; ++s) {
        if (const CG::ObjectRef r = C8IcRef(word(0x2178 + s * 8)); r.object != 0) {
            d.slots.push_back({.kind = 2, .slot = static_cast<u8>(s), .object = r});
        }
    }
    for (u32 s = 0; s < 16; ++s) {
        const CG::ObjectRef r = C8IcRef(word(0x21f8 + s * 8));
        if (r.object == 0) {
            continue;
        }
        if (cb != nullptr) {
            cb(self, r, s, d);
        } else {
            d.slots.push_back({.kind = 3, .slot = static_cast<u8>(s), .cb = {.kind = CG::ConstRange::Kind::Engine, .buffer = r}});
        }
    }
    for (u32 s = 0; s < 8; ++s) {
        if (const CG::ObjectRef r = C8IcRef(word(0x2118 + s * 8)); r.object != 0) {
            const u32 count = word32(0x2158 + s * 4);
            d.slots.push_back({.kind = 4, .slot = static_cast<u8>(s), .object = r, .initial_count = count});
            if (inherited_counts != nullptr && count != ~0u) {
                ++*inherited_counts;
            }
        }
    }
    return staging;
}
/// The description of the dispatch about to be made, from the async context's words at `base` (the context itself, or a dry run's copy)
void C8SkDescribe(C8SkRun& run, const u8* base, u32 x, Core::Vkb::Compute::DispatchDesc& d) {
    namespace CG = Core::Vkb::Graphics;
    C8SkState& st = *run.state;
    u64 counts = 0;
    const u32 staging = C8AsyncDescribeWords(
        base, 0, x, 1, run.queue, d,
        [](void* self, const CG::ObjectRef& r, u32 s, Core::Vkb::Compute::DispatchDesc& d) {
            C8SkRun& run = *static_cast<C8SkRun*>(self);
            if (const auto it = run.updated.find(r.object); it != run.updated.end()) {
                const u32 at = static_cast<u32>(d.constants.size());
                d.constants.insert(d.constants.end(), run.bytes.begin() + it->second.first, run.bytes.begin() + it->second.first + it->second.second);
                d.slots.push_back({.kind = 3, .slot = static_cast<u8>(s), .cb = {.kind = CG::ConstRange::Kind::Owned, .offset = at, .size = it->second.second, .buffer = r}});
                run.state->owned_blocks.fetch_add(1, std::memory_order_relaxed);
            } else {
                d.slots.push_back({.kind = 3, .slot = static_cast<u8>(s), .cb = {.kind = CG::ConstRange::Kind::Engine, .buffer = r}});
                run.state->engine_blocks.fetch_add(1, std::memory_order_relaxed);
            }
        },
        &run, &counts);
    st.staging_dwords.fetch_add(staging, std::memory_order_relaxed);
    st.inherited_counts.fetch_add(counts, std::memory_order_relaxed);
}
/// Whether the async context records its dispatches now (TagAsc dispatches only while jcc + 0x1c7c is set; its side effects are made either way)
bool C8SkRecording(const C8SkRun& run) {
    return R<u8>(run.ctx + 0x1c7c) != 0;
}
void C8SkOutcheckStart(C8SkRun& run);
/// The family's part of a dispatch of the generator (before it). True: taken (natively, or recorded only by a dry run): the legacy dispatch is not made.
bool C8SkDispatch(C8SkRun& run, const Target& t, u32 x, u64 site) {
    namespace CP = Core::Vkb::Compute;
    namespace CG = Core::Vkb::Graphics;
    namespace CC = Core::C8;
    if ((run.role == 2 || run.role == 4) && run.oc_planned && !run.oc_started) {
        C8SkOutcheckStart(run); // (the pass's first dispatch: the pre-state saved here)
    }
    const auto native = [&](const CP::DispatchDesc& desc) -> bool { // (pilot and A/A: the dispatch natively, then TagAsc's side effects)
        if (!C8SkRecording(run)) {
            ++run.idle;
            NativeDraw::AsyncContextEffects(run.ctx, x, 1, 1, true);
            return true;
        }
        const CP::DispatchResult res = CP::DispatchNativeEx(desc, CG::Site{.ghidra = site, .family = static_cast<u8>(run.pass)}); // (rev3 C2 / C4)
        if (res.outcome == CG::DrawOutcome::Rejected) {
            run.why = run.why != nullptr ? run.why : res.why == CP::NativeWhy::Count ? "vkb_refused_at_dispatch" : C8IcWhy(res.why);
            run.native_off = true;
            ++run.legacy;
            return false; // (this dispatch and the rest of the pass legacy)
        }
        ++run.emitted;
        if (res.outcome == CG::DrawOutcome::Dropped) { // (dropped on THIS thread: no other worker's drop can move it)
            run.failed = true;
            run.native_off = true;
        }
        NativeDraw::AsyncContextEffects(run.ctx, x, 1, 1, true);
        return true;
    };
    if (run.role == 4) {
        C8SkDescribe(run, t.base, x, run.descs.emplace_back());
        run.sites.push_back(site), run.groups.push_back({x, 1, 1});
        if (run.native_off) {
            ++run.legacy;
            return false;
        }
        return native(run.descs.back());
    }
    if (run.role == 3) {
        C8SkDescribe(run, t.base, x, run.descs.emplace_back());
        run.sites.push_back(site), run.groups.push_back({x, 1, 1});
        NativeDraw::AsyncContextEffects(reinterpret_cast<u64>(t.base), x, 1, 1, false); // (the copy as the next dispatch sees it: counter starts, range, counters)
        return true;
    }
    if (run.role == 1) {
        if (run.native_off) {
            ++run.legacy;
            return false;
        }
        thread_local CP::DispatchDesc desc;
        C8SkDescribe(run, t.base, x, desc);
        return native(desc);
    }
    if (run.role == 2) {
        C8SkDescribe(run, t.base, x, run.descs.emplace_back());
        run.sites.push_back(site), run.groups.push_back({x, 1, 1});
        std::memcpy(run.scratch.data(), reinterpret_cast<const void*>(run.ctx), C8SkCtxBytes);
        run.writes.clear();
        NativeDraw::AsyncContextEffects(reinterpret_cast<u64>(run.scratch.data()), x, 1, 1, false, &run.writes);
        run.records_before = run.ref->draws.size();
    }
    return false;
}
/// Verify, after the reference's dispatch: the pair and the boundary entries
void C8SkAfter(C8SkRun& run) {
    namespace CP = Core::Vkb::Compute;
    namespace CC = Core::C8;
    if (run.role != 2) {
        return;
    }
    C8SkState& z = *run.state;
    const u32 i = run.issued++;
    const bool captured = run.ref->draws.size() != run.records_before;
    run.captured += captured ? 1 : 0;
    const auto put = [](CC::PassRecord& out, const CC::DrawRecord& src) {
        CC::DrawRecord& r = out.draws.emplace_back(src);
        r.epoch = out.id.epoch;
        r.frame = out.id.frame;
        r.view = out.id.view;
        r.pass_index = out.id.pass_index;
        r.ordinal = static_cast<u32>(out.draws.size() - 1);
    };
    thread_local CC::DrawRecord described;
    described = CC::DrawRecord{};
    const CP::DispatchDesc& d = run.descs.back();
    bool have = CP::DescribeNative(d, described), placeholder = false; // (after the reference: it compiled the variant if the module had none)
    (have ? z.described : z.describe_refused).fetch_add(1, std::memory_order_relaxed);
    if (!have) {
        run.described_all = false;
        CP::NativeWhy w{};
        if (!CP::CanDispatchNative(d, &w) && w == CP::NativeWhy::VariantMissing && captured) {
            described = CC::DrawRecord{}; // the reference's variant exists now and the candidate's key finds none: the keys differ (a mismatch)
            const std::array<u32, 8> words = {0x10u, d.x, d.y, d.z, 1u, 0u, 0xffffffffu, 0xffffffffu};
            described.SetState(words.data(), static_cast<u32>(words.size()));
            described.args = {d.x, d.y, 0, d.z, CC::ArgsKind::Dispatch};
            placeholder = true;
            z.variant_missing.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (captured && (have || placeholder)) {
        put(run.ref_out, run.ref->draws[run.records_before]);
        put(run.cand_out, described);
    } else {
        run.unresolved = true;
        z.unresolved.fetch_add(1, std::memory_order_relaxed);
    }
    z.boundary_dispatches.fetch_add(1, std::memory_order_relaxed);
    const u8* live = reinterpret_cast<const u8*>(run.ctx);
    const u8* cand = run.scratch.data();
    u32 cand_word = 0, ref_word = 0;
    if (std::memcmp(live, cand, C8SkCtxBytes) != 0) {
        u32 at = 0;
        while (at + 4 <= C8SkCtxBytes && std::memcmp(live + at, cand + at, 4) == 0) {
            at += 4;
        }
        std::memcpy(&cand_word, cand + at, 4);
        std::memcpy(&ref_word, live + at, 4);
        cand_word ^= 0x80000000u | at;
        ref_word ^= 0x80000000u | at;
        z.boundary_differs.fetch_add(1, std::memory_order_relaxed);
        std::scoped_lock lock{z.mutex};
        if (z.diff_offsets.size() < 64 || z.diff_offsets.contains(at)) {
            ++z.diff_offsets[at];
        }
    }
    const u32 tag = 0x40000000u | 0x3e0000u | (i & 0xffffu);
    run.cand_out.effects.push_back(C8IcEffect(tag, &cand_word, 4));
    run.ref_out.effects.push_back(C8IcEffect(tag, &ref_word, 4));
    thread_local std::vector<u64> cand_words, ref_words;
    cand_words.clear(), ref_words.clear();
    for (const auto& [address, value] : run.writes) {
        cand_words.insert(cand_words.end(), {address, u64{value}});
        ref_words.insert(ref_words.end(), {address, u64{R<u32>(address)}});
    }
    if (cand_words != ref_words) {
        z.object_words_differ.fetch_add(1, std::memory_order_relaxed);
    }
    const u32 object_tag = 0x40000000u | 0x3f0000u | (i & 0xffffu);
    run.cand_out.effects.push_back(C8IcEffect(object_tag, cand_words.data(), static_cast<u32>(cand_words.size() * 8)));
    run.ref_out.effects.push_back(C8IcEffect(object_tag, ref_words.data(), static_cast<u32>(ref_words.size() * 8)));
}
/// The descriptions natively, in order (outcheck replays: no side effects, the live run made them). False: one was refused or dropped.
bool C8SkReplay(const C8SkRun& run, u32& emitted) {
    namespace CP = Core::Vkb::Compute;
    namespace CG = Core::Vkb::Graphics;
    emitted = 0;
    for (size_t i = 0; i < run.descs.size(); ++i) {
        if (CP::DispatchNativeEx(run.descs[i], CG::Site{.ghidra = run.sites[i], .family = static_cast<u8>(run.pass)}).outcome != CG::DrawOutcome::Recorded) {
            return false; // (rev3 C5)
        }
        ++emitted;
    }
    return true;
}
/// The outcheck target of a UAV slot of a description: the buffer view's range of its buffer, or the texture view (false: a buffer that cannot be resolved)
bool C8SkUavTarget(const Core::Vkb::Compute::SlotRef& s, u32 label, Core::Vkb::Stream::Outcheck::Target& target) {
    const u64 view = s.object.object;
    target = {};
    target.label = label << 4 | s.slot;
    if (R<u32>(view + 0x44) != 1) {
        target.view_id = R<u64>(view + 0x10);
        return true;
    }
    const u64 buffer = R<u64>(view + 0x30);
    const u64 bytes = buffer != 0 ? R<u32>(buffer + 0x180) : 0;
    u64 offset = 0, size = bytes;
    Core::Vkb::ViewRange(view, false, buffer, bytes, offset, size);
    target.buffer = buffer, target.offset = offset, target.size = size & ~u64{3};
    return buffer != 0 && target.size != 0;
}
/// Whether every UAV the descriptions bind is one of the planned targets (the live run's jobs can differ from the dry run's: the lists are read without the
/// engine's locks in the dry run)
bool C8SkTargetsCover(const C8SkRun& run) {
    namespace O = Core::Vkb::Stream::Outcheck;
    for (size_t i = 0; i < run.descs.size(); ++i) {
        for (const Core::Vkb::Compute::SlotRef& s : run.descs[i].slots) {
            O::Target t{};
            if (s.kind != 4 || !C8SkUavTarget(s, 0, t)) {
                if (s.kind == 4) {
                    return false;
                }
                continue;
            }
            const bool known = std::any_of(run.oc_targets.begin(), run.oc_targets.end(), [&](const O::Target& k) {
                return k.view_id == t.view_id && k.buffer == t.buffer && k.offset == t.offset && k.size == t.size;
            });
            if (!known) {
                return false;
            }
        }
    }
    return true;
}
/// Outcheck, before the pass: a dry run of the generator (`dry_gen(target, run)` over a private copy of the async context `ctx`, guarded) gives the
/// descriptions and the targets (labelled label_of(site) << 4 | UAV slot; `multiset` by label), into `run`. False: not checked (counted). The check itself
/// begins at the pass's first dispatch (C8SkOutcheckStart).
template <typename Gen>
bool C8AsyncOutcheckPlan(u64 ctx, Gen& dry_gen, const std::vector<C8IcMs>& multiset, u64 view, u64 view_aa, C8SkRun& dry, C8SkRun& run,
                         const Core::C8::PassIdentity& id, bool& control, bool& aa) {
    namespace O = Core::Vkb::Stream::Outcheck;
    namespace CP = Core::Vkb::Compute;
    namespace CC = Core::C8;
    C8SkState& z = *run.state;
    const C8IcOutcheckConfig& cfg = C8IcOC();
    const u64 seen = z.oc_seen.fetch_add(1, std::memory_order_relaxed);
    if (seen >= 8 && seen % cfg.every != 0) {
        return false;
    }
    aa = cfg.aa;
    if (!C8SkRecording(run)) {
        O::Skip("async_context_not_recording");
        return false;
    }
    // the dry run: the generator over a private copy of the context (no engine-visible write, no dispatch), the descriptions recorded
    std::vector<u8> copy(reinterpret_cast<const u8*>(ctx), reinterpret_cast<const u8*>(ctx) + C8SkCtxBytes);
    dry.pass = run.pass, dry.state = run.state, dry.label_of = run.label_of;
    dry.Reset(3, ctx);
    Target t;
    t.live = false;
    t.base = copy.data();
    struct DryArgs {
        Gen* gen;
        Target* t;
        C8SkRun* dry;
    } args{&dry_gen, &t, &dry};
    if (!NativeDraw::GuardedCall([](void* p) { auto* a = static_cast<DryArgs*>(p); (*a->gen)(*a->t, a->dry); }, &args)) {
        z.dry_faulted.fetch_add(1, std::memory_order_relaxed);
        O::Skip("dry_run_faulted");
        return false;
    }
    if (dry.descs.empty()) {
        O::Skip("no_dispatches");
        return false;
    }
    std::vector<O::Target>& targets = run.oc_targets;
    targets.clear();
    bool gds = false, images = false;
    for (size_t di = 0; di < dry.descs.size(); ++di) {
        const CP::DispatchDesc& d = dry.descs[di];
        CP::NativeWhy w{};
        if (!CP::CanDispatchNative(d, &w)) {
            O::Skip(C8IcWhy(w));
            return false;
        }
        thread_local CC::DrawRecord rec;
        rec = CC::DrawRecord{};
        if (!CP::DescribeNative(d, rec)) {
            O::Skip("describe_refused");
            return false;
        }
        for (u32 b = 0; b < rec.binding_count && b < rec.bindings.size(); ++b) {
            gds |= rec.bindings[b].slot == 0x700 && rec.bindings[b].kind == static_cast<u8>(CC::BindKind::Other);
        }
        const u32 label = run.label_of != nullptr ? run.label_of(dry.sites[di]) : 0;
        for (const CP::SlotRef& s : d.slots) {
            if (s.kind != 4) {
                continue;
            }
            O::Target target{};
            if (!C8SkUavTarget(s, label, target)) {
                O::Skip("uav_buffer_unknown");
                return false;
            }
            if (target.buffer != 0) {
                C8ApplyMultiset(multiset, target);
            } else {
                images = true;
            }
            const bool known = std::any_of(targets.begin(), targets.end(), [&](const O::Target& k) {
                return k.view_id == target.view_id && k.buffer == target.buffer && k.offset == target.offset && k.size == target.size;
            });
            if (!known) {
                targets.push_back(target);
            }
        }
    }
    if (gds && !aa && dry.descs.front().gds_base + 32 <= (64u << 10)) {
        targets.push_back(O::Target{.offset = dry.descs.front().gds_base, .size = 32, .gds = true, .label = 0xf00}); // (the counters of UAV slots 0 .. 7)
        z.oc_gds_targets.fetch_add(1, std::memory_order_relaxed);
    }
    const u64 image_targets = static_cast<u64>(std::count_if(targets.begin(), targets.end(), [](const O::Target& k) { return k.view_id != 0; }));
    if (targets.empty() || targets.size() > C8SkMaxTargets || image_targets > C8SkMaxImageTargets) {
        O::Skip(targets.empty() ? "no_targets" : image_targets > C8SkMaxImageTargets ? "too_many_image_targets" : "too_many_targets");
        return false;
    }
    if (aa && (gds || images)) {
        O::Skip("aa_needs_buffer_targets"); // (the A/A puts the pre-state back with Meta::poison, which takes engine buffers only)
        return false;
    }
    const u64 k = z.oc_sampled.fetch_add(1, std::memory_order_relaxed);
    control = !aa && cfg.control && (cfg.every_control || k % 4 == 3);
    run.oc_meta = O::Meta{.frame = Core::DebugServer::PresentCount(), .view = aa ? view_aa : view, .seq = id.frame, .control = control, .poison = aa};
    run.oc_meta.queue = run.queue; // issue 74: the copies on the pass's async queue (released with its dispatches, in stream order)
    run.oc_planned = true;
    return true;
}
/// Outcheck at the pass's first dispatch: the targets saved (the async context takes no pending Map before a dispatch)
void C8SkOutcheckStart(C8SkRun& run) {
    namespace O = Core::Vkb::Stream::Outcheck;
    C8SkState& z = *run.state;
    run.oc_started = true;
    const char* why = nullptr;
    run.oc = O::Begin(std::span<const O::Target>{run.oc_targets.data(), run.oc_targets.size()}, run.oc_meta, why);
    if (run.oc == nullptr) {
        z.oc_not_begun.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    u64 bytes = 0;
    u64 multiset = 0;
    for (const O::Target& t : run.oc_targets) {
        bytes += t.size;
        multiset += t.multiset_dwords != 0 || t.multiset_count != 0 ? 1 : 0;
    }
    const auto raise = [](std::atomic<u64>& m, u64 value) {
        u64 cur = m.load(std::memory_order_relaxed);
        while (value > cur && !m.compare_exchange_weak(cur, value, std::memory_order_relaxed)) {
        }
    };
    z.oc_begun.fetch_add(1, std::memory_order_relaxed);
    z.oc_targets.fetch_add(run.oc_targets.size(), std::memory_order_relaxed);
    z.oc_target_bytes.fetch_add(bytes, std::memory_order_relaxed);
    z.oc_multiset_targets.fetch_add(multiset, std::memory_order_relaxed);
    raise(z.oc_targets_max, run.oc_targets.size());
    raise(z.oc_target_bytes_max, bytes);
    z.oc_controls.fetch_add(run.oc_meta.control ? 1 : 0, std::memory_order_relaxed);
}

/// An async family: its Pass, counters, outcheck view keys, multiset list and the outcheck label of a dispatch site
struct C8AsyncFamily {
    Core::C8::Pass pass;
    C8SkState* state;
    u32 (*label_of)(u64 site);
    const std::vector<C8IcMs>& (*multiset)();
    u64 view, view_aa;
};
/// The pass of an async family's generator (`gen(target, run)`: the generator over `target`, told the run, or alone with null) on the context `ctx` (an
/// async compute context when `async`). Always completes the pass: natively, or legacy with a fallback reason.
template <typename Gen>
void C8AsyncPass(const C8AsyncFamily& f, Target& live, bool async, u64 ctx, Gen&& gen) {
    namespace CP = Core::Vkb::Compute;
    namespace CC = Core::C8;
    namespace O = Core::Vkb::Stream::Outcheck;
    C8SkState& z = *f.state;
    z.passes.fetch_add(1, std::memory_order_relaxed);
    CC::Count(f.pass, CC::Counter::ViewsAttempted);
    const auto legacy = [&](const char* why) {
        CC::Fallback(f.pass, why);
        gen(live, nullptr);
        CC::NoteCoverage(f.pass, 0, static_cast<u64>(live.draws), false, 0);
    };
    if (!async) {
        z.not_async.fetch_add(1, std::memory_order_relaxed);
        return legacy("device_context_pass"); // (the family takes the async context's pass only)
    }
    if (z.disabled.load(std::memory_order_relaxed)) {
        return legacy("family_disabled");
    }
    if (!CC::Live()) {
        return legacy("live_off");
    }
    thread_local C8SkRun run;
    run.pass = f.pass, run.state = f.state, run.label_of = f.label_of;
    const auto note_adapters = [&] {
        CC::NoteAdapter(f.pass, CC::AdapterKind::CtxSetter, run.puts);
        CC::NoteAdapter(f.pass, CC::AdapterKind::UpdateSubresource, run.updates);
        CC::NoteAdapter(f.pass, CC::AdapterKind::ContextWait, run.waits);
        CC::NoteAdapter(f.pass, CC::AdapterKind::Pm4Packet, run.pm4);
        CC::NoteAdapter(f.pass, CC::AdapterKind::Readback, run.readbacks);
        z.adapter_puts.fetch_add(run.puts, std::memory_order_relaxed);
        z.adapter_updates.fetch_add(run.updates, std::memory_order_relaxed);
        z.adapter_waits.fetch_add(run.waits, std::memory_order_relaxed);
        z.adapter_pm4.fetch_add(run.pm4, std::memory_order_relaxed);
        z.adapter_readbacks.fetch_add(run.readbacks, std::memory_order_relaxed);
    };
    if (CC::PilotOn(f.pass)) {
        run.Reset(1, ctx);
        {
            std::scoped_lock lock{z.mutex};
            ++z.queues[run.queue];
        }
        gen(live, &run);
        if (run.emitted == 0 && run.idle == 0) {
            z.refused_at_first.fetch_add(1, std::memory_order_relaxed);
            {
                std::scoped_lock lock{z.mutex};
                ++z.refusals[run.why != nullptr ? run.why : "no_dispatches"];
            }
            CC::Fallback(f.pass, run.why != nullptr ? run.why : "no_dispatches");
            CC::NoteCoverage(f.pass, 0, static_cast<u64>(live.draws), false, 0);
            return;
        }
        note_adapters();
        z.native_dispatches.fetch_add(run.emitted, std::memory_order_relaxed);
        z.idle_dispatches.fetch_add(run.idle, std::memory_order_relaxed);
        if (run.legacy != 0) {
            z.tail_passes.fetch_add(1, std::memory_order_relaxed);
            z.tail_dispatches.fetch_add(run.legacy, std::memory_order_relaxed);
            CC::NoteLegacy(f.pass, CC::LegacyKind::Recapture, run.legacy, CC::LegacyScope::NativeInstance); // (the leak gate)
        }
        CC::Count(f.pass, CC::Counter::ViewsEligible);
        CC::Count(f.pass, CC::Counter::DrawsNative, run.emitted);
        if (run.failed) {
            z.submit_failed.fetch_add(1, std::memory_order_relaxed);
            z.disabled.store(true, std::memory_order_relaxed);
        } else if (run.legacy == 0) {
            z.native_passes.fetch_add(1, std::memory_order_relaxed);
            CC::Count(f.pass, CC::Counter::ViewsExecutedNative);
        }
        CC::NoteCoverage(f.pass, 0, static_cast<u64>(live.draws), true, run.emitted);
        return;
    }
    // Verify (outcheck included)
    const CC::PassIdentity id{.pass = f.pass, .image = 0, .epoch = 0, .frame = z.seq.fetch_add(1, std::memory_order_relaxed), .view = 0, .pass_index = 0};
    bool oc_control = false, oc_aa = false;
    thread_local C8SkRun dry;
    run.Reset(2, ctx);
    {
        std::scoped_lock lock{z.mutex};
        ++z.queues[run.queue];
    }
    const bool oc_planned = CC::OutcheckOn(f.pass) && C8AsyncOutcheckPlan(ctx, gen, f.multiset(), f.view, f.view_aa, dry, run, id, oc_control, oc_aa);
    if (oc_planned && oc_aa) {
        // the A/A control, from the true pre-state at the pass's first dispatch: the live generator with its dispatches native (N1, the reference side), the
        // pre-state back, the same descriptions again (N2), the pre-state back (Meta::poison), and the descriptions once more for the frame's output
        run.role = 4;
        gen(live, &run);
        O::Check* const oc = run.oc;
        if (oc != nullptr) {
            u32 emitted = 0;
            if (run.legacy != 0 || run.idle != 0 || !C8SkTargetsCover(run)) {
                z.oc_aborted.fetch_add(1, std::memory_order_relaxed);
                const bool changed = run.legacy == 0 && run.idle == 0;
                z.targets_changed.fetch_add(changed ? 1 : 0, std::memory_order_relaxed);
                O::Abort(oc, run.legacy != 0 ? "native_refused_at_dispatch" : run.idle != 0 ? "async_context_not_recording" : "targets_changed"); // (R back)
            } else {
                O::Reference(oc);
                if (!C8SkReplay(run, emitted)) {
                    z.oc_aborted.fetch_add(1, std::memory_order_relaxed);
                    O::Abort(oc, "native_failed"); // (R back: the first native pass's output)
                } else {
                    z.oc_aa_passes.fetch_add(1, std::memory_order_relaxed);
                    O::Finish(oc); // (the pre-state back: Meta::poison)
                    const bool final_ok = C8SkReplay(run, emitted);
                    (final_ok ? z.oc_aa_final_native : z.oc_aa_final_failed).fetch_add(1, std::memory_order_relaxed);
                }
            }
        }
        CC::Fallback(f.pass, "outcheck_aa"); // (an A/A pass: not a verify instance)
        CC::NoteCoverage(f.pass, 0, static_cast<u64>(live.draws), false, 0);
        return;
    }
    CC::PassRecord ref;
    ref.id = id;
    run.ref = &ref;
    run.ref_out.id = id;
    run.cand_out.id = id;
    run.scratch.resize(C8SkCtxBytes);
    {
        struct SinkScope {
            explicit SinkScope(CC::PassRecord* r) { CP::SetReferenceSink(r, true); } // (the async context's captured dispatches)
            ~SinkScope() { CP::SetReferenceSink(nullptr); }
        } sink_scope{&ref};
        gen(live, &run);
    }
    if (O::Check* const oc = run.oc; oc != nullptr) {
        if (!C8SkTargetsCover(run)) {
            z.oc_aborted.fetch_add(1, std::memory_order_relaxed);
            z.targets_changed.fetch_add(1, std::memory_order_relaxed);
            O::Abort(oc, "targets_changed"); // (a UAV the dry run did not see: the replay would write it twice; R back, nothing replayed)
        } else {
            O::Reference(oc);
            std::vector<u8>* flip = nullptr;
            // the positive controls: '1' the first owned byte of the first dispatch with owned bytes flipped; '2' no native dispatch (every target the pass
            // writes differs); '3' the middle dispatch left out
            const char kind = oc_control ? C8IcOC().control_kind : '0';
            if (kind == '1') {
                for (CP::DispatchDesc& d : run.descs) {
                    if (!d.constants.empty()) {
                        flip = &d.constants;
                        break;
                    }
                }
            }
            if (flip != nullptr) {
                (*flip)[0] ^= 0x01;
            }
            u32 emitted = 0;
            bool ok = true;
            if (kind == '2') {
                ok = true; // (nothing issued)
            } else if (kind == '3' && run.descs.size() > 1) {
                const size_t middle = run.descs.size() / 2;
                const CP::DispatchDesc dropped = std::move(run.descs[middle]);
                const u64 dropped_site = run.sites[middle];
                run.descs.erase(run.descs.begin() + static_cast<std::ptrdiff_t>(middle));
                run.sites.erase(run.sites.begin() + static_cast<std::ptrdiff_t>(middle));
                ok = C8SkReplay(run, emitted);
                run.descs.insert(run.descs.begin() + static_cast<std::ptrdiff_t>(middle), dropped);
                run.sites.insert(run.sites.begin() + static_cast<std::ptrdiff_t>(middle), dropped_site);
            } else {
                ok = C8SkReplay(run, emitted);
            }
            if (flip != nullptr) {
                (*flip)[0] ^= 0x01;
            }
            if (!ok) {
                z.oc_aborted.fetch_add(1, std::memory_order_relaxed);
                O::Abort(oc, emitted == 0 ? "native_refused_at_dispatch" : "native_failed");
            } else {
                z.oc_native_passes.fetch_add(1, std::memory_order_relaxed);
                O::Finish(oc);
            }
        }
    }
    z.ref_issued.fetch_add(run.issued, std::memory_order_relaxed);
    z.ref_captured.fetch_add(run.captured, std::memory_order_relaxed);
    CC::Count(f.pass, CC::Counter::DrawsReference, run.issued);
    if (run.captured != ref.draws.size() || run.issued != run.descs.size()) {
        run.unresolved = true; // (records the hook did not see issued, or a dispatch it did not see: not expected)
    }
    run.ref_out.unresolved = run.unresolved;
    run.cand_out.unresolved = run.unresolved;
    const bool described_all = run.described_all;
    const u32 issued = run.issued;
    CC::Submit(CC::Side::Reference, std::move(run.ref_out));
    CC::Submit(CC::Side::Candidate, std::move(run.cand_out));
    if (described_all) {
        CC::Count(f.pass, CC::Counter::ViewsEligible);
        CC::Count(f.pass, CC::Counter::DrawsNative, issued);
        CC::NoteCoverage(f.pass, 0, issued, true, issued);
    } else {
        CC::Fallback(f.pass, "vkb_describe_refused"); // (the reference ran: it was the fallback)
        CC::NoteCoverage(f.pass, 0, issued, false, 0);
    }
}

nlohmann::json C8AsyncReport(C8SkState& z) {
    const auto v = [](const std::atomic<u64>& a) { return a.load(std::memory_order_relaxed); };
    nlohmann::json offsets = nlohmann::json::object(), queues = nlohmann::json::object(), refusals = nlohmann::json::object();
    {
        std::scoped_lock lock{z.mutex};
        for (const auto& [at, n] : z.diff_offsets) {
            offsets[fmt::format("{:#x}", at)] = n;
        }
        for (const auto& [q, n] : z.queues) {
            queues[std::to_string(q)] = n;
        }
        for (const auto& [why, n] : z.refusals) {
            refusals[why] = n;
        }
    }
    return {{"disabled_by_submit_failure", z.disabled.load(std::memory_order_relaxed)},
            {"passes", v(z.passes)},
            {"device_context_passes", v(z.not_async)},
            {"queues", queues},
            {"pilot", {{"passes_native", v(z.native_passes)}, {"dispatches_native", v(z.native_dispatches)}, {"dispatches_not_recording", v(z.idle_dispatches)},
                       {"submit_failed", v(z.submit_failed)}, {"refused_at_first_dispatch", v(z.refused_at_first)}, {"first_refusals", refusals},
                       {"legacy_tail_passes", v(z.tail_passes)}, {"legacy_tail_dispatches", v(z.tail_dispatches)}}},
            {"descriptions", {{"owned_blocks", v(z.owned_blocks)}, {"engine_blocks", v(z.engine_blocks)}, {"short_updates", v(z.short_updates)},
                              {"inherited_counts", v(z.inherited_counts)}, {"staging_dwords", v(z.staging_dwords)}}},
            {"adapters", {{"table_words", v(z.adapter_puts)}, {"update_subresource", v(z.adapter_updates)}, {"context_wait", v(z.adapter_waits)},
                          {"pm4_packet", v(z.adapter_pm4)}, {"readback", v(z.adapter_readbacks)}}},
            {"verify", {{"reference_dispatches_issued", v(z.ref_issued)}, {"reference_dispatches_captured", v(z.ref_captured)}, {"described", v(z.described)},
                        {"describe_refused", v(z.describe_refused)}, {"variant_missing", v(z.variant_missing)}, {"unresolved", v(z.unresolved)},
                        {"boundary_dispatches", v(z.boundary_dispatches)}, {"boundary_differs", v(z.boundary_differs)},
                        {"object_words_differ", v(z.object_words_differ)}, {"boundary_diff_offsets", offsets}}},
            {"outcheck", {{"seen", v(z.oc_seen)}, {"sampled", v(z.oc_sampled)}, {"native_passes", v(z.oc_native_passes)}, {"aa_passes", v(z.oc_aa_passes)},
                          {"aborted", v(z.oc_aborted)}, {"gds_targets", v(z.oc_gds_targets)}, {"begun", v(z.oc_begun)}, {"controls", v(z.oc_controls)},
                          {"targets_per_check_mean", v(z.oc_begun) != 0 ? static_cast<double>(v(z.oc_targets)) / static_cast<double>(v(z.oc_begun)) : 0.0},
                          {"targets_per_check_max", v(z.oc_targets_max)},
                          {"target_bytes_per_check_mean", v(z.oc_begun) != 0 ? static_cast<double>(v(z.oc_target_bytes)) / static_cast<double>(v(z.oc_begun)) : 0.0},
                          {"target_bytes_per_check_max", v(z.oc_target_bytes_max)}, {"not_begun", v(z.oc_not_begun)},
                          {"aa_final_native", v(z.oc_aa_final_native)}, {"aa_final_failed", v(z.oc_aa_final_failed)},
                          {"multiset_targets", v(z.oc_multiset_targets)}, {"dry_run_faulted", v(z.dry_faulted)}, {"targets_changed", v(z.targets_changed)}}}};
}
/// The skinning pass under the family (plan.Ok())
void C8Skin(Target& live, const SkinPlan& plan) {
    static const C8AsyncFamily family{.pass = Core::C8::Pass::Skin, .state = &C8Sk(), .label_of = nullptr, .multiset = &C8SkMultiset, .view = C8SkView,
                                      .view_aa = C8SkViewAA};
    C8AsyncPass(family, live, plan.async, plan.ctx, [&](Target& t, C8SkRun* c8) { GenerateSkin(t, plan, c8); });
}
#include "native/frame_passes/skin_live.inc"
nlohmann::json C8SkinReport() {
    return C8AsyncReport(C8Sk());
}

// The wet family (TLG_C8_PASSES=wet): GenerateWet's pass on the async context (B5). Three dispatch sites (elapse, intersect, force: outcheck labels 1, 2, 3
// << 4 | UAV slot; TLG_C8_WET_MULTISET by that label). The PM4 packets (+ 0xb8: at the start, after the system lock; at the end, after the last wait) and the
// readbacks (CopyResource into the staging resource, Map, memcpy to the CPU's destination, Unmap; after the force phase's wait when the CPU asked for one)
// stay the engine's calls of the live run in their place, so their order against the native dispatches is the captured one: the native dispatch jobs are made
// in the same queue scope (the context's game queue, issue 74) where the legacy ones were, before the readback's copy. The dry run reads the job lists
// without the engine's locks (as the generator's own verify did): a live run that binds a UAV the dry run did not plan aborts its check (targets_changed).
constexpr u64 C8WtView = 0x5e00, C8WtViewAA = 0x5eaa; // outcheck Meta.view keys
C8SkState& C8Wt() {
    static C8SkState state;
    return state;
}
const std::vector<C8IcMs>& C8WtMultiset() {
    static const std::vector<C8IcMs> list = C8ParseMultiset(std::getenv("TLG_C8_WET_MULTISET"));
    return list;
}
u32 C8WtLabel(u64 site) {
    return site == WetSiteElapse ? 1u : site == WetSiteIntersect ? 2u : site == WetSiteForce ? 3u : 0u;
}
/// The wet pass under the family (plan.Ok())
void C8Wet(Target& live, const WetPlan& plan) {
    static const C8AsyncFamily family{.pass = Core::C8::Pass::Wet, .state = &C8Wt(), .label_of = &C8WtLabel, .multiset = &C8WtMultiset, .view = C8WtView,
                                      .view_aa = C8WtViewAA};
    C8AsyncPass(family, live, plan.async, plan.ctx, [&](Target& t, C8SkRun* c8) { GenerateWet(t, plan, c8); });
}
nlohmann::json C8WetReport() {
    return C8AsyncReport(C8Wt());
}

struct IConfig {
    bool on{false};
};
const IConfig& ICfg() {
    static const IConfig config = [] {
        IConfig c;
        const char* e = std::getenv("TLG_INST_GEN");
        c.on = e != nullptr ? *e != '0' : (GeneratorsDefaultOn() || OwnPassLoopsOn()); // A5: on under TLG_VKB again (was off since note 57); TLG_INST_GEN=0 turns it off
        return c;
    }();
    return config;
}

struct IStats {
    ViewStats v;
    u64 eligible{0};
    u64 loops_without_work{0};
};
IStats& IS() {
    static IStats stats;
    return stats;
}




} // namespace

// C8j: the Post family's entries for the port's post effects (native_zpass_gen.h)
bool C8PostBegin(u32 effect) {
    return C8PostBeginImpl(effect);
}
void C8PostDraw(u64 ctx, u32 count, u32 first, u64 site_ghidra, u64 draw_function) {
    C8PostDrawImpl(ctx, count, first, site_ghidra, draw_function);
}
void C8PostEnd() {
    C8PostEndImpl();
}
void C8PostAdapter(u32 kind, u64 n) {
    C8PostAdapterImpl(kind, n);
}
void C8ItemVerifyAutoDraw(u32 effect, const u8* at_draw, u32 count, u64 site_ghidra, void (*engine)(void*), void* arg) {
    C8ItemVerifyAutoDrawImpl(effect, at_draw, count, site_ghidra, engine, arg);
}
void C8ItemVerifyDraws(u32 effect, const Core::C8::PassRecord& ref, const C8ItemDraw* draws, u32 draw_count, const u32 (*words)[3], u32 word_count) {
    C8ItemVerifyDrawsImpl(effect, ref, draws, draw_count, words, word_count);
}
bool C8ItemVerifyRecordsOn() {
    return C8ItemVerifyRecordsOnImpl();
}

bool Enabled() {
    return Cfg().on;
}



// note 107 census (debug, TLG_VKB_ZPASS_CENSUS=1, from the Z pass hook): the generator's scan, read only and guarded, on the pass about to run (nothing is generated; the engine's loop
// draws). Counts, per view type and pass kind, the primitives of each batch shape (plain, instance group, vertex modifier entry, visibility cache), the pass-level reasons the
// generator gives up for, and the draws and time of the engine's loop that follows (the caller passes them). What a direct path for one ordinary batch shape could take.
namespace {
struct ZCensusRow {
    u64 passes{}, ns{}, draws{}, steps_plain{}, steps_group{}, steps_modifier{}, steps_visibility{}, batches{}, group_batches{}, only_580{};
    std::map<std::string, u64> reasons;
};
std::mutex zc_mutex;
std::map<u64, ZCensusRow> zc_rows; // (view type << 32) | pass kind
std::atomic<u64> zc_calls{0};
const std::unordered_map<u64, TableEntry> zc_empty_table;
} // namespace

bool ZPassCensusOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_ZPASS_CENSUS"); return e != nullptr && e[0] == '1'; }();
    return on;
}

void ZPassCensus(u64 render_device, u64 desc, const std::function<std::pair<u64, u64>()>& run) {
    Plan plan;
    ScanArgs args{&plan, render_device, desc, &zc_empty_table};
    const bool scanned = NativeDraw::GuardedCall([](void* p) { ScanImpl(*static_cast<ScanArgs*>(p)); }, &args); // before the loop: what it is about to draw
    const auto [draws, ns] = run();
    std::scoped_lock lock{zc_mutex};
    ZCensusRow& row = zc_rows[(u64{plan.view_type} << 32) | plan.kind];
    ++row.passes;
    row.ns += ns;
    row.draws += draws;
    if (!scanned) {
        ++row.reasons["scan faulted"];
    }
    for (const char* r : plan.reasons) {
        const std::string reason{r};
        if (reason.find("variant") == std::string::npos) { // (the census has no learned variants: every step says so)
            ++row.reasons[reason];
        }
    }
    row.batches += plan.batches.size();
    for (const BatchLevel& level : plan.batches) {
        row.group_batches += level.group ? 1 : 0;
        row.only_580 += level.only_580 ? 1 : 0;
        u64& bucket = level.group ? row.steps_group : level.special != 0 ? row.steps_modifier : level.visibility ? row.steps_visibility : row.steps_plain;
        bucket += level.step_count;
    }
    if ((zc_calls.fetch_add(1, std::memory_order_relaxed) & 63) == 0) {
        nlohmann::json out = nlohmann::json::object();
        for (const auto& [key, r] : zc_rows) {
            nlohmann::json j = {{"passes", r.passes}, {"ms", static_cast<double>(r.ns) / 1e6}, {"engine_draws", r.draws}, {"batches", r.batches}, {"group_batches", r.group_batches},
                                {"only_580_batches", r.only_580}, {"steps_plain", r.steps_plain}, {"steps_instance_group", r.steps_group}, {"steps_vertex_modifier", r.steps_modifier},
                                {"steps_visibility", r.steps_visibility}, {"pass_reasons", r.reasons}};
            out[fmt::format("view{}_kind{}", key >> 32, key & 0xffffffffull)] = std::move(j);
        }
        DebugServer::Publish("zpass_census", std::move(out));
    }
}


// ------------------------------------------------------------------------------------------------------------------------------- R7 research census
// Scene on the GPU R7 census (debug, TLG_VKB_R7_CENSUS=1, shadow cascades = Z pass views 1, 2): before the engine's loop runs, the generator's scan predicts each draw
// (in order: the batch's vertex view = ctx + 0x580, its table = ctx + 0x6c0 + 8 j, the per-object constant buffer = ctx + 0x288, the index view = ctx + 0x58, the material's
// constant slot = ctx + 0x290, count / first index); each draw the engine then makes is compared field by field. And: does one (engine variant, raster flag, view) always come
// to the same pipeline variant and fixed state of ours? What a submitter that writes rows from the scan's data, without the engine's context, relies on.
namespace {
struct Prediction {
    u64 record{}, material{}, srv0{}, cb1{}, index_view{}, cb2{};
    u32 count{}, first{}, view{}, ntable{};
    bool group{};
    std::array<std::pair<u32, u64>, 16> table{};
};
thread_local std::vector<Prediction> t_pred;
thread_local size_t t_pred_at = 0;
thread_local bool t_pred_on = false;
struct R7Stats {
    std::atomic<u64> passes{0}, scan_faults{0}, predicted{0}, drawn{0}, extra{0}, missing{0}, kind_diff{0}, srv0_diff{0}, table_diff{0}, cb1_diff{0}, index_diff{0}, cb2_diff{0},
        args_diff{0}, all_equal{0}, map_keys{0}, map_ambiguous{0}, map_checked{0}, map_variant_diff{0}, map_fixed_diff{0}, cb2_same_at_draw{0}, record_key_ambiguous{0}, record_keys{0};
};
R7Stats r7;
std::mutex r7_map_mutex;
std::unordered_map<u64, std::pair<const void*, const void*>> r7_map; // (engine variant, raster flag, view) -> (our variant, our fixed state)
u64 MaterialSlot(u64 material) {
    const u64 object = R<u64>(material + 0x38);
    const u64 index = (R<u64>(object + 0x440) & 0xffffffffull) * 0xb0;
    return R<u64>(object + 0xc0 + index);
}
} // namespace

u32 R7FixedBytes = 0; // the size of our fixed state (set by the backend)
void R7SetFixedBytes(u32 bytes) {
    R7FixedBytes = bytes;
}
bool R7CensusOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_R7_CENSUS"); return e != nullptr && e[0] == '1'; }();
    return on;
}

void R7Predict(u64 render_device, u64 desc) {
    t_pred.clear();
    t_pred_at = 0;
    t_pred_on = false;
    Plan plan;
    ScanArgs args{&plan, render_device, desc, &zc_empty_table};
    r7.passes.fetch_add(1, std::memory_order_relaxed);
    if (!NativeDraw::GuardedCall([](void* p) { ScanImpl(*static_cast<ScanArgs*>(p)); }, &args)) {
        r7.scan_faults.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    struct BuildArgs {
        Plan* plan;
    } build{&plan};
    const bool ok = NativeDraw::GuardedCall([](void* p) {
        Plan& pl = *static_cast<BuildArgs*>(p)->plan;
        for (const BatchLevel& level : pl.batches) {
            if (level.only_580) {
                continue;
            }
            for (u32 s = level.first_step; s < level.first_step + level.step_count; ++s) {
                const Step& step = pl.steps[s];
                if (level.visibility) {
                    if (const u64 node = VisibilityNode(pl.visibility_owner, step.record); node != 0 && R<s32>(node + 8) == 2) {
                        continue; // culled: the loop sets the state and draws nothing
                    }
                }
                Prediction pr;
                pr.record = step.record;
                pr.material = step.material;
                pr.srv0 = level.value_580;
                pr.cb1 = level.pass_object_288;
                pr.index_view = level.view_58;
                pr.cb2 = MaterialSlot(step.material);
                pr.count = static_cast<u32>(R<s32>(step.record + 0x14) * 3);
                pr.first = R<u32>(step.record + 0x10);
                pr.view = pl.view_type;
                pr.group = level.group;
                pr.ntable = level.table_count;
                for (u32 i = 0; i < level.table_count; ++i) {
                    pr.table[i] = level.table[i];
                }
                t_pred.push_back(pr);
            }
        }
    }, &build);
    if (!ok) {
        r7.scan_faults.fetch_add(1, std::memory_order_relaxed);
        t_pred.clear();
        return;
    }
    r7.predicted.fetch_add(t_pred.size(), std::memory_order_relaxed);
    t_pred_on = true;
}

void R7Check(u64 ctx, u32 kind, u64 a1, u64 a2, const void* our_variant, const void* our_fixed) {
    if (!t_pred_on) {
        return;
    }
    r7.drawn.fetch_add(1, std::memory_order_relaxed);
    if (t_pred_at >= t_pred.size()) {
        r7.extra.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const Prediction& p = t_pred[t_pred_at++];
    bool all = true;
    const auto diff = [&](bool d, std::atomic<u64>& counter) {
        if (d) {
            counter.fetch_add(1, std::memory_order_relaxed);
            all = false;
        }
    };
    diff(kind != (p.group ? 1u : 0u) && kind != (p.group ? 2u : 0u), r7.kind_diff);
    diff(R<u64>(ctx + 0x580) != p.srv0, r7.srv0_diff);
    bool table_same = true;
    for (u32 i = 0; i < p.ntable; ++i) {
        table_same = table_same && R<u64>(ctx + 0x6c0 + p.table[i].first * 8) == p.table[i].second;
    }
    diff(!table_same, r7.table_diff);
    diff(R<u64>(ctx + 0x288) != p.cb1, r7.cb1_diff);
    diff(R<u64>(ctx + 0x58) != p.index_view, r7.index_diff);
    diff(R<u64>(ctx + 0x290) != p.cb2, r7.cb2_diff);
    if (R<u64>(ctx + 0x290) != p.cb2 && R<u64>(ctx + 0x290) == MaterialSlot(p.material)) {
        r7.cb2_same_at_draw.fetch_add(1, std::memory_order_relaxed); // the material's slot word changed between the scan and the draw (read at draw time it is the same)
    }
    if (R<u64>(ctx + 0x290) != p.cb2 && R<u64>(ctx + 0x290) != MaterialSlot(p.material)) {
        static std::atomic<u32> shown{0};
        if (shown.fetch_add(1, std::memory_order_relaxed) < 8) {
            const u64 object = R<u64>(p.material + 0x38);
            LOG_WARNING(Render_Vulkan, "R7 census cb2: material {:#x} kind {:#x} flags d4 {:#x} d5 {:#x} object {:#x} index word {:#x}: predicted {:#x}, ctx 0x290 {:#x} 0x298 {:#x} 0x310 {:#x}",
                        p.material, R<u64>(p.material + 0x18), R<u32>(p.material + 0xd4), R<u8>(p.material + 0xd5), object, R<u64>(object + 0x440), p.cb2,
                        R<u64>(ctx + 0x290), R<u64>(ctx + 0x298), R<u64>(ctx + 0x310));
        }
    }
    if (!p.group) {
        diff(static_cast<u32>(a1) != p.count || static_cast<u32>(a2) != p.first, r7.args_diff);
    }
    if (all) {
        r7.all_equal.fetch_add(1, std::memory_order_relaxed);
    }
    // the pipeline map
    const u64 data = R<u64>(p.record + 0x28);
    const u64 engine_variant = data != 0 ? R<u64>(data + 0x48) : 0;
    const bool raster = (R<u32>(p.material + 0xd4) & 0x2e) != 0;
    const u64 key = engine_variant ^ (u64{raster} << 60) ^ (u64{p.view} << 61) ^ (u64{p.group} << 63);
    std::scoped_lock lock{r7_map_mutex};
    {
        static std::unordered_map<u64, std::pair<const void*, const void*>> by_record;
        const u64 rkey = p.record ^ (u64{p.view} << 61) ^ (u64{p.group} << 63) ^ (u64{raster} << 60);
        auto [rit, rfresh] = by_record.try_emplace(rkey, our_variant, our_fixed);
        if (rfresh) {
            r7.record_keys.fetch_add(1, std::memory_order_relaxed);
        } else if (rit->second.first != our_variant || rit->second.second != our_fixed) {
            r7.record_key_ambiguous.fetch_add(1, std::memory_order_relaxed);
            rit->second = {our_variant, our_fixed};
        }
    }
    r7.map_checked.fetch_add(1, std::memory_order_relaxed);
    auto [it, fresh] = r7_map.try_emplace(key, our_variant, our_fixed);
    if (fresh) {
        r7.map_keys.fetch_add(1, std::memory_order_relaxed);
    } else if (it->second.first != our_variant || it->second.second != our_fixed) {
        r7.map_ambiguous.fetch_add(1, std::memory_order_relaxed);
        if (it->second.first != our_variant) {
            r7.map_variant_diff.fetch_add(1, std::memory_order_relaxed);
        }
        if (it->second.second != our_fixed) {
            r7.map_fixed_diff.fetch_add(1, std::memory_order_relaxed);
            static std::atomic<u32> shown{0};
            if (shown.fetch_add(1, std::memory_order_relaxed) < 6) {
                // which bytes of the interned fixed state differ (offset ranges)
                const u8* x = static_cast<const u8*>(it->second.second);
                const u8* y = static_cast<const u8*>(our_fixed);
                std::string where;
                u32 shown_ranges = 0;
                for (u32 i = 0; i < R7FixedBytes && shown_ranges < 12; ++i) {
                    if (x[i] != y[i]) {
                        u32 j = i;
                        while (j + 1 < R7FixedBytes && x[j + 1] != y[j + 1]) {
                            ++j;
                        }
                        where += fmt::format(" +{:#x}..{:#x}", i, j);
                        i = j;
                        ++shown_ranges;
                    }
                }
                LOG_WARNING(Render_Vulkan, "R7 census fixed differs: view {} raster {} group {} engine variant {:#x}: bytes{}", p.view, raster ? 1 : 0, p.group ? 1 : 0, engine_variant, where);
            }
        }
        it->second = {our_variant, our_fixed};
    }
}

void R7Finish() {
    if (t_pred_on && t_pred_at < t_pred.size()) {
        r7.missing.fetch_add(t_pred.size() - t_pred_at, std::memory_order_relaxed);
    }
    t_pred_on = false;
    static std::atomic<u32> n{0};
    if ((n.fetch_add(1, std::memory_order_relaxed) & 15) == 0) {
        DebugServer::Publish("r7_census", {{"passes", r7.passes.load()}, {"scan_faults", r7.scan_faults.load()}, {"predicted", r7.predicted.load()}, {"drawn", r7.drawn.load()},
                                           {"extra_draws", r7.extra.load()}, {"missing_draws", r7.missing.load()}, {"all_fields_equal", r7.all_equal.load()},
                                           {"diff_kind", r7.kind_diff.load()}, {"diff_srv0", r7.srv0_diff.load()}, {"diff_table", r7.table_diff.load()},
                                           {"diff_cb1", r7.cb1_diff.load()}, {"diff_index_view", r7.index_diff.load()}, {"diff_cb2", r7.cb2_diff.load()},
                                           {"diff_args", r7.args_diff.load()}, {"map_keys", r7.map_keys.load()}, {"map_ambiguous", r7.map_ambiguous.load()},
                                           {"map_checked", r7.map_checked.load()}, {"map_variant_diff", r7.map_variant_diff.load()}, {"map_fixed_diff", r7.map_fixed_diff.load()}, {"cb2_same_at_draw", r7.cb2_same_at_draw.load()}, {"record_keys", r7.record_keys.load()}, {"record_key_ambiguous", r7.record_key_ambiguous.load()}});
    }
}

// ------------------------------------------------------------------------------------------------------------------------------- P1: parallel passes
// TLG_VKB_PAR_ZPASS=1 (experiment, branch experimental-native-passes; with TLG_ZPASS_GEN=1 TLG_ZPASS_GEN_VIEWS=1+2): a shadow cascade pass (Z pass, view types 1 and 2) runs on a
// worker thread. The engine's thread only copies the device context (the pass's start state), makes the context's end state (the loop's prologue and epilogue words: what the next
// pass relies on), adds the counters of the worker's earlier passes, takes a block of the frame ring for the worker, puts a placeholder into our stream (Stream::OpenSplice) and
// returns. The worker scans the pass, writes it into its private context copy and draws from it: its jobs fill the placeholder; the resolver waits there, so the GPU order is the
// API order. The per-primitive matrices (FUN_01c92f30) and the instance data (FUN_01ee4e50) go into the worker's own copies of the engine's buffer objects and its ring block
// (the engine's thread keeps renaming the real ones for its own passes). What the scan cannot take yet (a variant not learned, mesh render data or a visibility cache entry not
// made: the engine's loop makes them at first use) is left out of this frame's pass and the next pass of that view runs on the engine's thread (the loop, and the generator learns).
// Another reason the scan declines switches the view back to the engine's thread for good.
namespace {
bool ParOn() { // default on under TLG_VKB since 2026-11-21 (owner play: heaviest and spears saves); TLG_VKB_PAR_ZPASS=0: the engine's loop
    return ParZpassSwitch();
}
std::atomic<u64> c_par_group_publish{0}; // P2: instance group binds made on the engine's thread at hand-overs (renamed into the engine's frame ring)
std::atomic<u64> c_par_group_guest{0};   // C8 guest ring: the same renamed into the port's guest-addressable ring (no engine allocation)
constexpr size_t ParCtxBytes = 0x13100; // the device context's words our draw path reads (the highest: + 0x130e8)
constexpr u32 ParSlots = 8; // (2026-12-02: 4 -> 8, room for the G-buffer chunks next to the cascade passes)
// the render device's words the worker reads (the highest: the visibility lists at + 0x10988, 0x18 each, list index at + 0x10978): copied at the hand-over like the context.
// The worker used to read the live render device after the engine's thread had moved on to its next pass (a cascade drawn with the next pass's setup: the sun's shadow
// map wrong for a frame or two, owner play 2026-11-21)
constexpr size_t ParRdBytes = 0x11000;
constexpr u32 ParRdMaxList = static_cast<u32>((ParRdBytes - 0x10988) / 0x18) - 1;
constexpr u64 ParArenaMin = 64 << 10, ParArenaMax = 2 << 20;
// milestone 3: the slot-0 atlas clear handed from A4h to the slot task (see SpotClearNow / ParKick)
struct SpotPendingClear {
    bool pending{false};
    u64 view_id{};
    float depth{1.0f};
};
thread_local SpotPendingClear t_spot_clear;
struct OwnClearStats {
    std::atomic<u64> armed{0}, handed_to_task{0}, render_thread{0}, render_thread_refused{0}, lost{0}, worker{0}, worker_refused{0};
    std::mutex m;
    std::map<u64, bool> checked; ///< r3m3: slot-outcheck instance (plan seq) -> whether the slot task made the clear (else the original engine clear)
};
OwnClearStats& OCS() {
    static OwnClearStats s;
    return s;
}
struct ParTask {
    u64 rd{}, desc{};
    // milestone 3 (TLG_C8_VIEW_OWN_CLEAR=1): the slot's atlas clear, handed over by A4h with the task: the worker makes it first, for whichever path then
    // draws the slot (native unit, legacy fallback, verify / outcheck reference)
    bool own_clear{false};
    u64 own_clear_view{};
    float own_clear_depth{1.0f};
    u32 kind{0}; // 0 a shadow cascade (Z pass), 1 a G-buffer pass
    u64 mode{}, list{}, args{}, flags{}, query_mode{};
    u32 view{}, slot{};
    std::shared_ptr<std::unordered_map<u64, std::pair<u64, u64>>> moved; // P2 census (TLG_VKB_PAR_MOVED=1)
    u64 v_b60{0}; // P2: the G-buffer pass's texture at ctx + 0xb60, looked up on the engine's thread (RenderDev_GetGpuTexture refreshes this texture at each lookup)
    Core::Vkb::Stream::Splice* splice{};
    u8* arena{};
    u64 arena_size{};
    u64 arena_lazy{0}; ///< C8 owned arena (TLG_C8_OWNED_ARENA=1): a pilot instance's arena bytes, allocated on the worker only if its legacy run is needed
    u64 xtick_gen{0};
    u32 twin_image{~0u}; ///< decoupling stage 2 census: the image that handed this pass over (the worker may still run when the next image starts)
    Core::Vkb::Aa::FrameState aa{}; ///< the frame's AA jitter state at the hand-over: the render thread moves on to the next frame's while the worker draws
    // C8c (spot): decided at ParKick on the render thread, never on the worker (a /test_delay c8 toggle mid-task cannot split a pass between paths)
    u8 c8_mode{0};                  ///< 0 off (not selected, or fallen back at the kick), 1 verify, 2 pilot, 3 outcheck
    u8 c8_kind{0};                  ///< the coverage slot (C8SpotKind)
    Core::C8::PassIdentity c8_id{}; ///< the instance's identity (pass Spot, frame = the family's sequence, view = atlas slot; C8d G-buffer: pass_index = chunk)
    bool c8_oc{false};              ///< C8d: the chunk of the G-buffer instance outcheck samples (at most one per pass, chosen at ParKickG)
    u8 c8_chunks{1};                ///< C8d: the chunks of its pass (outcheck diagnostics)
    // C8 rev3 (S1 spot view, TLG_C8_SPOT_VIEW=1; native plan/c8/c8t-spot-publication.md): decided and published at ParKick, never on the worker.
    // view_mode 0: not this path (the existing ones); 1 verify (legacy draws, the plan is described and compared raw); 2 pilot (the graph records the plan);
    // 3 outcheck (verify plus the slot saved, legacy, R, restored, the plan drawn, N)
    u8 view_mode{0};
    std::shared_ptr<const Core::C8::View::SpotViewInput> view_input;
    std::shared_ptr<Core::C8::View::ViewPlan> view_plan;  ///< verify / outcheck (the pilot's draws belong to the graph unit)
    Core::C8::Graph::Ticket view_ticket{};                ///< pilot
    std::shared_ptr<std::vector<u8>> view_culled;         ///< per scanned step, the visibility answer read at publication (the reference run uses it: H7)
    Core::Vkb::Graphics::ObjectRef view_swap_dsv{};       ///< outcheck swap-slot control: the other slot's depth view
    u64 view_plan_hash{0};                                ///< PlanHash at the build (the delayed-worker test compares it at the record)
    u64 view_kick_present{0};                             ///< the present count at the kick
    bool view_delay{false};                               ///< this unit's input is rebuilt later by the delayed builder (TLG_C8_VIEW_DELAY_FLIPS, sampled at the kick)
    u64 view_epoch_at_kick{0};                            ///< the material epoch at the kick (the delayed builder measures the producer's advance)
    u32 target_worker{~0u};                               ///< the par worker the C8 graph chose for it (~0: any worker takes it)
    u64 view_published_ns{0};                             ///< (r3p9) when its input was published (the graph's trace; Declare runs on the worker now)
    u64 ao_edge{0};                                       ///< (r3p14) slot 0's AO edge ticket (AoEdgeKick): done when the worker closed the splice
    // C8v (native plan/c8/c8v-verify.md): the downstream / final-image verification's decisions for this unit's outcheck, made at its Begin on the worker
    Core::C8::Verify::SpotControl view_oc_vctl{Core::C8::Verify::SpotControl::None};
    bool view_oc_keep_legacy{false};
    bool view_oc_verify_frame{false}; ///< the check was forced by a C8v downstream / final-image frame (Meta.view carries 0x40000 then)
    Core::C8::Verify::SpotDecision view_verify{}; ///< C8v (revision after sv4ds): decided at the kick (want, control, keep_legacy, the snapshot reservation)
    bool own_taken{false};  ///< exp-shadow-scene: the game has not prepared the view: nothing of it is copied, only ours can draw it
    std::shared_ptr<Core::LightingOwn::Producers> lighting_frame;
    u32 own_light{};                   ///< exp-shadow-scene: which of the scene's light views (own_shadow)
    Core::ShadowOwn::PassIn own_in{}; ///< what ours takes from the pass then
    u64 own_seq{0};         ///< its number in check mode (the downstream check joins on it)
    bool own_shadow{false}; ///< exp-shadow-scene S7 (TLG_SHADOW_OWN): the shadow scene draws this pass; with view_verify.want the game's pass first (check mode)
    u8 view_oc_kind{0};                                                    ///< (r3p8) the slot outcheck's control kind (SpotOcKind), decided at its Begin
    s32 view_oc_removed{-1};                                               ///< (r3p8) RemoveCaster: the planned draw left out
    std::shared_ptr<std::vector<Core::Vkb::Graphics::DrawDesc>> view_oc_draws; ///< (r3p8) ViewMatrix / MaterialN1: the changed copy of the plan's draws
    std::shared_ptr<Core::C8::View::ViewPlan> view_late_plan;             ///< (r3p8, H2) a sampled pilot unit's plan, kept for the late shadow recording
};
struct ParState {
    std::mutex m;
    std::condition_variable cv;
    std::deque<ParTask> tasks;
    std::array<std::vector<u8>, ParSlots> snapshots;
    std::array<std::vector<u8>, ParSlots> rd_snapshots; ///< the render device at the hand-over (ParRdBytes)
    std::array<std::array<u8, 0x200>, ParSlots> rs_objects{}; ///< the resource set's buffer object at the hand-over
    std::array<u32, ParSlots> rs_stage_bytes{};
    // the pass's draw list as the hand-over left it: the engine may rebuild or reuse the list once its loop has returned (a cascade scanned late missed 34 or 58 casters:
    // the sun's shadow map wrong for two frames, owner play 2026-11-21). desc (0x40 bytes) -> list header (0x20) -> the batch pointer array, copied; the batches are the
    // engine's objects (read in place)
    struct ListCopy {
        std::array<u8, 0x40> desc{};
        std::array<u8, 0x20> list{};
        std::vector<u64> batches;
        u64 live_list{}; ///< the engine's list (census: changed by the time the worker reads it?)
    };
    std::array<ListCopy, ParSlots> lists;
    // the constant buffers bound in the context at the hand-over, frozen: the draw path reads a constant buffer's data address from its engine object (+ 0x60) at the draw,
    // and the engine's thread renames the same object for its next pass (both sun cascades drawn with one cascade's view constants, owner play 2026-11-21, spears).
    // Per slot: up to ParCbClones copies of engine buffer objects in the game heap (the backend tells engine objects by address)
    static constexpr u32 ParCbClones = 80;
    std::array<u8*, ParSlots> cb_clones{};
    std::atomic<u64> cbs_frozen{0};
    std::atomic<u64> list_changed{0}, list_checked{0};
    std::array<std::atomic<bool>, ParSlots> busy{};
    std::array<std::atomic<bool>, 16> serial_next{}, view_off{};
    // issue 130 (floors): a G-buffer frame has several passes, all on view 15, so one per-view "run the engine's loop next" flag was taken by whichever pass came next
    // and the pass that needed the loop (to create its variants / render data) never got it: its pieces stayed out for good (s17_SentinelTower roof floors). The request
    // is kept per pass (the engine's list header) instead; g_held counts passes the engine's thread kept (pieces to learn found before the hand-over)
    std::mutex g_serial_mutex;
    std::vector<u64> g_serial;
    std::atomic<u64> g_held{0}, g_learn_asked{0};
    std::array<std::atomic<u64>, 16> need{};
    std::atomic<s64> pend_draws{0}, pend_triangles{0};
    std::atomic<u64> calls{0}, passes{0}, no_slot{0}, copy_faults{0}, scan_faults{0}, worker_faults{0}, learn_frames{0}, views_off{0};
    std::atomic<u64> steps{0}, drawn{0}, refused{0}, unlearned{0}, rs_fail{0}, group_fail{0}, arena_short{0}, worker_ns{0};
    std::atomic<u64> moved_checked{0}, moved_cb{0}, moved_vb{0};
    std::mutex reasons_mutex;
    std::map<std::string, u64> reasons;
    struct WorkerMem {
        std::vector<u8> rs_clone = std::vector<u8>(0x200), group_clone = std::vector<u8>(0x200), rs_stage = std::vector<u8>(4096);
        // the copies of engine buffer objects live in the game's heap: our backend tells engine objects from anything else by address (IsHeapPointer; ObjectClass of
        // anything else is "not an engine object", which picks another pipeline and leaves the slot unbound)
        u8* rs_object{nullptr};
        u8* group_object{nullptr};
    };
    std::array<WorkerMem, 4> mem; // per worker thread
    bool started{false};
};
ParState& PS() {
    static ParState state;
    return state;
}
bool ParGOn() { // P2: the G-buffer passes on the workers too; default under TLG_VKB again since 2026-11-27, TLG_VKB_PAR_GBUFFER=0: off
    return ParGbufferSwitch();
}
constexpr u32 ParGView = 15; // the G-buffer's entry in the per-view switches
bool Learnable(const char* reason) {
    // 2026-12-02: "material without a render object" too (a material still loading: seen once in a heavy-scene session, it turned the G-buffer workers off for
    // the rest of the session, look-up view 119 -> 86-96 fps); the pass goes to the engine's loop once and back to the workers after
    for (const char* prefix : {"mesh render data not created yet", "variant key not learned yet", "visibility cache entry missing", "second render data not created yet",
                               "primitive without a cached variant", "material without a render object"}) {
        if (std::strncmp(reason, prefix, std::strlen(prefix)) == 0) {
            return true;
        }
    }
    return false;
}
u32 ParWorkers() { // TLG_VKB_PAR_WORKERS (1 to 4, default 2 since 2026-11-21: shadows alone gained nothing from 2, 121.0 vs 124.3; with the G-buffer passes 2 is the played set)
    static const u32 n = [] { const char* e = std::getenv("TLG_VKB_PAR_WORKERS"); return e != nullptr ? std::clamp<u32>(static_cast<u32>(std::atoi(e)), 1, 4) : 2u; }();
    return n;
}
/// C8 owned arena (TLG_C8_OWNED_ARENA=1, default off): a native (pilot) spot or G-buffer instance takes no worker arena from the engine's frame ring at the
/// hand-over: its constants are owned bytes (CB 12, the group's data: the description's ConstRanges, written once into the port's host ring by OwnedSlice /
/// RowSlice with their D24 pins) and nothing of the native run writes the arena. A pilot that refuses before its first draw runs the legacy pass, which needs
/// the arena: it is taken then, on the worker, from the same allocator (JsDevice_AllocFrameGarlic through its hook, under the frame allocator lock:
/// FrameAllocLocked, the light / slot / skin rings' rule for allocations off the render thread), with the size the hand-over would have taken.
bool C8OwnedArenaOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_C8_OWNED_ARENA"); return e != nullptr && e[0] == '1'; }();
    return on && NativeDraw::FrameAllocIsLocked();
}
std::atomic<u64> c_owned_arena_skipped{0}, c_owned_arena_lazy{0}, c_owned_arena_lazy_failed{0};
/// (worker) the arena of an instance whose hand-over left it out, before its legacy run
void ParArenaLazy(ParTask& task) {
    if (task.arena != nullptr || task.arena_lazy == 0) {
        return;
    }
    const u64 bytes = std::exchange(task.arena_lazy, 0);
    const u64 holder = R<u64>(Global(GlobalDeviceHolder));
    task.arena = reinterpret_cast<u8*>(reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64)>(Global(FunctionAllocFrameGarlic))(R<u64>(holder + 0x10238), bytes, 0x100));
    task.arena_size = task.arena != nullptr ? bytes : 0;
    (task.arena != nullptr ? c_owned_arena_lazy : c_owned_arena_lazy_failed).fetch_add(1, std::memory_order_relaxed);
    Core::C8::NoteAdapter(task.kind == 1 ? Core::C8::Pass::GBuffer : Core::C8::Pass::Spot, Core::C8::AdapterKind::FrameRing); // (a fallback instance's)
}
void ParTarget(Target& t, const ParTask& task, u32 index) {
    ParState& ps = PS();
    t.live = true;
    t.worker = true;
    t.base = ps.snapshots[task.slot].data();
    t.ring = task.arena;
    t.arena_size = task.arena_size;
    t.rs_clone = ps.mem[index].rs_object != nullptr ? ps.mem[index].rs_object : ps.mem[index].rs_clone.data();
    t.group_clone = ps.mem[index].group_object != nullptr ? ps.mem[index].group_object : ps.mem[index].group_clone.data();
    t.rs_stage = ps.mem[index].rs_stage.data();
}
void ParAskLoopFor(u64 list) { // the G-buffer pass with this list runs the engine's loop at its next hand-over
    ParState& ps = PS();
    std::scoped_lock lock{ps.g_serial_mutex};
    if (std::find(ps.g_serial.begin(), ps.g_serial.end(), list) == ps.g_serial.end() && ps.g_serial.size() < 64) {
        ps.g_serial.push_back(list);
    }
    ps.g_learn_asked.fetch_add(1, std::memory_order_relaxed);
}
bool ParTakeLoopFor(u64 list) {
    ParState& ps = PS();
    std::scoped_lock lock{ps.g_serial_mutex};
    if (const auto it = std::find(ps.g_serial.begin(), ps.g_serial.end(), list); it != ps.g_serial.end()) {
        ps.g_serial.erase(it);
        return true;
    }
    return false;
}
void ParReasons(const std::vector<const char*>& reasons, u32 view, u64 g_list = 0) {
    ParState& ps = PS();
    bool learn = false, off = false;
    for (const char* r : reasons) {
        (Learnable(r) ? learn : off) = true;
        std::scoped_lock lock{ps.reasons_mutex};
        ++ps.reasons[r];
    }
    if (off) {
        ps.view_off[view].store(true, std::memory_order_relaxed);
        ps.views_off.fetch_add(1, std::memory_order_relaxed);
    } else if (learn) {
        if (g_list != 0) {
            ParAskLoopFor(g_list);
        } else {
            ps.serial_next[view].store(true, std::memory_order_relaxed);
        }
        ps.learn_frames.fetch_add(1, std::memory_order_relaxed);
    }
}
void ParDone(const Target& t, const ParTask& task, u64 steps) {
    ParState& ps = PS();
    C8S().view_tasks[task.view & 15].fetch_add(1, std::memory_order_relaxed); // C8c stage 0: the spot (and cascade) draws per view
    C8S().view_draws[task.view & 15].fetch_add(static_cast<u64>(t.draws), std::memory_order_relaxed);
    C8S().view_triangles[task.view & 15].fetch_add(static_cast<u64>(t.triangles), std::memory_order_relaxed);
    ps.pend_draws.fetch_add(t.draws, std::memory_order_relaxed);
    ps.pend_triangles.fetch_add(t.triangles, std::memory_order_relaxed);
    ps.need[task.view].store(t.arena_need, std::memory_order_relaxed);
    if (t.arena_need > t.arena_size) {
        ps.arena_short.fetch_add(1, std::memory_order_relaxed);
    }
    ps.steps.fetch_add(steps, std::memory_order_relaxed);
    ps.drawn.fetch_add(static_cast<u64>(t.draws), std::memory_order_relaxed);
    ps.refused.fetch_add(t.refused, std::memory_order_relaxed);
    ps.unlearned.fetch_add(t.unlearned, std::memory_order_relaxed);
    ps.rs_fail.fetch_add(t.rs_fail, std::memory_order_relaxed);
    ps.group_fail.fetch_add(t.group_fail, std::memory_order_relaxed);
}
/// C8c verify, after the legacy run (the reference) on the worker: outcheck's native half, the boundary entries of both sides, the compare (contract section 5.1)
void C8SpotVerifyDone(const ParTask& task, const Plan& plan, C8SpotPass& c8p, const Target& t, const Core::C8::PassRecord& ref, const std::vector<std::pair<u32, u8>>& issued,
                      bool faulted, Core::Vkb::Stream::Outcheck::Check* oc, bool oc_control) {
    namespace CC = Core::C8;
    C8SpotState& c = C8S();
    if (oc != nullptr) {
        if (faulted) {
            Core::Vkb::Stream::Outcheck::Reference(oc);
            Core::Vkb::Stream::Outcheck::Abort(oc, "reference_faulted");
        } else {
            C8SpotOutcheckNative(c8p, oc, oc_control, task.c8_id.frame); // (the depth target keeps the native output; the descriptions are unchanged for the compare)
        }
    }
    if (faulted) {
        c.verify_generate_faults.fetch_add(1, std::memory_order_relaxed);
        CC::Abandon(task.c8_id);
        CC::Fallback(CC::Pass::Spot, "reference_faulted");
        CC::NoteCoverage(CC::Pass::Spot, task.c8_kind, plan.steps.size(), false, 0);
        return;
    }
    u64 captured = 0;
    for (const auto& [step, x] : issued) {
        captured += x;
    }
    c.ref_issued.fetch_add(issued.size(), std::memory_order_relaxed);
    c.ref_captured.fetch_add(captured, std::memory_order_relaxed);
    CC::Count(CC::Pass::Spot, CC::Counter::DrawsReference, issued.size());
    // E1 / E6 from the reference's target; E2 / E3 read back from the engine objects the reference wrote; the candidate's from its description
    const std::array<u32, 4> ref_skips = {t.unlearned, t.refused, t.rs_fail, t.group_fail};
    const std::array<u32, 4> cand_skips = {c8p.unlearned, c8p.refused, c8p.rs_fail, c8p.group_fail};
    std::vector<u8> ref_stamps, cand_stamps(c8p.stamped.size(), 1);
    for (const u64 object : c8p.stamped) {
        ref_stamps.push_back(static_cast<s32>(R<u32>(object + 0x2c) - c8p.stamp) >= 0 ? 1 : 0);
    }
    u64 ref_hash = 0xcbf29ce484222325ull, cand_hash = 0xcbf29ce484222325ull;
    u32 stores = 0;
    for (const auto& [data, variant] : c8p.stores) {
        if (data == 0) {
            continue;
        }
        const std::array<u64, 2> r = {data, R<u64>(data + 0x48)}, k = {data, variant};
        ref_hash = CC::Hash64(r.data(), sizeof(r), ref_hash);
        cand_hash = CC::Hash64(k.data(), sizeof(k), cand_hash);
        ++stores;
    }
    std::vector<CC::SideEffect> ref_effects, cand_effects;
    C8SpotEffects(t.draws, t.triangles, ref_skips, ref_stamps, ref_hash, stores, ref_effects);
    C8SpotEffects(c8p.count, c8p.triangles, cand_skips, cand_stamps, cand_hash, stores, cand_effects);
    // the legacy run left draws out for want of arena (a limit of the legacy path only): not comparable
    const bool arena_short = t.arena_need > t.arena_size;
    if (arena_short) {
        c.verify_arena_short.fetch_add(1, std::memory_order_relaxed);
    }
    C8SpotInterleaveFinish(t_c8_described);
    if (C8SpotCompare(c8p, t_c8_described, ref, issued, task.c8_id, arena_short, std::move(ref_effects), std::move(cand_effects), task.view)) {
        CC::Count(CC::Pass::Spot, CC::Counter::ViewsEligible);
        CC::Count(CC::Pass::Spot, CC::Counter::DrawsNative, c8p.count);
        c.kind_native[task.c8_kind & 15].fetch_add(1, std::memory_order_relaxed);
        CC::NoteCoverage(CC::Pass::Spot, task.c8_kind, plan.steps.size(), true, c8p.count);
    } else {
        CC::Fallback(CC::Pass::Spot, "vkb_describe_refused"); // (the reference ran: it was the fallback)
        CC::NoteCoverage(CC::Pass::Spot, task.c8_kind, plan.steps.size(), false, 0);
    }
}
/// C8d verify, after the legacy GenerateGBuffer (the reference) on the worker: outcheck's native half on the selected chunk, the boundary entries of both sides,
/// the compare. Each chunk is its own instance (identity pass_index = chunk).
void C8GbufVerifyDone(const ParTask& task, const GPlan& plan, C8GbufPass& c8p, const Target& t, const Core::C8::PassRecord& ref, const std::vector<std::pair<u32, u8>>& issued,
                      bool faulted, Core::Vkb::Stream::Outcheck::Check* oc, bool oc_control) {
    namespace CC = Core::C8;
    C8GbufState& c = C8GB();
    if (oc != nullptr) {
        if (faulted) {
            Core::Vkb::Stream::Outcheck::Reference(oc);
            Core::Vkb::Stream::Outcheck::Abort(oc, "reference_faulted");
        } else {
            C8GbufOutcheckNative(c8p, oc, oc_control, task.c8_id.frame); // (the targets keep the native output; the descriptions are unchanged for the compare)
        }
    }
    if (faulted) {
        c.verify_generate_faults.fetch_add(1, std::memory_order_relaxed);
        CC::Abandon(task.c8_id);
        CC::Fallback(CC::Pass::GBuffer, "reference_faulted");
        CC::NoteCoverage(CC::Pass::GBuffer, task.c8_kind, plan.steps.size(), false, 0);
        return;
    }
    u64 captured = 0;
    for (const auto& [step, x] : issued) {
        captured += x;
    }
    c.ref_issued.fetch_add(issued.size(), std::memory_order_relaxed);
    c.ref_captured.fetch_add(captured, std::memory_order_relaxed);
    c.ref_gate_refused.fetch_add(issued.size() - captured, std::memory_order_relaxed); // (TakeDrawWorker refuses only at the fetch gate)
    CC::Count(CC::Pass::GBuffer, CC::Counter::DrawsReference, issued.size());
    // E1 / E6 / E11 from the reference's target; E2 read back from the engine objects the reference stamped; the candidate's from its description
    const std::array<u32, 3> ref_skips = {t.refused, t.rs_fail, t.group_fail};
    const std::array<u32, 3> cand_skips = {c8p.refused, c8p.rs_fail, c8p.group_fail};
    std::vector<u8> ref_stamps, cand_stamps(c8p.stamped.size(), 1);
    for (const u64 object : c8p.stamped) {
        ref_stamps.push_back(static_cast<s32>(R<u32>(object + 0x2c) - c8p.stamp) >= 0 ? 1 : 0);
    }
    std::vector<CC::SideEffect> ref_effects, cand_effects;
    C8GbufEffects(t.draws, t.triangles, ref_skips, ref_stamps, ref_effects);
    C8GbufEffects(c8p.drawn, c8p.drawn_triangles, cand_skips, cand_stamps, cand_effects);
    const bool arena_short = t.arena_need > t.arena_size; // (the legacy run left draws out for want of arena: not comparable)
    if (arena_short) {
        c.verify_arena_short.fetch_add(1, std::memory_order_relaxed);
    }
    C8GbufInterleave(&t_c8_gdescribed, ~0u); // (the candidate's draws after the reference's last: described now)
    if (C8GbufCompare(c8p, t_c8_gdescribed, ref, issued, task.c8_id, arena_short, std::move(ref_effects), std::move(cand_effects))) {
        CC::Count(CC::Pass::GBuffer, CC::Counter::ViewsEligible);
        CC::Count(CC::Pass::GBuffer, CC::Counter::DrawsNative, c8p.count);
        c.kind_native[task.c8_kind & 15].fetch_add(1, std::memory_order_relaxed);
        CC::NoteCoverage(CC::Pass::GBuffer, task.c8_kind, plan.steps.size(), true, c8p.count);
    } else {
        CC::Fallback(CC::Pass::GBuffer, "vkb_describe_refused");
        CC::NoteCoverage(CC::Pass::GBuffer, task.c8_kind, plan.steps.size(), false, 0);
    }
}
u64 ParListFor(u32 slot, bool desc);
/// C8d outcheck A/A control (TLG_C8_OUTCHECK_CONTROL=aa; G-buffer and spot, on the worker, after the reference and its ParDone): R and the saved targets back,
/// then the legacy run of the same chunk / view again as the "native" step, N. `ctx_before`: the context snapshot as it was before the reference (the run
/// changes its copy). The second run continues the task's ring arena after the reference's pieces (the reference's draws still read them on the GPU), uses
/// the same visibility answers, no sink, no statistics. Its draws go into the same splice, after the reference's. It must make the same draws as the
/// reference (count, refusals) and fit the arena, else the check is dropped (aa_run_differs). `run(t2)`: the guarded legacy run; false: it faulted.
template <class Run>
void C8OutcheckAA(Core::Vkb::Stream::Outcheck::Check* oc, const ParTask& task, u32 index, const Target& first, std::vector<u8>& ctx_before, Run&& run) {
    namespace O = Core::Vkb::Stream::Outcheck;
    O::Reference(oc);
    Target t2;
    ParTarget(t2, task, index);
    t2.base = ctx_before.data();
    t2.arena_used = first.arena_used;
    t2.arena_need = first.arena_used;
    t2.use_culled = first.use_culled;
    if (!run(t2)) {
        O::Abort(oc, "aa_fault");
        return;
    }
    if (t2.arena_need > t2.arena_size || t2.draws != first.draws || t2.refused != first.refused) {
        O::Abort(oc, "aa_run_differs");
        return;
    }
    O::Finish(oc);
}
void ParWorkG(ParTask& task, u32 index) {
    ParState& ps = PS();
    if (Core::TestDelay::GSkip()) [[unlikely]] { // bound test: no walk, no jobs (the caller still closes the placeholder and frees the slot)
        return;
    }
    GPlan plan;
    plan.mode = static_cast<u32>(task.mode);
    plan.flags = static_cast<u32>(task.flags);
    plan.query_mode = static_cast<u32>(task.query_mode);
    const u64 rd = reinterpret_cast<u64>(ps.rd_snapshots[task.slot].data()); // the render device as the hand-over left it
    GScanArgs scan_args{&plan, rd, ParListFor(task.slot, false), task.args, true};
    if (!NativeDraw::GuardedCall([](void* p) { ScanGBuffer(*static_cast<GScanArgs*>(p)); }, &scan_args)) {
        plan.scanned = false;
    }
    t_par_lookup_failed = false;
    plan.v_b60 = task.v_b60;
    if (!plan.scanned) {
        ps.scan_faults.fetch_add(1, std::memory_order_relaxed);
        ParAskLoopFor(task.list);
        if (task.c8_mode != 0) {
            Core::C8::Fallback(Core::C8::Pass::GBuffer, "scan_faulted");
            Core::C8::NoteCoverage(Core::C8::Pass::GBuffer, task.c8_kind, 0, false, 0);
        }
        return;
    }
    ParReasons(plan.reasons, ParGView, task.list);
    // C8d (G-buffer): the candidate is built first, from the plan as scanned (GenerateGBuffer draws it even with reasons: the declined pieces are absent on both
    // sides) and the chunk's snapshots; PS SRV 60 is the kick's (task.v_b60, already in plan.v_b60)
    namespace CC = Core::C8;
    C8GbufPass& c8p = t_c8_gbuf;
    const char* c8_why = nullptr;
    bool c8_verify = false;
    const u32 c8_chunk = task.c8_id.pass_index & 3u;
    if (task.c8_mode != 0) {
        const C8GbufInputs in{.ctx = ps.snapshots[task.slot].data(), .rs_object = ps.rs_objects[task.slot].data()};
        if (ParRealBuffers()) {
            c8_why = "par_real_buffers"; // (GenerateGBuffer binds groups through the engine then: not the description's source)
        } else if (!C8BuildGbufGuarded(plan, in, c8p)) {
            c8_why = c8p.reason != nullptr ? c8p.reason : CC::Reason::BuildError;
        }
        if (c8_why == nullptr) {
            C8GbufState& c = C8GB();
            c.chunk_kind0[c8_chunk].fetch_add(c8p.kind0, std::memory_order_relaxed);
            c.chunk_kind2[c8_chunk].fetch_add(c8p.kind2, std::memory_order_relaxed);
            c.chunk_layout[c8_chunk].fetch_add(c8p.with_layout, std::memory_order_relaxed);
            c.chunk_gate[c8_chunk].fetch_add(c8p.gate_refused, std::memory_order_relaxed);
        }
        if (c8_why == nullptr && task.c8_mode == 2) {
            // Pilot: the candidate draws into this chunk's splice; GenerateGBuffer does not run. A refusal before the first draw: the legacy GenerateGBuffer below
            // takes the whole chunk, in the same splice.
            u32 emitted = 0;
            s64 emitted_triangles = 0;
            const C8PilotResult result = C8GbufPilot(c8p, c8_why, emitted, emitted_triangles);
            if (result != C8PilotResult::Refused) {
                C8GbufEnd(c8p, emitted); // E2
                // E1 as the legacy run counts it (its fetch-gate refusals are counted draws); E6 / E11 the statistics; E4 stays as the legacy path learned it
                const u32 gate = result == C8PilotResult::Executed ? c8p.gate_refused : 0;
                const s64 gate_triangles = result == C8PilotResult::Executed ? c8p.drawn_triangles - c8p.triangles : 0;
                ps.pend_draws.fetch_add(emitted + gate, std::memory_order_relaxed);
                ps.pend_triangles.fetch_add(emitted_triangles + gate_triangles, std::memory_order_relaxed);
                ps.steps.fetch_add(plan.steps.size(), std::memory_order_relaxed);
                ps.drawn.fetch_add(emitted + gate, std::memory_order_relaxed);
                ps.refused.fetch_add(c8p.refused, std::memory_order_relaxed);
                ps.rs_fail.fetch_add(c8p.rs_fail, std::memory_order_relaxed);
                ps.group_fail.fetch_add(c8p.group_fail, std::memory_order_relaxed);
                C8S().view_tasks[ParGView & 15].fetch_add(1, std::memory_order_relaxed); // (the stage-0 counters by view, as ParDone)
                C8S().view_draws[ParGView & 15].fetch_add(emitted + gate, std::memory_order_relaxed);
                C8S().view_triangles[ParGView & 15].fetch_add(static_cast<u64>(emitted_triangles + gate_triangles), std::memory_order_relaxed);
                CC::Count(CC::Pass::GBuffer, CC::Counter::ViewsEligible);
                CC::Count(CC::Pass::GBuffer, CC::Counter::DrawsNative, emitted);
                if (result == C8PilotResult::Executed) {
                    CC::Count(CC::Pass::GBuffer, CC::Counter::ViewsExecutedNative);
                    C8GB().kind_native[task.c8_kind & 15].fetch_add(1, std::memory_order_relaxed);
                }
                CC::NoteCoverage(CC::Pass::GBuffer, task.c8_kind, plan.steps.size(), true, emitted);
                return;
            }
            C8GB().refused_pilot.fetch_add(1, std::memory_order_relaxed);
        }
        c8_verify = c8_why == nullptr && task.c8_mode != 2;
        if (!c8_verify) {
            CC::Fallback(CC::Pass::GBuffer, c8_why != nullptr ? c8_why : CC::Reason::BuildError); // (the legacy run below; nothing of the candidate ran)
            CC::NoteCoverage(CC::Pass::GBuffer, task.c8_kind, plan.steps.size(), false, 0);
        }
    }
    // Verify: the legacy run below is the reference (it draws as today), observed through the backend's sink on this thread; outcheck saves the targets first
    CC::PassRecord c8_ref;
    std::vector<std::pair<u32, u8>> c8_issued;
    bool oc_control = false;
    Core::Vkb::Stream::Outcheck::Check* const oc = c8_verify && task.c8_mode == 3 && task.c8_oc ? C8GbufOutcheckBegin(c8p, task.c8_id, task.c8_chunks, oc_control) : nullptr;
    if (c8_verify) {
        c8_ref.id = task.c8_id;
    }
    struct Args {
        Target t;
        const GPlan* plan;
        u64 rd;
        const u8* rs_object;
    } args{};
    ParArenaLazy(task); // (C8 owned arena: a native instance's legacy run)
    ParTarget(args.t, task, index);
    args.t.moved_check = task.moved.get();
    args.plan = &plan;
    args.rd = rd;
    args.rs_object = ps.rs_objects[task.slot].data();
    if (c8_verify) {
        args.t.c8_ref = &c8_ref;
        args.t.c8_issued = &c8_issued;
        C8GbufInterleaveBegin(c8p, t_c8_gdescribed, c8_chunk);
        t_c8_gdescribed.ref = &c8_ref, t_c8_gdescribed.issued = &c8_issued, t_c8_gdescribed.ref_ctx = args.t.base;
        args.t.c8_interleave = &t_c8_gdescribed;
        args.t.c8_interleave_fn = &C8GbufInterleave;
        args.t.c8_pre_draw_fn = &C8GbufPreDraw;
    }
    struct C8Scope { // (outside the guarded call: cleared even when the run faults) the reference sink (verify), the stage-0 census tag (the family selected)
        C8Scope(Core::C8::PassRecord* r, bool census) : sink{r != nullptr}, tag{census} {
            if (sink) {
                Core::Vkb::Graphics::SetReferenceSink(r);
            }
            if (tag) {
                Core::Vkb::Graphics::SetCensusTag(ParGView);
            }
        }
        ~C8Scope() {
            if (sink) {
                Core::Vkb::Graphics::SetReferenceSink(nullptr);
            }
            if (tag) {
                Core::Vkb::Graphics::SetCensusTag(0);
            }
        }
        bool sink, tag;
    };
    const bool c8_census = CC::PassOn(CC::Pass::GBuffer);
    if (c8_census) {
        C8GB().census_tagged_chunks.fetch_add(1, std::memory_order_relaxed);
    }
    bool reference_faulted = false;
    const bool c8_aa = oc != nullptr && C8OC().aa; // (C8d: the A/A control: the snapshot before the reference, for the second legacy run)
    thread_local std::vector<u8> c8_aa_ctx;
    if (c8_aa) {
        c8_aa_ctx.assign(args.t.base, args.t.base + ps.snapshots[task.slot].size());
    }
    {
    const C8Scope c8_scope{c8_verify ? &c8_ref : nullptr, c8_census};
    if (!NativeDraw::GuardedCall(
            [](void* p) {
                auto* a = static_cast<Args*>(p);
                const u64 rs_buffer = R<u64>(a->rd + 0x2910 + 0xef0);
                if (rs_buffer != 0) {
                    std::memcpy(a->t.rs_clone, a->rs_object, 0x200); // (the object as the hand-over left it)
                    const u32 size = std::min<u32>(R<u32>(reinterpret_cast<u64>(a->rs_object) + 0x180), 4096);
                    std::memcpy(a->t.rs_stage, reinterpret_cast<const void*>(a->rd + 0x2910 + 0xe80), size);
                } else {
                    a->t.rs_clone = nullptr;
                }
                GenerateGBuffer(a->t, *a->plan, a->plan->flags);
            },
            &args)) {
        ps.worker_faults.fetch_add(1, std::memory_order_relaxed);
        reference_faulted = true;
    }
    }
    ps.moved_checked.fetch_add(args.t.moved_checked, std::memory_order_relaxed);
    ps.moved_cb.fetch_add(args.t.moved_cb, std::memory_order_relaxed);
    ps.moved_vb.fetch_add(args.t.moved_vb, std::memory_order_relaxed);
    ParDone(args.t, task, plan.steps.size());
    Core::Vkb::Stream::Outcheck::Check* oc_native = oc;
    if (c8_aa && !reference_faulted) {
        oc_native = nullptr;
        C8OutcheckAA(oc, task, index, args.t, c8_aa_ctx, [&](Target& t2) {
            Args a2{};
            a2.t = std::move(t2);
            a2.plan = &plan;
            a2.rd = rd;
            a2.rs_object = ps.rs_objects[task.slot].data();
            const bool ok = NativeDraw::GuardedCall(
                [](void* p) {
                    auto* a = static_cast<Args*>(p);
                    if (R<u64>(a->rd + 0x2910 + 0xef0) != 0) {
                        std::memcpy(a->t.rs_clone, a->rs_object, 0x200);
                        const u32 size = std::min<u32>(R<u32>(reinterpret_cast<u64>(a->rs_object) + 0x180), 4096);
                        std::memcpy(a->t.rs_stage, reinterpret_cast<const void*>(a->rd + 0x2910 + 0xe80), size);
                    } else {
                        a->t.rs_clone = nullptr;
                    }
                    GenerateGBuffer(a->t, *a->plan, a->plan->flags);
                },
                &a2);
            t2 = std::move(a2.t);
            return ok;
        });
    }
    if (c8_verify) {
        C8GbufVerifyDone(task, plan, c8p, args.t, c8_ref, c8_issued, reference_faulted, oc_native, oc_control);
    }
}
// --------------------------------------------------------------------------------------------- C8 rev3, S1: the spot view (atlas slot 0) from published input
// native plan/c8-native-render-frontend.md §1-§2, native plan/c8/c8t-spot-publication.md. TLG_C8_SPOT_VIEW=1 (default off) takes view 1 (atlas slot 0):
//   ParKick (render thread)  the scan runs here (not on the worker), its plan is adapted to ScanBatch / ScanStep, PublishSpot copies every mutable input.
//   worker (first taker)     (r3p9) BuildSpotPlan (pure over the immutable input, inside a NoGuestReadScope) makes the ordered unit; the pilot declares it
//                            to the graph (DeclareView) there, before Ready / Assign / Record (the plan and its accesses still precede any recording).
//   worker (pilot)           Admit, Graph::Ready / Assign / Record (DrawNativeEx through the graph) inside a NoGuestReadScope; the E1-E3 effects once
//                            after commit. FailedClean, not ready, refused: the legacy worker run (once). Partial: never replayed (the graph blocks the path).
//   worker (verify)          the legacy run draws with the reference sink; the plan's draws are described (DescribeNative) and compared RAW (no
//                            AdoptRange, no reread): by record, by semantic draw set; differences classified (material N+1 version apart).
//   worker (outcheck)        the slot's depth view saved, legacy, R and the save restored, the plan's draws, N. Controls (TLG_C8_OUTCHECK_CONTROL): 2 drop
//                            all, swap (the plan drawn into the other slot).
// The mode comes from TLG_C8_MODE when TLG_C8_PASSES selects spot (verify / outcheck / pilot); otherwise pilot. Every other view keeps the existing paths.

struct SpotViewState {
    std::atomic<u64> kicks{0}, cached_or_border{0}, scan_declined{0}, no_frame_data{0}, published{0}, refused_publish{0}, empty{0}, build_failed{0}, builder_guest_reads{0};
    std::array<std::atomic<u64>, static_cast<size_t>(Core::C8::Graph::Refusal::Count)> declare_refused{};
    std::atomic<u64> declared{0}, admit_refused{0}, not_ready{0}, assigned_other{0}, recorder_guest_reads{0}, scopes_with_reads{0};
    std::array<std::atomic<u64>, static_cast<size_t>(Core::C8::Graph::RecordStatus::Count)> record{};
    std::atomic<u64> committed_draws{0}, fallback_legacy{0}, partial_tail_omitted{0};
    // verify / outcheck
    std::atomic<u64> verify_views{0}, verify_equal{0}, verify_mismatched{0}, verify_reference_faulted{0}, verify_describe_refused{0};
    std::atomic<u64> verify_ref_draws{0}, verify_cand_draws{0}, verify_set_equal{0}, verify_set_differs{0}, verify_only_ref{0}, verify_only_cand{0};
    std::atomic<u64> diff_structure{0}, diff_material_n1{0}, diff_material_other{0}, diff_per_object{0}, diff_group{0}, diff_resource_set{0}, diff_inherited{0};
    std::atomic<u64> culled_size_mismatch{0};
    std::atomic<u64> diff_describe_refused{0};
    std::atomic<u64> verify_equal_accepted_deviation{0};
    // (r3p16) material N+1 ranges by publication-boundary class (N1Class), samples; draws classified (b) / (c); the seal check
    std::array<std::atomic<u64>, 8> n1_by_class{};
    std::atomic<u64> n1_samples_a{0}, diff_material_n1_boundary{0}, diff_material_n1_unclear{0};
    std::deque<nlohmann::json> n1_samples;
    std::deque<nlohmann::json> diff_views; ///< (r3p16) the last views with differing draws, per draw (/zpassgen c8.spot_view.verify.diff_views)
    std::atomic<u64> seal_units{0}, seal_blocks{0}, seal_mismatch{0}, seal_late_units{0}, seal_late_mismatch{0}; ///< views whose only differences are the owner-accepted material N+1 version (not mismatched) ///< (r3p10) paired draws whose candidate DescribeNative refused (not ready yet): not a plan difference
    // verify pairing by plan step (the reference's issued steps from Generate's observer): unpaired draws by reason, and the material version census
    std::atomic<u64> paired_draws{0}, pairing_failed{0};
    std::atomic<u64> extra_cand_legacy_draw_refused{0}, extra_cand_legacy_not_issued{0}, extra_cand_visibility_live{0}, extra_ref_plan_missing{0};
    std::atomic<u64> material_draws_checked{0}, material_same{0}, material_ref_newer{0}, material_ref_other{0};
    // delayed-worker test (TLG_C8_VIEW_DELAY_FLIPS)
    std::atomic<u64> delay_units{0}, delay_flips{0}, delay_epochs{0}, delay_timeouts{0}, delay_plan_equal{0}, delay_plan_differs{0}, delay_input_equal{0},
        delay_input_differs{0}, delay_refused_stale{0}, delay_admitted_still_current{0}, delay_units_epoch_advanced{0}, delay_dropped{0};
    // worker choice: assigned at the kick (routed), at the worker (routed again), recorded on the chosen worker
    std::atomic<u64> assigned_at_kick{0}, requeued_to_chosen{0}, recorded_on_chosen{0};
    std::array<std::atomic<u64>, 4> assigned_to{}, recorded_by{}; ///< the spread: units the graph assigned to / committed on each par worker
    std::atomic<u64> oc_seen{0}, oc_sampled{0}, oc_controls{0}, oc_swap{0}, oc_native_draws{0}, oc_finished{0}, oc_aborted{0};
    // (r3p8, review H3) the S1 slot outcheck's controls by kind (SpotOcKind): applied (Meta.control set, the native unit changed) or not applicable (the check
    // then runs as a normal check, counted here with its reason)
    std::array<std::atomic<u64>, 8> oc_kind_applied{}, oc_kind_not_applicable{};
    // (r3p8, review M1 / M6) coverage from what ran, and partial units
    std::atomic<u64> published_nonempty{0}, checked_views{0}, partial_effects_applied{0};
    // (r3p8, review H2) the late shadow recording of kept units: canonical records and staged outcomes N presents after the commit
    std::atomic<u64> late_units{0}, late_records_equal{0}, late_records_differ{0}, late_stage_unavailable{0}, late_stage_recorded{0}, late_stage_rejected{0},
        late_stage_dropped{0}, late_stage_jobs_discarded{0};
    // (r3p8, review M2) in-game mutation negatives through verify's DescribeNative / Compare path (TLG_C8_VIEW_NEGATIVES=1)
    std::array<std::atomic<u64>, 8> neg_caught{}, neg_missed{}, neg_not_applicable{};
    std::atomic<u64> neg_views{0}, neg_baseline_equal{0}, neg_baseline_differs{0};
    // (r3p9) the plan is built and declared on the worker: its cost there (the render thread keeps scan + publish)
    std::atomic<u64> worker_build_ns{0}, worker_builds{0}, worker_declare_ns{0}, declare_self_preferred{0};
    std::atomic<u64> split_resolves{0}; ///< (TLG_C8_SPLIT_RESOLVE) units whose resolution was split across a helper thread
    // (r3p12) G's port handles (TLG_C8_PORT_HANDLES=1): units resolved on the worker, draws resolved / refused (by reason), objects copied, the resolver's reads
    std::atomic<u64> port_units{0}, port_resolved{0}, port_refused{0}, port_objects{0}, port_resolver_reads{0}, port_resolve_ns{0};
    std::map<std::string, u64> port_refused_why;
    std::map<std::string, u64> describe_refused_why; ///< (r3p13) verify: the candidate DescribeNative refusals by CanDrawNative's reason
    // (r3p12) the AO downstream target census (C8AoDownstream): which view was given and why
    std::atomic<u64> ao_calls{0}, ao_target_uav{0}, ao_target_srv{0}, ao_uav_not_2d{0}, ao_srv_not_2d{0}, ao_uav_unknown{0}, ao_srv_unknown{0}, ao_same_image{0};
    std::atomic<u64> ao_uav_type{0}, ao_uav_layers{0}, ao_uav_levels{0}, ao_uav_depth{0}, ao_srv_type{0}, ao_srv_layers{0}, ao_srv_levels{0};
    std::mutex mutex;
    std::deque<nlohmann::json> samples; ///< the last raw first-mismatches (verify)
    std::deque<nlohmann::json> oc_instances; ///< the last slot outchecks with their control decisions and the same view's verify findings
    std::map<std::string, u64> oc_not_applicable_why; ///< (r3p8) why a control did not apply
    std::map<std::string, u64> late_diff_fields, late_rejected_why;
    std::map<std::string, u64> neg_na_why;    ///< (r3p9) why a negative did not apply ("<kind>:<reason>")
    std::map<std::string, u64> oc_view_cb_slots; ///< (r3p9) the matrix control: where the draws bind the per-view constants ("vs:<slot>" / "ps:<slot>") ///< (r3p8, H2) the late records' first differing field; the late stage's refusals
};
SpotViewState& SVS() {
    static SpotViewState s;
    return s;
}
/// The par workers' own occupancy for the graph's worker choice (Graph::SetWorkerLoad): 1 while a worker runs a task, plus the tasks routed to it and not
/// yet taken
std::array<std::atomic<u32>, 16> g_par_busy{}, g_par_routed{};
u32 ParWorkerLoad(Core::C8::Graph::WorkerId w) {
    return w < 16 ? g_par_busy[w].load(std::memory_order_relaxed) + g_par_routed[w].load(std::memory_order_relaxed) : 0u;
}

/// The view path's mode for this kick (0: not taken)
u8 SpotViewMode(u32 view) {
    namespace CC = Core::C8;
    if (!CC::View::On() || view != 1) {
        return 0;
    }
    if (CC::PassOn(CC::Pass::Spot)) {
        if (!CC::Live()) {
            return 0;
        }
        return CC::PilotOn(CC::Pass::Spot) ? 2 : CC::OutcheckOn(CC::Pass::Spot) ? 3 : 1;
    }
    return 2;
}

u64 AoEdgeKick(bool native);
void AoEdgeDone(u64 ticket);
nlohmann::json AoEdgeReport();
u32 SpotViewDelayFlips();
u64 SpotViewDelayEvery();
void SpotViewDelayRun();
nlohmann::json SpotViewBenchSection();
/// ParKick, after ParPublishGroups and before the context's end-state writes: scan, publish, plan, declare. False: the existing path takes the view.
bool SpotViewKick(ParTask& task, u64 rd, u64 desc, u64 ctx, u32 view, u8 mode) {
    namespace CV = Core::C8::View;
    namespace Gr = Core::C8::Graph;
    SpotViewState& sv = SVS();
    sv.kicks.fetch_add(1, std::memory_order_relaxed);
    static std::once_flag bench_section;
    std::call_once(bench_section, [] { Core::C8::Bench::AddSection("spot_view", &SpotViewBenchSection); });
    SpotViewDelayRun(); // (the delayed-worker test's rebuilds that are due)
    float scale = 0.0f;
    u32 cache_bits = 0;
    (void)C8SpotKind(desc, view, &scale, &cache_bits);
    if (cache_bits != 0 || scale > 1.0f) {
        sv.cached_or_border.fetch_add(1, std::memory_order_relaxed); // (the engine's cached spot shadow, or A4h's border quads: not in S1's unit)
        return false;
    }
    ParState& ps = PS();
    State& s = S();
    // ---- the scan, on the render thread, over the hand-over's list copy and render device snapshot (as ParWork does it on the worker)
    Plan plan;
    const u64 rd_snap = reinterpret_cast<u64>(ps.rd_snapshots[task.slot].data());
    ScanArgs scan_args{&plan, rd_snap, ParListFor(task.slot, true), &s.table, true};
    {
        const Core::C8::Bench::Scope bench{Core::C8::Bench::Phase::KickScan}; // (c8w-bench.md: the scan adapter's render-thread cost)
        std::scoped_lock lock{s.mutex};
        CacheArgs cache_args{&s, rd_snap};
        (void)NativeDraw::GuardedCall([](void* p) { CheckCacheImpl(*static_cast<CacheArgs*>(p)); }, &cache_args);
        if (!NativeDraw::GuardedCall([](void* p) { ScanImpl(*static_cast<ScanArgs*>(p)); }, &scan_args)) {
            plan.scanned = false;
        }
    }
    if (!plan.Ok()) {
        sv.scan_declined.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    // ---- adapter: the generator's plan as the publication's scan (field for field), the visibility answers read once (H7)
    thread_local std::vector<CV::ScanBatch> batches;
    thread_local std::vector<CV::ScanStep> steps;
    batches.assign(plan.batches.size(), CV::ScanBatch{});
    steps.assign(plan.steps.size(), CV::ScanStep{});
    auto culled = std::make_shared<std::vector<u8>>(plan.steps.size(), 0);
    struct VisArgs {
        const Plan* plan;
        std::vector<u8>* culled;
    } va{&plan, culled.get()};
    if (!NativeDraw::GuardedCall(
            [](void* p) {
                auto* a = static_cast<VisArgs*>(p);
                for (const BatchLevel& level : a->plan->batches) {
                    if (!level.visibility) {
                        continue;
                    }
                    for (u32 st = level.first_step; st < level.first_step + level.step_count && st < a->plan->steps.size(); ++st) {
                        if (const u64 node = VisibilityNode(a->plan->visibility_owner, a->plan->steps[st].record); node != 0 && R<s32>(node + 8) == 2) {
                            (*a->culled)[st] = 1;
                        }
                    }
                }
            },
            &va)) {
        sv.scan_declined.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    for (size_t i = 0; i < plan.batches.size(); ++i) {
        const BatchLevel& l = plan.batches[i];
        CV::ScanBatch& b = batches[i];
        b.batch = l.batch, b.special = l.special, b.only_580 = l.only_580, b.group = l.group, b.visibility = l.visibility, b.bvar54 = l.bvar54;
        b.value_580 = l.value_580, b.view_58 = l.view_58, b.pass_object_288 = l.pass_object_288;
        b.table_count = l.table_count, b.table = l.table;
        b.group_object = l.group_object, b.indirect_buffer = l.indirect_buffer;
        b.g70 = l.g70, b.g78 = l.g78, b.g340 = l.g340, b.g170 = l.g170, b.g174 = l.g174;
        b.table_dwords = l.table_dwords, b.gtable = l.gtable;
        b.first_step = l.first_step, b.step_count = l.step_count;
    }
    for (size_t i = 0; i < plan.steps.size(); ++i) {
        const Step& st = plan.steps[i];
        steps[i] = {.index = st.index, .record = st.record, .material = st.material, .variant = st.variant, .flag = st.flag, .culled = (*culled)[i] != 0};
    }
    // ---- publication (the proven point: c8t-spot-publication.md §0)
    const u64 fd = Core::NativeRenderFrame::RenderFrameData();
    if (fd == 0) {
        sv.no_frame_data.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    struct ObjArgs {
        u64 list;
    } oa{0};
    (void)NativeDraw::GuardedCall([](void* p) { static_cast<ObjArgs*>(p)->list = R<u64>(R<u64>(Global(GlobalContext)) + 0x38); }, &oa);
    // (r3p9) the delayed-worker sample is chosen before publication: only a sampled pilot unit (and verify / outcheck) needs the input's fingerprint
    const bool delay_sample = mode == 2 && SpotViewDelayFlips() != 0 && (sv.published.load(std::memory_order_relaxed) % SpotViewDelayEvery()) == 0;
    const CV::PublishPoint at{.ctx = ctx, .rd = rd, .fd = fd, .object_list = oa.list, .view = view, .slot = (view - 1) & 3u,
                              .frame = Core::DebugServer::PresentCount(), .view_type = plan.view_type, .batches = batches, .steps = steps,
                              .fingerprint = mode != 2 || delay_sample};
    CV::PublishWhy why{};
    std::shared_ptr<const CV::SpotViewInput> input;
    {
        const Core::C8::Bench::Scope bench{Core::C8::Bench::Phase::KickPublish};
        input = CV::PublishSpot(at, &why);
    }
    if (input == nullptr) {
        sv.refused_publish.fetch_add(1, std::memory_order_relaxed); // (by reason: /c8_view publish)
        return false;
    }
    sv.published.fetch_add(1, std::memory_order_relaxed);
    // (r3p9) the plan is no longer built here: BuildSpotPlan is pure over the immutable input, so the worker that takes the task builds it, before Declare
    // (pilot) or before its legacy reference run (verify / outcheck); one draw per caster, so an empty input is an empty plan
    if (input->casters.empty()) {
        sv.empty.fetch_add(1, std::memory_order_relaxed); // (nothing to draw: the legacy run is as cheap; not a native unit)
        return false;
    }
    sv.published_nonempty.fetch_add(1, std::memory_order_relaxed); // (review M1: coverage is quoted from declared / committed / checked, not from this)
    task.view_mode = mode;
    task.view_input = input;
    task.view_culled = culled;
    task.view_published_ns =
        static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
    if (mode == 2) {
        // the delayed-worker test: sampled here, its plan hash and plan copy taken at the worker's build
        task.view_kick_present = Core::DebugServer::PresentCount();
        task.view_epoch_at_kick = CV::MaterialEpochNow();
        task.view_delay = delay_sample;
    } else if (mode == 3) {
        // C8v (revision after sv4ds): want / control / keep_legacy decided here, and on a downstream frame the legacy snapshot reserved, so the light
        // mask later in this frame needs no wait (outcheck mode only: no other mode makes both the legacy and the native slot). The plan's slot, version
        // and depth view are the input's (BuildSpotPlan copies them).
        task.view_verify = Core::C8::Verify::KickDecide(input->slot, input->version.seq, input->dsv.id, input->atlas_rect.x, input->atlas_rect.y, input->atlas_rect.w, input->atlas_rect.h);
        struct SwapArgs {
            u64 rd, other;
            u32 slot;
            Core::Vkb::Graphics::ObjectRef ref;
        } sa{rd, 0, at.slot, {}};
        (void)NativeDraw::GuardedCall(
            [](void* p) {
                auto* a = static_cast<SwapArgs*>(p);
                if (const u64 o = R<u64>(a->rd + 0x4168 + 8ull * (a->slot ^ 1u)); o != 0) {
                    a->ref = C8Ref(o);
                }
            },
            &sa);
        task.view_swap_dsv = sa.ref;
    }
    return true;
}

/// (r3p9) The plan, built on the worker that took the task (pure: no guest read may happen in it). False: the build failed (counted; the legacy run takes
/// the view).
/// (r3p12, r3p13) TLG_C8_PORT_HANDLES=1: G's port handles for a unit's draws (desc.port; a refused draw keeps the current path). Its engine reads are the
/// resolver's, counted apart.
void SpotViewResolve(Core::C8::View::ViewPlan& plan) {
    namespace CV = Core::C8::View;
    SpotViewState& sv = SVS();
    if (!Core::Vkb::Graphics::PortHandlesOn()) {
        return;
    }
    auto* vplan = &plan;
    // (r3p12) TLG_C8_PORT_HANDLES=1: G's port handles, once per unit, right after the build (before Declare / the reference run): each draw's variant and
    // port-owned copies of the objects it names (desc.port; a refused draw keeps the current path). Its engine reads are the resolver's, counted apart.
    {
        const auto r0 = std::chrono::steady_clock::now();
        Core::Vkb::Graphics::PortResolver resolver;
        u64 reads = 0;
        // (structural, TLG_C8_SPLIT_RESOLVE=1, default off) the draws' resolution is independent per draw: the second half goes to a helper thread with its own
        // resolver (its own unit: each draw's desc.port keeps its unit alive) and its own read scope; joined here, before Declare. The process object cache and the
        // reuse cache are sharded and locked; variant creation takes the graphics mutex (two units already resolve at once on the two pass workers).
        static const bool split = [] { const char* e = std::getenv("TLG_C8_SPLIT_RESOLVE"); return e != nullptr && e[0] == '1'; }();
        const auto resolve_range = [&sv](Core::Vkb::Graphics::PortResolver& rs, CV::PlannedDraw* first, CV::PlannedDraw* last) {
            for (CV::PlannedDraw* pd = first; pd != last; ++pd) {
                Core::Vkb::Graphics::NativeWhy why{};
                if (rs.Resolve(pd->desc, &why)) {
                    sv.port_resolved.fetch_add(1, std::memory_order_relaxed);
                } else {
                    sv.port_refused.fetch_add(1, std::memory_order_relaxed);
                    std::scoped_lock lock{sv.mutex};
                    sv.port_refused_why[C8WhyName(why)] += 1;
                }
            }
        };
        const size_t n = vplan->draws.size();
        const size_t half = split && n >= 32 ? n / 2 : n;
        std::optional<Core::Vkb::Graphics::PortResolver> helper_resolver;
        std::future<u64> helper;
        if (half < n) {
            helper_resolver.emplace();
            CV::PlannedDraw* base = vplan->draws.data();
            helper = std::async(std::launch::async, [&, base, half, n] {
                CV::NoGuestReadScope scope{false};
                resolve_range(*helper_resolver, base + half, base + n);
                return scope.Reads();
            });
            sv.split_resolves.fetch_add(1, std::memory_order_relaxed);
        }
        {
            CV::NoGuestReadScope scope{false};
            resolve_range(resolver, vplan->draws.data(), vplan->draws.data() + half);
            reads = scope.Reads();
        }
        if (helper.valid()) {
            reads += helper.get();
            sv.port_objects.fetch_add(helper_resolver->Objects(), std::memory_order_relaxed);
        }
        sv.port_units.fetch_add(1, std::memory_order_relaxed);
        sv.port_objects.fetch_add(resolver.Objects(), std::memory_order_relaxed);
        sv.port_resolver_reads.fetch_add(reads, std::memory_order_relaxed);
        sv.port_resolve_ns.fetch_add(static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - r0).count()),
                                     std::memory_order_relaxed);
    }
}
// ------------------------------------------------------------------------------------------- rev 3.2 B: recipe simulation (measurement only)
// TLG_C8_RECIPE_SIM=1 (diagnostic, default off; output unchanged): per caster, the recipe key the design names (draw kind; per binding in order stage, kind,
// slot, producer class, constant source class) compared with the previous unit this worker built: the same ordinal first, then the same exact layout
// elsewhere in it. For compatible draws: how many bindings name another object (pointer, id or generation) or another block than there.
struct RecipeSim {
    std::atomic<u64> units{0}, units_with_prev{0}, draws{0}, same_ordinal{0}, elsewhere{0}, no_match{0}, no_match_count{0}, no_match_layout{0},
        bindings{0}, bindings_matched{0}, object_changed{0}, block_changed{0}, kind_changed{0}, ns{0}, caster_count_changed{0}, frame_gap_sum{0};
};
RecipeSim& RSIM() {
    static RecipeSim r;
    return r;
}
bool RecipeSimOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_C8_RECIPE_SIM"); return e != nullptr && e[0] == '1'; }();
    return on;
}
void SpotRecipeSimulate(const Core::C8::View::SpotViewInput& in) {
    namespace CV = Core::C8::View;
    if (!RecipeSimOn()) {
        return;
    }
    RecipeSim& rs = RSIM();
    const auto t0 = std::chrono::steady_clock::now();
    struct Prev {
        std::vector<std::vector<u64>> layout, values; // per caster: layout words; per binding (object, id ^ gen << 40, block)
        std::unordered_map<u64, std::vector<u32>> by_hash;
        u64 frame{};
        bool valid{};
    };
    thread_local Prev prev;
    Prev cur;
    cur.layout.resize(in.casters.size()), cur.values.resize(in.casters.size());
    for (u32 i = 0; i < in.casters.size(); ++i) {
        const CV::SpotCaster& c = in.casters[i];
        auto& lw = cur.layout[i];
        auto& vw = cur.values[i];
        lw.push_back(u64{c.kind} | u64{c.bindings.size()} << 8);
        for (const CV::Binding& b : c.bindings) {
            const u64 cls = b.kind != 3 || b.block == CV::NoBlock ? 0 : (b.block < in.constants.size() && in.constants[b.block].shared != nullptr ? 2 : 1);
            lw.push_back(u64{b.stage} | u64{b.kind} << 8 | u64{b.slot} << 16 | u64{static_cast<u8>(b.producer)} << 24 | cls << 32);
            vw.push_back(b.object.object), vw.push_back(b.object.id ^ (u64{b.object.pointer_gen} << 40)), vw.push_back(b.block);
        }
        u64 h = 0xcbf29ce484222325ull;
        for (const u64 x : lw) {
            h = (h ^ x) * 0x100000001b3ull;
        }
        cur.by_hash[h].push_back(i);
    }
    cur.frame = in.version.frame;
    rs.units.fetch_add(1, std::memory_order_relaxed);
    if (prev.valid) {
        rs.units_with_prev.fetch_add(1, std::memory_order_relaxed);
        rs.frame_gap_sum.fetch_add(cur.frame - std::min(cur.frame, prev.frame), std::memory_order_relaxed);
        rs.caster_count_changed.fetch_add(prev.layout.size() != cur.layout.size() ? 1 : 0, std::memory_order_relaxed);
        for (u32 i = 0; i < cur.layout.size(); ++i) {
            rs.draws.fetch_add(1, std::memory_order_relaxed);
            const u64 nb = cur.values[i].size() / 3;
            rs.bindings.fetch_add(nb, std::memory_order_relaxed);
            u32 match = ~0u;
            if (i < prev.layout.size() && prev.layout[i] == cur.layout[i]) {
                match = i;
                rs.same_ordinal.fetch_add(1, std::memory_order_relaxed);
            } else {
                u64 h = 0xcbf29ce484222325ull;
                for (const u64 x : cur.layout[i]) {
                    h = (h ^ x) * 0x100000001b3ull;
                }
                if (const auto it = prev.by_hash.find(h); it != prev.by_hash.end()) {
                    for (const u32 j : it->second) {
                        if (prev.layout[j] == cur.layout[i]) { // (exact structural compare: a hash alone is not a match)
                            match = j;
                            break;
                        }
                    }
                }
                if (match != ~0u) {
                    rs.elsewhere.fetch_add(1, std::memory_order_relaxed);
                } else {
                    rs.no_match.fetch_add(1, std::memory_order_relaxed);
                    const bool same_count = i < prev.layout.size() && prev.layout[i][0] == cur.layout[i][0];
                    (same_count ? rs.no_match_layout : rs.no_match_count).fetch_add(1, std::memory_order_relaxed);
                }
            }
            if (match != ~0u) {
                rs.bindings_matched.fetch_add(nb, std::memory_order_relaxed);
                const auto& a = prev.values[match];
                const auto& b = cur.values[i];
                for (u64 k = 0; k < nb; ++k) {
                    if (a[3 * k] != b[3 * k] || a[3 * k + 1] != b[3 * k + 1]) {
                        rs.object_changed.fetch_add(1, std::memory_order_relaxed);
                    }
                    if (a[3 * k + 2] != b[3 * k + 2]) {
                        rs.block_changed.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            }
        }
    }
    cur.valid = true;
    prev = std::move(cur);
    rs.ns.fetch_add(static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count()),
                    std::memory_order_relaxed);
}
nlohmann::json RecipeSimReport() {
    RecipeSim& r = RSIM();
    const auto v = [](const std::atomic<u64>& a) { return a.load(std::memory_order_relaxed); };
    return {{"on", RecipeSimOn()}, {"units", v(r.units)}, {"units_with_prev", v(r.units_with_prev)}, {"draws", v(r.draws)}, {"same_ordinal", v(r.same_ordinal)},
            {"elsewhere", v(r.elsewhere)}, {"no_match", v(r.no_match)}, {"no_match_binding_count_or_kind", v(r.no_match_count)}, {"no_match_layout", v(r.no_match_layout)},
            {"bindings", v(r.bindings)}, {"bindings_in_matched_draws", v(r.bindings_matched)}, {"matched_bindings_object_changed", v(r.object_changed)},
            {"matched_bindings_block_changed", v(r.block_changed)}, {"caster_count_changed_units", v(r.caster_count_changed)},
            {"mean_frame_gap", v(r.units_with_prev) ? static_cast<double>(v(r.frame_gap_sum)) / static_cast<double>(v(r.units_with_prev)) : 0.0},
            {"diagnostic_ns_total", v(r.ns)}};
}
/// `resolve`: the port handles right after the build (the pilot, before Declare). Verify / outcheck resolve after their legacy reference run (r3p13): the
/// resolver's time (6.9 ms a unit in ph1) before the reference let the live material ring advance under it (ph1ver: material_n1 294 draws, was 4-16).
std::shared_ptr<Core::C8::View::ViewPlan> SpotViewBuild(const ParTask& task, bool resolve = true) {
    namespace CV = Core::C8::View;
    SpotViewState& sv = SVS();
    auto vplan = std::make_shared<CV::ViewPlan>();
    const auto t0 = std::chrono::steady_clock::now();
    CV::BuildResult built;
    {
        CV::NoGuestReadScope guard;
        built = CV::BuildSpotPlan(*task.view_input, *vplan);
        sv.builder_guest_reads.fetch_add(guard.Reads(), std::memory_order_relaxed);
    }
    sv.worker_build_ns.fetch_add(static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count()),
                                 std::memory_order_relaxed);
    sv.worker_builds.fetch_add(1, std::memory_order_relaxed);
    if (!built.ok || vplan->draws.empty()) {
        sv.build_failed.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
    }
    if (resolve) {
        SpotViewResolve(*vplan);
    }
    SpotRecipeSimulate(*task.view_input);
    return vplan;
}
/// (r3p9) Pilot, on the worker that took the task: build, then declare to the graph (the plan and its accesses exist before any recording, as before;
/// only the thread changed). False: nothing was declared (the legacy run takes the view).
bool SpotViewDeclareAt(ParTask& task) {
    namespace CV = Core::C8::View;
    namespace Gr = Core::C8::Graph;
    SpotViewState& sv = SVS();
    static std::once_flag workers;
    std::call_once(workers, [] {
        Gr::SetWorkers(ParWorkers());
        Gr::SetWorkerLoad(&ParWorkerLoad); // (r3p6: the spread; without it every idle-time choice went to worker 0)
    });
    const std::shared_ptr<CV::ViewPlan> vplan = SpotViewBuild(task);
    if (vplan == nullptr) {
        return false;
    }
    if (task.view_delay) {
        task.view_plan_hash = CV::PlanHash(*vplan); // (only a sampled unit: the hash walks every draw's constant bytes)
        task.view_late_plan = std::make_shared<CV::ViewPlan>(*vplan); // (review H2: the plan itself, for the late shadow recording; DeclareView moves vplan)
    }
    const Core::Vkb::Graphics::Site site{.ghidra = SpotIndexedSite, .family = static_cast<u8>(Core::C8::Pass::Spot)};
    Gr::Refusal refusal{};
    const auto t0 = std::chrono::steady_clock::now();
    const Gr::Ticket t = Gr::DeclareView(task.view_input, std::move(*vplan), site, {}, {}, {}, task.view_published_ns, &refusal);
    sv.worker_declare_ns.fetch_add(static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count()),
                                   std::memory_order_relaxed);
    if (!t) {
        sv.declare_refused[static_cast<size_t>(refusal)].fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    sv.declared.fetch_add(1, std::memory_order_relaxed);
    task.view_ticket = t;
    return true;
}

/// The E1-E3 effects of a committed unit (the legacy path's engine-visible leftovers), once, at the boundary (outside the producer's guard)
/// `prefix`: the draws of the unit that reached the stream (all: ~0u). A partial unit (review M6) gets E1 for its committed prefix; E2 (last-use stamps) and E3
/// (the variant stores) are applied whole: a stamp on an object of the omitted tail only delays its reuse, and a variant store writes the value the engine's
/// own loop would have written.
void SpotViewEffects(const Core::C8::View::SpotViewInput& in, u32 prefix = ~0u) {
    ParState& ps = PS();
    u32 draws = in.effects.draws;
    s64 triangles = in.effects.triangles;
    if (prefix < in.casters.size()) {
        draws = prefix, triangles = 0;
        for (u32 i = 0; i < prefix; ++i) {
            triangles += in.casters[i].triangles;
        }
    }
    ps.pend_draws.fetch_add(draws, std::memory_order_relaxed);
    ps.pend_triangles.fetch_add(triangles, std::memory_order_relaxed);
    ps.drawn.fetch_add(draws, std::memory_order_relaxed);
    const Core::C8::View::SideEffects* e = &in.effects;
    (void)NativeDraw::GuardedCall(
        [](void* p) {
            const auto* e = static_cast<const Core::C8::View::SideEffects*>(p);
            for (const auto& [data, variant] : e->variant_stores) {
                if (data != 0) {
                    W<u64>(data + 0x48, variant); // E3
                }
            }
            for (const u64 object : e->stamp_objects) {
                W<u32>(object + 0x2c, e->stamp); // E2
            }
        },
        const_cast<Core::C8::View::SideEffects*>(e));
    C8S().view_tasks[1].fetch_add(1, std::memory_order_relaxed);
    C8S().view_draws[1].fetch_add(draws, std::memory_order_relaxed);
    C8S().view_triangles[1].fetch_add(static_cast<u64>(triangles), std::memory_order_relaxed);
}

/// TLG_C8_VIEW_DELAY_FLIPS=N (default 0: off): the delayed-worker test without holding the stream. A sampled pilot unit (1 in TLG_C8_VIEW_DELAY_EVERY, default
/// 16) records as usual (its splice must close in stream order: holding it holds the presents, so a hold inside the splice never sees a flip); its input is
/// kept by the test and, once N presents have passed since its kick while the producer (material fills, the next SceneDraws) advanced, a delayed builder
/// rebuilds the plan from it (pure, under the read guard): the input's hash and the rebuild's PlanHash must equal the build's. Admit is asked again then:
/// a newer committed unit of the slot must make it refuse (stale version), never accept. Checks run at the next kicks (render thread); at most 64 pending.
u32 SpotViewDelayFlips() {
    static const u32 n = [] { const char* e = std::getenv("TLG_C8_VIEW_DELAY_FLIPS"); return e != nullptr ? static_cast<u32>(std::strtoul(e, nullptr, 10)) : 0u; }();
    return n;
}
u64 SpotViewDelayEvery() {
    static const u64 n = [] { const char* e = std::getenv("TLG_C8_VIEW_DELAY_EVERY"); return e != nullptr ? std::max<u64>(std::strtoull(e, nullptr, 10), 1) : 16ull; }();
    return n;
}
struct SpotViewDelayed {
    std::shared_ptr<const Core::C8::View::SpotViewInput> input;
    u64 plan_hash{}, kick_present{}, epoch_at_kick{};
    std::shared_ptr<Core::C8::View::ViewPlan> plan;                ///< (H2) the unit's plan
    std::shared_ptr<std::vector<Core::C8::DrawRecord>> at_commit; ///< (H2) its draws' canonical records taken right after the commit
};
struct SpotViewDelayQueue {
    std::mutex m;
    std::deque<SpotViewDelayed> pending;
};
SpotViewDelayQueue& SVDQ() {
    static SpotViewDelayQueue q;
    return q;
}
/// The worker, after the unit's record: keep its input for the delayed builder
void SpotViewDelayKeep(const ParTask& task, u64 epoch_at_kick) {
    SpotViewDelayQueue& q = SVDQ();
    std::scoped_lock lock{q.m};
    if (q.pending.size() >= 16) {
        SVS().delay_dropped.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    SpotViewDelayed d{task.view_input, task.view_plan_hash, task.view_kick_present, epoch_at_kick, task.view_late_plan, nullptr};
    if (d.plan != nullptr) { // (H2) the canonical records of the committed unit's draws, as the backend resolves them now (resolved handles, generations, bytes)
        d.at_commit = std::make_shared<std::vector<Core::C8::DrawRecord>>(d.plan->draws.size());
        for (size_t i = 0; i < d.plan->draws.size(); ++i) {
            (void)Core::Vkb::Graphics::DescribeNative(d.plan->draws[i].desc, (*d.at_commit)[i]);
        }
    }
    q.pending.push_back(std::move(d));
}
/// (review H2) The late shadow recording of a kept unit, N presents after its commit, while the producers advanced: (1) its draws' canonical records again
/// (DescribeNative: the backend's live resolution of every named object, its generation and the bytes it binds), compared with those taken at the commit, by
/// field; a difference at the same generation is a live read the publication missed. (2) the unit recorded again into a private stage (StageBegin, its
/// DrawNativeEx steps, StageDiscard): the outcomes say whether the recorder can still record it from the kept input; nothing reaches the stream.
void SpotViewLateRecord(Core::C8::View::ViewPlan& plan, const std::vector<Core::C8::DrawRecord>& at_commit) {
    namespace G = Core::Vkb::Graphics;
    SpotViewState& sv = SVS();
    sv.late_units.fetch_add(1, std::memory_order_relaxed);
    Core::C8::PassRecord a, b;
    for (size_t i = 0; i < plan.draws.size() && i < at_commit.size(); ++i) {
        Core::C8::DrawRecord now;
        (void)G::DescribeNative(plan.draws[i].desc, now);
        if (Core::C8::SameContent(at_commit[i], now)) {
            sv.late_records_equal.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        sv.late_records_differ.fetch_add(1, std::memory_order_relaxed);
        a.draws.assign(1, at_commit[i]), b.draws.assign(1, now);
        a.draws[0].ordinal = b.draws[0].ordinal = 0;
        a.draws[0].frame = b.draws[0].frame, a.draws[0].view = b.draws[0].view, a.draws[0].epoch = b.draws[0].epoch, a.draws[0].pass_index = b.draws[0].pass_index;
        const Core::C8::Mismatch m = Core::C8::Compare(a, b);
        std::scoped_lock lock{sv.mutex};
        sv.late_diff_fields[m ? m.field : "content"] += 1;
    }
    Core::Vkb::Graphics::FlushBatch(); // (the render thread's open batch goes to the stream first: the stage holds only this unit's jobs)
    if (!Core::Vkb::Stream::StageBegin()) {
        sv.late_stage_unavailable.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const G::Site site{.ghidra = SpotIndexedSite, .family = static_cast<u8>(Core::C8::Pass::Spot)};
    for (const auto& pd : plan.draws) {
        const G::DrawResult r = G::DrawNativeEx(pd.desc, site);
        (r.outcome == G::DrawOutcome::Recorded ? sv.late_stage_recorded : r.outcome == G::DrawOutcome::Dropped ? sv.late_stage_dropped : sv.late_stage_rejected)
            .fetch_add(1, std::memory_order_relaxed);
        if (r.outcome == G::DrawOutcome::Rejected) {
            std::scoped_lock lock{sv.mutex};
            sv.late_rejected_why[C8WhyName(r.why)] += 1;
        }
    }
    Core::Vkb::Graphics::FlushBatch(); // (into the stage)
    sv.late_stage_jobs_discarded.fetch_add(Core::Vkb::Stream::StageDiscard(), std::memory_order_relaxed);
}
/// The delayed builder: every kept input N presents old or older is rebuilt and checked (render thread, at the kick)
void SpotViewDelayRun() {
    namespace CV = Core::C8::View;
    if (SpotViewDelayFlips() == 0) {
        return;
    }
    SpotViewState& sv = SVS();
    const u64 now = Core::DebugServer::PresentCount();
    for (;;) {
        SpotViewDelayed d;
        {
            SpotViewDelayQueue& q = SVDQ();
            std::scoped_lock lock{q.m};
            if (q.pending.empty() || q.pending.front().kick_present + SpotViewDelayFlips() > now) {
                return;
            }
            d = std::move(q.pending.front());
            q.pending.pop_front();
        }
        sv.delay_units.fetch_add(1, std::memory_order_relaxed);
        sv.delay_flips.fetch_add(now - d.kick_present, std::memory_order_relaxed);
        const u64 epochs = CV::MaterialEpochNow() - d.epoch_at_kick;
        sv.delay_epochs.fetch_add(epochs, std::memory_order_relaxed);
        sv.delay_units_epoch_advanced.fetch_add(epochs != 0 ? 1 : 0, std::memory_order_relaxed);
        const bool input_same = CV::InputHash(*d.input) == d.input->bytes_hash;
        (input_same ? sv.delay_input_equal : sv.delay_input_differs).fetch_add(1, std::memory_order_relaxed);
        thread_local CV::ViewPlan rebuilt;
        bool plan_same = false;
        {
            CV::NoGuestReadScope guard;
            plan_same = CV::BuildSpotPlan(*d.input, rebuilt).ok && CV::PlanHash(rebuilt) == d.plan_hash;
            sv.recorder_guest_reads.fetch_add(guard.Reads(), std::memory_order_relaxed);
        }
        (plan_same ? sv.delay_plan_equal : sv.delay_plan_differs).fetch_add(1, std::memory_order_relaxed);
        // stale: a newer unit of the slot committed meanwhile (or the load changed): recording this one now must be refused
        const CV::AdmitWhy admit = CV::Admit(*d.input);
        (admit != CV::AdmitWhy::Ok ? sv.delay_refused_stale : sv.delay_admitted_still_current).fetch_add(1, std::memory_order_relaxed);
        {
            u32 checked = 0; // (r3p16) the seal check N flips after the commit (the late record reads the same blocks)
            sv.seal_late_mismatch.fetch_add(CV::SealCheck(*d.input, checked), std::memory_order_relaxed);
            sv.seal_late_units.fetch_add(1, std::memory_order_relaxed);
        }
        if (d.plan != nullptr && d.at_commit != nullptr) {
            SpotViewLateRecord(*d.plan, *d.at_commit);
        }
    }
}
thread_local bool t_par_worker_main = false;        ///< this thread is a par worker's main loop (a task can be routed to another worker from here)
thread_local u32 t_par_requeue_to = ~0u;            ///< ParWork asks the main loop to hand the task to this worker (nothing of it was done here)

/// Pilot, on the worker, inside the task's splice. True: the view is done (committed, or a partial commit that must not be replayed); false: the legacy
/// worker run takes the whole view (nothing of the unit reached the stream).
bool SpotViewPilot(ParTask& task, u32 index) {
    namespace CV = Core::C8::View;
    namespace Gr = Core::C8::Graph;
    SpotViewState& sv = SVS();
    // (r3p9) the first worker to take the task builds and declares the unit (the kick only published); a unit routed here was declared already
    bool declared_here = false;
    if (!task.view_ticket) {
        if (!SpotViewDeclareAt(task)) {
            sv.fallback_legacy.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        declared_here = true;
    }
    const Gr::Ticket t = task.view_ticket;
    Gr::RecordResult r;
    bool recorded = false;
    // a unit the graph has not assigned yet gets its worker now, before any recording: another worker's unit is handed to it. The declaring worker's own
    // occupancy is this task, so it counts as free for the choice (otherwise every unit would leave the worker that built it).
    if (task.target_worker == ~0u && t_par_worker_main && Gr::Ready(t)) {
        const u32 busy = declared_here && index < 16 ? g_par_busy[index].exchange(0, std::memory_order_relaxed) : 0u;
        const Gr::WorkerId w = Gr::Assign(t);
        if (declared_here && index < 16) {
            g_par_busy[index].store(busy, std::memory_order_relaxed);
        }
        if (w == index) {
            sv.assigned_to[w & 3].fetch_add(1, std::memory_order_relaxed);
            sv.declare_self_preferred.fetch_add(declared_here ? 1 : 0, std::memory_order_relaxed);
        }
        if (w != Gr::NoWorker && w != index && w < ParWorkers()) {
            sv.requeued_to_chosen.fetch_add(1, std::memory_order_relaxed);
            sv.assigned_to[w & 3].fetch_add(1, std::memory_order_relaxed);
            t_par_requeue_to = w;
            return true; // (the main loop routes it; nothing was recorded here)
        }
    }
    {
        CV::NoGuestReadScope guard; // the recorder: no producer read of guest memory (R<T>, C8Ref, the material reread are instrumented)
        const CV::AdmitWhy admit = CV::Admit(*task.view_input);
        if (admit != CV::AdmitWhy::Ok) {
            sv.admit_refused.fetch_add(1, std::memory_order_relaxed);
        } else if (!Gr::Ready(t)) {
            sv.not_ready.fetch_add(1, std::memory_order_relaxed);
        } else if (const Gr::WorkerId w = Gr::Assign(t); w == Gr::NoWorker) {
            sv.not_ready.fetch_add(1, std::memory_order_relaxed);
        } else {
            if (w != index) {
                sv.assigned_other.fetch_add(1, std::memory_order_relaxed); // (only where routing is impossible: TLG_VKB_PAR_INLINE)
            } else {
                sv.recorded_on_chosen.fetch_add(1, std::memory_order_relaxed);
            }
            // (r3p16) the seal check, 1 unit in 16: every shared block of the input re-hashed right before the record (host memory only)
            if (sv.seal_units.load(std::memory_order_relaxed) <= sv.declared.load(std::memory_order_relaxed) / 16) {
                u32 checked = 0;
                const u32 bad = CV::SealCheck(*task.view_input, checked);
                sv.seal_units.fetch_add(1, std::memory_order_relaxed);
                sv.seal_blocks.fetch_add(checked, std::memory_order_relaxed);
                sv.seal_mismatch.fetch_add(bad, std::memory_order_relaxed);
            }
            r = Gr::Record(t, w);
            recorded = true;
        }
        sv.recorder_guest_reads.fetch_add(guard.Reads(), std::memory_order_relaxed);
        sv.scopes_with_reads.fetch_add(guard.Reads() != 0 ? 1 : 0, std::memory_order_relaxed);
    }
    if (!recorded) {
        Gr::Cancel(t);
        sv.fallback_legacy.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    sv.record[static_cast<size_t>(r.status)].fetch_add(1, std::memory_order_relaxed);
    if (r.status == Gr::RecordStatus::Committed) {
        CV::NoteCommitted(*task.view_input);
        sv.recorded_by[index & 3].fetch_add(1, std::memory_order_relaxed);
        if (task.view_delay && SpotViewDelayFlips() != 0) {
            SpotViewDelayKeep(task, task.view_epoch_at_kick); // (the delayed-worker test: rebuilt later from the kept input)
        }
        sv.committed_draws.fetch_add(r.recorded, std::memory_order_relaxed);
        SpotViewEffects(*task.view_input);
        return true;
    }
    if (r.status == Gr::RecordStatus::Partial) {
        sv.partial_tail_omitted.fetch_add(r.tail_omitted, std::memory_order_relaxed); // (fail closed: the graph blocked the path; no replay)
        SpotViewEffects(*task.view_input, r.recorded); // (review M6: the committed prefix's effects; never the legacy run)
        sv.partial_effects_applied.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    sv.fallback_legacy.fetch_add(1, std::memory_order_relaxed); // FailedClean, Refused, Cancelled, NotReady: nothing reached the stream
    return false;
}

/// Verify: the content of a record except its constant ranges' hashes (and the hashes built from them)
bool SpotViewSameStructure(const Core::C8::DrawRecord& a, const Core::C8::DrawRecord& b) {
    if (a.vs != b.vs || a.ps != b.ps || a.state_hash != b.state_hash || a.state_total != b.state_total || a.binding_count != b.binding_count ||
        a.range_count != b.range_count || a.args.vertices != b.args.vertices || a.args.instances != b.args.instances || a.args.first != b.args.first ||
        a.args.kind != b.args.kind || a.overflow || b.overflow) {
        return false;
    }
    for (u32 i = 0; i < std::min<u32>(a.binding_count, Core::C8::MaxBindings); ++i) {
        const Core::C8::Binding &x = a.bindings[i], &y = b.bindings[i];
        if (x.slot != y.slot || x.kind != y.kind || x.handle != y.handle || x.generation != y.generation || x.offset != y.offset || x.size != y.size) {
            return false;
        }
    }
    return true;
}
/// The ordered key of a record's content (semantic draw set)
u64 SpotViewRecordKey(const Core::C8::DrawRecord& r) {
    u64 h = Core::C8::Hash64(&r.vs, sizeof(r.vs));
    const auto add = [&](const auto& v) { h = Core::C8::Hash64(&v, sizeof(v), h); };
    add(r.ps), add(r.state_hash), add(r.const_hash), add(r.args.vertices), add(r.args.instances), add(r.args.first), add(r.binding_count);
    for (u32 i = 0; i < std::min<u32>(r.binding_count, Core::C8::MaxBindings); ++i) {
        add(r.bindings[i].slot), add(r.bindings[i].kind), add(r.bindings[i].handle), add(r.bindings[i].generation), add(r.bindings[i].offset), add(r.bindings[i].size);
    }
    return h;
}

/// What the legacy reference run did besides its records (the observer and Generate's own counters), for the pairing
struct SpotViewLegacy {
    const std::vector<std::pair<u32, u8>>* issued{}; ///< per issued worker draw: its plan step, 1 when the sink took a record for it
    u32 refused{}, rs_fail{}, group_fail{}, unlearned{};
    u32 worker_steps{};
    bool shared_culled{};
};
/// Classifies one paired (reference, candidate) draw. Material ranges are counted for the version census whatever the outcome.
/// (r3p16) What the last SpotViewClassify on this thread found per differing constant range (for the per-view difference log)
struct SpotDiffRange {
    u32 stage{}, slot{};
    Core::C8::View::N1Class n1{Core::C8::View::N1Class::None};
    bool matched_newer{false};
    u64 light{}, published_seq{}, newer_seq{}, newer_epoch{}, begun_at_fill{}, ends_at_fill{};
    bool fill_scene_thread{false};
};
thread_local std::vector<SpotDiffRange> t_diff_ranges;
const char* SpotViewClassify(const Core::C8::View::SpotViewInput& in, const Core::C8::View::SpotCaster& c, const Core::C8::DrawRecord& a,
                             const Core::C8::DrawRecord& b) {
    t_diff_ranges.clear();
    namespace CV = Core::C8::View;
    using Core::C8::BindKind;
    SpotViewState& sv = SVS();
    const bool same = Core::C8::SameContent(a, b);
    const bool structure = !same && !SpotViewSameStructure(a, b);
    bool material_only = true, all_n1 = true, any = false;
    CV::N1Class worst = CV::N1Class::None; // (r3p16) the publication-boundary class of the N+1 ranges: Boundary > Unclear > NextSceneDraw > AfterPublication
    const auto rank = [](CV::N1Class x) { return x == CV::N1Class::Boundary ? 4 : x == CV::N1Class::Unclear ? 3 : x == CV::N1Class::NextSceneDraw ? 2 : x == CV::N1Class::AfterPublication ? 1 : 0; };
    const char* other = nullptr;
    bool counted = false;
    u32 k = 0;
    for (u32 j = 0; j < std::min<u32>(a.binding_count, Core::C8::MaxBindings) && !structure; ++j) {
        if (a.bindings[j].kind != static_cast<u8>(BindKind::UniformBuffer)) {
            continue;
        }
        const u32 range = k++;
        if (range >= a.range_count || range >= b.range_count) {
            continue;
        }
        const u32 stage = a.bindings[j].slot >> 8, slot = a.bindings[j].slot & 0xff;
        const bool differs = a.range_hash[range] != b.range_hash[range];
        if (slot == 2 || slot == 3) {
            bool n1 = false;
            if (differs) {
                for (const CV::Binding& bb : c.bindings) {
                    if (bb.kind == 3 && bb.slot == slot && bb.block != CV::NoBlock) {
                        const CV::BufferBytes& blk = in.constants[bb.block];
                        const CV::N1Info info = CV::ClassifyNewerMaterial(in, blk, slot - 2, a.range_hash[range]);
                        n1 = info.version_seq != 0; // (a stored newer version matches the reference's bytes)
                        t_diff_ranges.push_back({.stage = stage, .slot = slot, .n1 = n1 ? info.cls : CV::N1Class::None, .matched_newer = n1, .light = blk.owner,
                                                 .published_seq = blk.version, .newer_seq = info.version_seq, .newer_epoch = info.version_epoch,
                                                 .begun_at_fill = info.begun_at_fill, .ends_at_fill = info.ends_at_fill,
                                                 .fill_scene_thread = info.scene_thread});
                        if (n1) {
                            const CV::N1Class cls = info.cls == CV::N1Class::Unclear ? CV::N1Class::Unclear : info.cls;
                            if (rank(cls) > rank(worst)) {
                                worst = cls;
                            }
                            sv.n1_by_class[static_cast<size_t>(cls) & 7].fetch_add(1, std::memory_order_relaxed);
                            if (cls == CV::N1Class::Boundary || cls == CV::N1Class::Unclear || sv.n1_samples_a.fetch_add(1, std::memory_order_relaxed) < 8) {
                                std::scoped_lock lock{sv.mutex};
                                auto& dq = sv.n1_samples;
                                dq.push_back({{"class", CV::N1ClassName(cls)}, {"frame", in.version.frame}, {"seq", in.version.seq},
                                              {"material_epoch", in.version.material_epoch}, {"light", fmt::format("{:#x}", blk.owner)}, {"group", slot - 2},
                                              {"published_version_seq", blk.version}, {"newer_version_seq", info.version_seq},
                                              {"newer_version_epoch", info.version_epoch}, {"store_seq_at_publication", blk.store_seq_at_publication},
                                              {"scene_draw_begins_at_stamp", in.scene_draws_begun_at_stamp}, {"begins_at_fill", info.begun_at_fill},
                                              {"ends_at_fill", info.ends_at_fill}, {"fill_on_scene_draw_thread", info.scene_thread},
                                              {"fill_site", "LightWrites fill hook (native_draw.cpp NoteMaterialConstants)"}});
                                while (dq.size() > 48) {
                                    dq.pop_front();
                                }
                            }
                        }
                        break;
                    }
                }
            }
            if (slot == 2 && stage == 1 && !counted) { // (one census entry per draw: the pixel stage's CB 2)
                counted = true;
                sv.material_draws_checked.fetch_add(1, std::memory_order_relaxed);
                (!differs ? sv.material_same : n1 ? sv.material_ref_newer : sv.material_ref_other).fetch_add(1, std::memory_order_relaxed);
            }
            if (differs) {
                any = true;
                all_n1 = all_n1 && n1;
            }
            continue;
        }
        if (differs) {
            any = true;
            material_only = false;
            other = slot == 1 ? "per_object" : slot == 12 ? "resource_set" : (stage == 1 && slot == 8) ? "group" : "inherited";
            t_diff_ranges.push_back({.stage = stage, .slot = slot});
        }
    }
    if (same) {
        return nullptr;
    }
    if (structure || !any) {
        return "structure";
    }
    if (!material_only) {
        return other;
    }
    if (!all_n1) {
        return "material_other";
    }
    // (r3p16, owner directive) only class (a) is the accepted deviation; (b) a boundary to fix and (c) unclear stay mismatches
    return worst == CV::N1Class::Boundary ? "material_n1_boundary" : worst == CV::N1Class::Unclear ? "material_n1_unclear" : "material_n1";
}

/// (review M2) TLG_C8_VIEW_NEGATIVES=1 (verify mode): on every 8th view whose verify was fully equal, private copies of its published input are mutated, planned,
/// described and compared with the same reference records through the real comparator (Core::C8::Compare). Each mutation must produce a raw mismatch.
constexpr const char* SpotNegNames[] = {"wrong_constant", "reorder", "missing_caster", "wrong_range", "wrong_version"};
bool SpotViewNegativesOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_C8_VIEW_NEGATIVES"); return e != nullptr && e[0] == '1'; }();
    return on;
}
void SpotViewNegatives(const Core::C8::View::SpotViewInput& in, const Core::C8::PassRecord& ref) {
    namespace CV = Core::C8::View;
    SpotViewState& sv = SVS();
    // the baseline: the unmutated input through the same path must compare equal, else a "caught" would prove nothing
    Core::C8::PassRecord base; // (r3p9: kept: a mutation whose described records equal these changed nothing a draw reads)
    // (r3p11) the baseline and every mutation from a copy with owned blocks: a mutation changes `bytes`, which a shared block would not see
    CV::SpotViewInput owned_in = in;
    CV::DropShared(owned_in);
    {
        thread_local CV::ViewPlan base_plan;
        base.id = ref.id;
        if (CV::BuildSpotPlan(owned_in, base_plan).ok) {
            for (const CV::PlannedDraw& pd : base_plan.draws) {
                (void)Core::Vkb::Graphics::DescribeNative(pd.desc, base.AddDraw());
            }
        }
        if (Core::C8::Compare(ref, base)) {
            sv.neg_baseline_differs.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        sv.neg_baseline_equal.fetch_add(1, std::memory_order_relaxed);
    }
    for (u32 kind = 0; kind < std::size(SpotNegNames); ++kind) {
        CV::SpotViewInput m = owned_in; // (a private copy: the published input is never touched)
        bool applied = false;
        const char* na_why = "no_target";
        switch (kind) {
        case 0:
            for (CV::BufferBytes& b : m.constants) {
                if (b.source == CV::ConstSource::PassObject && b.bytes.size() > 0x24) {
                    b.bytes[0x20] ^= 0x01; // (a world-matrix byte of one object)
                    applied = true;
                    break;
                }
            }
            break;
        case 1:
            for (size_t i = 1; i < m.casters.size() && !applied; ++i) {
                if (m.casters[i].first != m.casters[0].first || m.casters[i].count != m.casters[0].count || m.casters[i].vs.id != m.casters[0].vs.id) {
                    std::swap(m.casters[0], m.casters[i]);
                    applied = true;
                }
            }
            break;
        case 2:
            if (!m.casters.empty()) {
                m.casters.pop_back();
                applied = true;
            }
            break;
        case 3:
            for (CV::SpotCaster& c : m.casters) {
                if (c.kind == 2) {
                    c.args_offset += 0x18;
                    applied = true;
                    break;
                }
            }
            break;
        case 4: {
            // (r3p9) only a block a drawn caster binds; only bytes that differ from the published ones (OtherMaterialBytes' own selection need not be the
            // publication's: identical bytes were counted as missed in round 5)
            std::vector<u8> bound(m.constants.size(), 0);
            for (const CV::SpotCaster& c : m.casters) {
                for (const CV::Binding& b : c.bindings) {
                    if (b.kind == 3 && b.block < bound.size()) {
                        bound[b.block] = 1;
                    }
                }
            }
            na_why = "no_material_block";
            for (size_t i = 0; i < m.constants.size() && !applied; ++i) {
                CV::BufferBytes& b = m.constants[i];
                if (b.source != CV::ConstSource::Material) {
                    continue;
                }
                if (bound[i] == 0) {
                    na_why = "material_block_not_bound_by_a_drawn_caster";
                    continue;
                }
                std::vector<u8> other;
                if (!CV::OtherMaterialBytes(b.owner, 0, b.epoch, false, other)) {
                    na_why = "no_other_stored_version";
                } else if (other.size() != b.bytes.size()) {
                    na_why = "other_version_size_differs";
                } else if (other == b.bytes) {
                    na_why = "other_version_bytes_identical";
                } else {
                    b.bytes = std::move(other); // (another stored version of the same light: identity fields unchanged)
                    applied = true;
                }
            }
            break;
        }
        }
        if (!applied) {
            sv.neg_not_applicable[kind].fetch_add(1, std::memory_order_relaxed);
            std::scoped_lock lock{sv.mutex};
            sv.neg_na_why[fmt::format("{}:{}", SpotNegNames[kind], na_why)] += 1;
            continue;
        }
        thread_local CV::ViewPlan plan;
        if (!CV::BuildSpotPlan(m, plan).ok) {
            sv.neg_not_applicable[kind].fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        Core::C8::PassRecord cand;
        cand.id = ref.id;
        for (const CV::PlannedDraw& pd : plan.draws) {
            (void)Core::Vkb::Graphics::DescribeNative(pd.desc, cand.AddDraw());
        }
        // (r3p9) a mutation whose described records equal the baseline's changed no byte a draw reads (a material version that differs only outside the
        // ranges the shaders read): not applicable, not a comparator miss
        bool records_changed = cand.draws.size() != base.draws.size();
        for (size_t i = 0; i < cand.draws.size() && i < base.draws.size() && !records_changed; ++i) {
            records_changed = !Core::C8::SameContent(cand.draws[i], base.draws[i]);
        }
        if (!records_changed) {
            sv.neg_not_applicable[kind].fetch_add(1, std::memory_order_relaxed);
            std::scoped_lock lock{sv.mutex};
            sv.neg_na_why[fmt::format("{}:described_records_unchanged", SpotNegNames[kind])] += 1;
            continue;
        }
        (Core::C8::Compare(ref, cand) ? sv.neg_caught : sv.neg_missed)[kind].fetch_add(1, std::memory_order_relaxed);
    }
}

/// Verify (and outcheck), after the legacy run: the plan's draws described and compared raw with the reference's records. Records are paired by plan step
/// (both scans walk the same list copy; the reference's steps come from Generate's observer), so one dropped draw does not shift every later pair; the
/// unpaired draws on either side are reported with the reason the legacy run gave. The positional first mismatch is kept as well (raw, unaltered).
/// What the verify of one view found that the slot outcheck of the same view must be read with (the outcheck's instance log)
struct SpotViewVerifyNote {
    u32 material_n1{0}, material_n1_alpha{0}, other_diffs{0};
    bool done{false};
};
void SpotViewVerifyDone(const ParTask& task, Core::C8::PassRecord& ref, bool reference_faulted, const SpotViewLegacy& legacy,
                        SpotViewVerifyNote* vnote = nullptr) {
    namespace CV = Core::C8::View;
    namespace G = Core::Vkb::Graphics;
    SpotViewState& sv = SVS();
    sv.verify_views.fetch_add(1, std::memory_order_relaxed);
    if (reference_faulted) {
        sv.verify_reference_faulted.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const CV::SpotViewInput& in = *task.view_input;
    const CV::ViewPlan& plan = *task.view_plan;
    Core::C8::PassRecord cand;
    cand.id = ref.id;
    // (r3p10) a draw the backend cannot describe yet (its record stays empty: vs 0) is its own class, with the backend's reason, not "structure"
    std::vector<u8> cand_refused(plan.draws.size(), 0);
    nlohmann::json refused_json = nlohmann::json::array();
    for (u32 i = 0; i < plan.draws.size(); ++i) {
        Core::C8::DrawRecord& rec = cand.AddDraw();
        if (!G::DescribeNative(plan.draws[i].desc, rec)) {
            sv.verify_describe_refused.fetch_add(1, std::memory_order_relaxed);
            cand.unresolved = true;
            cand_refused[i] = 1;
            G::NativeWhy w{};
            (void)G::CanDrawNative(plan.draws[i].desc, &w);
            {
                std::scoped_lock lock{sv.mutex}; // (r3p13) every refusal by reason (the samples keep only the last 32 views)
                sv.describe_refused_why[fmt::format("{}{}", C8WhyName(w), plan.draws[i].desc.port != nullptr ? ":with_port" : "")] += 1;
            }
            if (refused_json.size() < 8) {
                refused_json.push_back({{"cand_ordinal", i}, {"why", C8WhyName(w)}});
            }
        }
    }
    sv.verify_ref_draws.fetch_add(ref.draws.size(), std::memory_order_relaxed);
    sv.verify_cand_draws.fetch_add(cand.draws.size(), std::memory_order_relaxed);
    // semantic draw set (multiset of content keys)
    std::vector<u64> kr, kc;
    for (const auto& d : ref.draws) {
        kr.push_back(SpotViewRecordKey(d));
    }
    for (const auto& d : cand.draws) {
        kc.push_back(SpotViewRecordKey(d));
    }
    std::sort(kr.begin(), kr.end()), std::sort(kc.begin(), kc.end());
    std::vector<u64> only_ref, only_cand;
    std::set_difference(kr.begin(), kr.end(), kc.begin(), kc.end(), std::back_inserter(only_ref));
    std::set_difference(kc.begin(), kc.end(), kr.begin(), kr.end(), std::back_inserter(only_cand));
    (only_ref.empty() && only_cand.empty() ? sv.verify_set_equal : sv.verify_set_differs).fetch_add(1, std::memory_order_relaxed);
    sv.verify_only_ref.fetch_add(only_ref.size(), std::memory_order_relaxed);
    sv.verify_only_cand.fetch_add(only_cand.size(), std::memory_order_relaxed);
    const Core::C8::Mismatch first = Core::C8::Compare(ref, cand); // (positional, raw)
    // ---- pairing by plan step
    std::unordered_map<u32, u32> ref_of_step;       // step -> reference ordinal
    std::unordered_map<u32, u8> issued_of_step;     // step -> 1 issued and recorded, 2 issued without a record
    bool pairing_ok = legacy.issued != nullptr;
    if (pairing_ok) {
        u32 k = 0;
        for (const auto& [step, recorded] : *legacy.issued) {
            if (recorded != 0) {
                ref_of_step[step] = k++;
            }
            issued_of_step[step] = recorded != 0 ? 1 : 2;
        }
        pairing_ok = k == ref.draws.size();
        if (pairing_ok) {
            sv.checked_views.fetch_add(1, std::memory_order_relaxed); // (review M1: a view counts as checked only when every draw was paired)
        }
    }
    if (!pairing_ok) {
        sv.pairing_failed.fetch_add(1, std::memory_order_relaxed);
    }
    nlohmann::json classes = nlohmann::json::object(), unpaired = nlohmann::json::array();
    nlohmann::json diff_draws = nlohmann::json::array(); // (r3p16) per differing draw (at most 24 a view)
    bool mismatched = false, accepted = false;
    const auto note = [&](const char* cls) {
        classes[cls] = classes.value(cls, 0) + 1;
        std::atomic<u64>& counter = std::strcmp(cls, "material_n1") == 0      ? sv.diff_material_n1
                                    : std::strcmp(cls, "material_n1_boundary") == 0 ? sv.diff_material_n1_boundary
                                    : std::strcmp(cls, "material_n1_unclear") == 0  ? sv.diff_material_n1_unclear
                                    : std::strcmp(cls, "material_other") == 0 ? sv.diff_material_other
                                    : std::strcmp(cls, "per_object") == 0     ? sv.diff_per_object
                                    : std::strcmp(cls, "group") == 0          ? sv.diff_group
                                    : std::strcmp(cls, "resource_set") == 0   ? sv.diff_resource_set
                                    : std::strcmp(cls, "inherited") == 0      ? sv.diff_inherited
                                                                              : sv.diff_structure;
        counter.fetch_add(1, std::memory_order_relaxed);
    };
    const auto caster_json = [&](u32 i) {
        const CV::SpotCaster& c = in.casters[plan.draws[i].caster];
        const u32 s = c.step;
        const bool culled_at_publication = task.view_culled != nullptr && s < task.view_culled->size() && (*task.view_culled)[s] != 0;
        return nlohmann::json{{"cand_ordinal", i}, {"step", s}, {"batch", c.batch}, {"kind", c.kind}, {"count", c.count}, {"first", c.first},
                              {"triangles", c.triangles}, {"alpha_test", c.alpha_test}, {"material_id", c.material_id}, {"culled_at_publication", culled_at_publication}};
    };
    if (pairing_ok) {
        std::unordered_map<u32, u32> cand_of_step;
        for (u32 i = 0; i < cand.draws.size(); ++i) {
            const u32 step = in.casters[plan.draws[i].caster].step;
            cand_of_step[step] = i;
            const auto r = ref_of_step.find(step);
            if (r == ref_of_step.end()) {
                // the plan draws a step the legacy run did not record: why the legacy run left it out
                mismatched = true;
                const auto is = issued_of_step.find(step);
                const char* why = is != issued_of_step.end() ? "legacy_draw_refused" // (IssueWorkerDraw refused it, or the sink saw no record: t.refused)
                                  : !legacy.shared_culled    ? "visibility_live"     // (the legacy run read the visibility cache itself)
                                                             : "legacy_not_issued";  // (Generate skipped the step: rs / group failure, unlearned on the worker)
                (std::strcmp(why, "legacy_draw_refused") == 0 ? sv.extra_cand_legacy_draw_refused
                 : std::strcmp(why, "visibility_live") == 0   ? sv.extra_cand_visibility_live
                                                              : sv.extra_cand_legacy_not_issued)
                    .fetch_add(1, std::memory_order_relaxed);
                if (unpaired.size() < 16) {
                    nlohmann::json j = caster_json(i);
                    j["side"] = "plan_only", j["legacy_reason"] = why;
                    unpaired.push_back(std::move(j));
                }
                continue;
            }
            sv.paired_draws.fetch_add(1, std::memory_order_relaxed);
            if (cand_refused[i] != 0) {
                mismatched = true;
                classes["describe_refused"] = classes.value("describe_refused", 0) + 1;
                sv.diff_describe_refused.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            if (const char* cls = SpotViewClassify(in, in.casters[plan.draws[i].caster], ref.draws[r->second], cand.draws[i]); cls != nullptr) {
                // (r3p16) the per-view difference log: which casters differ, why, and for a material difference the block, versions and fill position
                if (diff_draws.size() < 24) {
                    const CV::SpotCaster& dc = in.casters[plan.draws[i].caster];
                    Core::C8::PassRecord pa, pb;
                    pa.draws.assign(1, ref.draws[r->second]), pb.draws.assign(1, cand.draws[i]);
                    pa.draws[0].ordinal = pb.draws[0].ordinal = 0;
                    pb.draws[0].frame = pa.draws[0].frame, pb.draws[0].view = pa.draws[0].view, pb.draws[0].epoch = pa.draws[0].epoch;
                    pb.draws[0].pass_index = pa.draws[0].pass_index;
                    const Core::C8::Mismatch m = Core::C8::Compare(pa, pb);
                    nlohmann::json ranges = nlohmann::json::array();
                    for (const SpotDiffRange& dr : t_diff_ranges) {
                        nlohmann::json rj = {{"stage", dr.stage}, {"slot", dr.slot}};
                        if (dr.slot == 2 || dr.slot == 3) {
                            rj["material_light"] = fmt::format("{:#x}", dr.light);
                            rj["published_version_seq"] = dr.published_seq;
                            rj["reference_matches_newer_version"] = dr.matched_newer;
                            if (dr.matched_newer) {
                                rj["n1_class"] = CV::N1ClassName(dr.n1);
                                rj["newer_version_seq"] = dr.newer_seq, rj["newer_version_epoch"] = dr.newer_epoch;
                                rj["begins_at_fill"] = dr.begun_at_fill, rj["ends_at_fill"] = dr.ends_at_fill, rj["fill_on_scene_draw_thread"] = dr.fill_scene_thread;
                            }
                        }
                        ranges.push_back(std::move(rj));
                    }
                    diff_draws.push_back({{"cand_ordinal", i}, {"step", dc.step}, {"batch", dc.batch}, {"kind", dc.kind}, {"triangles", dc.triangles},
                                          {"alpha_test", dc.alpha_test}, {"material_id", dc.material_id}, {"class", cls},
                                          {"first_field", m ? m.field : "content"}, {"ranges", std::move(ranges)},
                                          {"vs_same", ref.draws[r->second].vs == cand.draws[i].vs}, {"ps_same", ref.draws[r->second].ps == cand.draws[i].ps}});
                }
                // owner decision (15 Dec 2026): "Keep the frame's own published material version." A draw whose only difference is the legacy reference
                // binding the next frame's material version is an accepted deviation: counted raw (material_n1_version), not a mismatch
                if (std::strcmp(cls, "material_n1") == 0) {
                    accepted = true;
                } else {
                    mismatched = true;
                }
                note(cls);
                if (vnote != nullptr) {
                    if (std::strcmp(cls, "material_n1") == 0) {
                        ++vnote->material_n1;
                        vnote->material_n1_alpha += in.casters[plan.draws[i].caster].alpha_test ? 1 : 0;
                    } else {
                        ++vnote->other_diffs;
                    }
                }
            }
        }
        for (const auto& [step, k] : ref_of_step) {
            if (cand_of_step.find(step) == cand_of_step.end()) {
                mismatched = true;
                sv.extra_ref_plan_missing.fetch_add(1, std::memory_order_relaxed); // (a plan bug unless the step was culled at publication and not in the reference)
                if (unpaired.size() < 16) {
                    const bool culled_at_publication = task.view_culled != nullptr && step < task.view_culled->size() && (*task.view_culled)[step] != 0;
                    unpaired.push_back({{"side", "reference_only"}, {"step", step}, {"ref_ordinal", k}, {"culled_at_publication", culled_at_publication}});
                }
            }
        }
    } else {
        const u32 n = static_cast<u32>(std::min(ref.draws.size(), cand.draws.size()));
        for (u32 i = 0; i < n; ++i) {
            if (const char* cls = SpotViewClassify(in, in.casters[plan.draws[i].caster], ref.draws[i], cand.draws[i]); cls != nullptr) {
                note(cls);
            }
        }
        mismatched = static_cast<bool>(first);
    }
    (mismatched ? sv.verify_mismatched : accepted ? sv.verify_equal_accepted_deviation : sv.verify_equal).fetch_add(1, std::memory_order_relaxed);
    if (!diff_draws.empty() || !unpaired.empty()) { // (r3p16) the difference log, joinable by frame / seq with the outcheck and AO checks
        std::scoped_lock lock{sv.mutex};
        sv.diff_views.push_back({{"frame", in.version.frame}, {"seq", in.version.seq}, {"material_epoch", in.version.material_epoch},
                                 {"verify_frame", task.view_oc_verify_frame}, {"mismatched", mismatched}, {"accepted_only", !mismatched && accepted},
                                 {"draws", diff_draws}, {"unpaired", unpaired}, {"only_ref", only_ref.size()}, {"only_cand", only_cand.size()}});
        while (sv.diff_views.size() > 64) {
            sv.diff_views.pop_front();
        }
    }
    if (vnote != nullptr) {
        vnote->done = pairing_ok;
    }
    if (SpotViewNegativesOn() && pairing_ok && !mismatched && only_ref.empty() && only_cand.empty() &&
        sv.neg_views.fetch_add(1, std::memory_order_relaxed) % 8 == 0) {
        SpotViewNegatives(in, ref);
    }
    if (mismatched || !only_ref.empty() || !only_cand.empty()) {
        std::scoped_lock lock{sv.mutex};
        sv.samples.push_back({{"seq", in.version.seq}, {"frame", in.version.frame}, {"material_epoch", in.version.material_epoch}, {"ref_draws", ref.draws.size()},
                              {"cand_draws", cand.draws.size()}, {"first_positional", Core::C8::ToJson(first)}, {"paired_by_step", pairing_ok},
                              {"only_ref", only_ref.size()}, {"only_cand", only_cand.size()}, {"classes", classes}, {"unpaired", unpaired},
                              {"legacy", {{"refused", legacy.refused}, {"rs_fail", legacy.rs_fail}, {"group_fail", legacy.group_fail},
                                          {"unlearned", legacy.unlearned}, {"worker_steps", legacy.worker_steps}, {"published_steps",
                                          task.view_culled != nullptr ? task.view_culled->size() : 0}, {"shared_culled", legacy.shared_culled}}},
                              {"unproven", in.unproven}, {"describe_refused", refused_json}});
        while (sv.samples.size() > 32) {
            sv.samples.pop_front();
        }
    }
}

/// (r3p8, review H3) The S1 slot outcheck's controls. Each changes the native unit in a way the slot must show, and each reports whether it applied:
///   DropAll      (TLG_C8_OUTCHECK_CONTROL=2 / 4)  no native draw (coarse: an empty slot)
///   RemoveCaster (=3; and C8v's verify-frame control)  the caster with the most triangles left out (indirect casters included: SpotCaster::triangles)
///   ViewMatrix   (=1)  the per-view constants (the buffer UpdateViewConstants uploads, rd+0x2910+0x2b0) perturbed in every draw that binds them: the first
///                      0xc0 bytes after +0x10 (its view / projection / view-projection rows) scaled by 1.02
///   MaterialN1   (=material)  the alpha-tested casters bind the newest stored material version filled after the frame's (the legacy N+1 binding)
/// The swap control is retired for this view (it drew into the other slot, which the check does not compare: no information over DropAll).
enum class SpotOcKind : u8 { None, DropAll, RemoveCaster, ViewMatrix, MaterialN1, Swap, Count };
constexpr const char* SpotOcKindNames[] = {"none", "drop_all", "remove_caster", "view_matrix", "material_n1", "swap_retired"};
/// The planned draw whose caster has the most triangles (~0u: none with triangles)
u32 SpotViewLargestCaster(const Core::C8::View::SpotViewInput& in, const Core::C8::View::ViewPlan& plan) {
    u32 best = ~0u;
    s32 best_tris = 0;
    for (u32 i = 0; i < plan.draws.size(); ++i) {
        const s32 tris = in.casters[plan.draws[i].caster].triangles;
        if (tris > best_tris) {
            best = i, best_tris = tris;
        }
    }
    return best;
}
/// Prepares control `kind` on the task (false: not applicable, `why`)
/// (r3p11) A description's shared constant blocks as owned ranges of its own bytes (each block once, 256-aligned: the layout the plan made before shared
/// blocks), for a control that changes the bytes of one draw only
void SpotViewOwnShared(Core::Vkb::Graphics::DrawDesc& d) {
    namespace G = Core::Vkb::Graphics;
    std::vector<std::pair<const G::ConstBlock*, u32>> placed;
    if (d.slot_set != nullptr) { // (r3p14) the shared slot set becomes this draw's own list first (binding k stays at k: the set keeps the builder's order)
        d.slots = d.slot_set->slots;
        d.slot_set.reset();
    }
    for (G::SlotBinding& sb : d.slots) {
        if (sb.kind != 3 || sb.cb.kind != G::ConstRange::Kind::Shared || sb.cb.block == nullptr) {
            continue;
        }
        const G::ConstBlock* blk = sb.cb.block.get();
        u32 offset = ~0u;
        for (const auto& [p, o] : placed) {
            if (p == blk) {
                offset = o;
            }
        }
        if (offset == ~0u) {
            offset = (static_cast<u32>(d.constants.size()) + 255u) & ~255u;
            d.constants.resize(offset);
            d.constants.insert(d.constants.end(), blk->bytes.begin(), blk->bytes.end());
            placed.push_back({blk, offset});
        }
        sb.cb.kind = G::ConstRange::Kind::Owned;
        sb.cb.offset = offset;
        sb.cb.size = static_cast<u32>(blk->bytes.size());
        sb.cb.block.reset();
    }
}
/// (r3p9) TLG_C8_OC_MATRIX_SLOT=<n>: the matrix control scales the vertex-stage CB at slot n instead of the per-view constants object (~0: unset)
u32 SpotOcMatrixSlot() {
    static const u32 n = [] { const char* e = std::getenv("TLG_C8_OC_MATRIX_SLOT"); return e != nullptr && *e != 0 ? static_cast<u32>(std::strtoul(e, nullptr, 10)) : ~0u; }();
    return n;
}
bool SpotViewPrepareControl(ParTask& task, SpotOcKind kind, const char*& why) {
    namespace CV = Core::C8::View;
    namespace G = Core::Vkb::Graphics;
    const CV::SpotViewInput& in = *task.view_input;
    const CV::ViewPlan& plan = *task.view_plan;
    task.view_oc_removed = -1;
    task.view_oc_draws.reset();
    switch (kind) {
    case SpotOcKind::DropAll:
        if (plan.draws.empty()) {
            why = "no_draws";
            return false;
        }
        return true;
    case SpotOcKind::RemoveCaster: {
        const u32 i = SpotViewLargestCaster(in, plan);
        if (i == ~0u) {
            why = "no_caster_with_triangles";
            return false;
        }
        task.view_oc_removed = static_cast<s32>(i);
        return true;
    }
    case SpotOcKind::ViewMatrix:
    case SpotOcKind::MaterialN1: {
        auto draws = std::make_shared<std::vector<G::DrawDesc>>();
        draws->reserve(plan.draws.size());
        u32 changed = 0;
        const u32 matrix_slot = SpotOcMatrixSlot();
        u32 changed_view_cb = 0, changed_object = 0;
        std::map<std::string, u64> census; // (r3p9) which constant the depth draws bind where (once per application)
        for (const CV::PlannedDraw& pd : plan.draws) {
            G::DrawDesc d = pd.desc;
            SpotViewOwnShared(d); // (r3p11: a control changes bytes: the shared blocks become this draw's own copy first, one per block)
            const CV::SpotCaster& c = in.casters[pd.caster];
            std::vector<u32> scaled; // (r3p10) the owned blocks of this draw already perturbed (by offset)
            // binding k of the caster is d.slots[k] (the builder pushes one slot per binding, in order)
            for (size_t k = 0; k < c.bindings.size() && k < d.slots.size(); ++k) {
                const CV::Binding& b = c.bindings[k];
                G::SlotBinding& sb = d.slots[k];
                if (b.kind != 3 || b.block == CV::NoBlock || sb.cb.kind != G::ConstRange::Kind::Owned || u64{sb.cb.offset} + sb.cb.size > d.constants.size()) {
                    continue;
                }
                const CV::BufferBytes& blk = in.constants[b.block];
                u8* bytes = d.constants.data() + sb.cb.offset;
                const bool is_view_cb = in.view_cb_object != 0 && blk.engine_object == in.view_cb_object;
                if (kind == SpotOcKind::ViewMatrix) {
                    census.emplace(fmt::format("{}:{}:{}{}", b.stage == 0 ? "vs" : "ps", b.slot, static_cast<u32>(blk.source), is_view_cb ? ":view_cb" : ""), 1);
                }
                // (r3p10) t1oc: the view CB control was caught 22/44, and exactly 22 of the 44 checked views had instanced (group) draws. The census shows
                // every draw binds the per-view CB at VS/PS 0 and its per-object CB (PassObject) at VS/PS 1: an instanced draw takes its transform from
                // the view CB (the instance matrices are in the group), a plain draw from its per-object constants. Both are perturbed now (each owned
                // block once per draw: VS and PS bind the same bytes). TLG_C8_OC_MATRIX_SLOT=<n> still selects one vertex-stage slot instead.
                u32 lo = 0, hi = 0;
                if (matrix_slot != ~0u) {
                    if (b.stage == 0 && b.slot == matrix_slot) {
                        lo = 0, hi = std::min<u32>(sb.cb.size, 0xd0);
                    }
                } else if (is_view_cb && sb.cb.size >= 0xd0) {
                    lo = 0x10, hi = 0xd0;
                } else if (blk.source == CV::ConstSource::PassObject) {
                    lo = 0, hi = std::min<u32>(sb.cb.size, 0xc0);
                }
                if (kind == SpotOcKind::ViewMatrix && hi > lo && std::find(scaled.begin(), scaled.end(), sb.cb.offset) == scaled.end()) {
                    scaled.push_back(sb.cb.offset);
                    // a uniform scale of a whole projective matrix cancels in the perspective divide (r3p9): only the first float of each 16-byte row is
                    // scaled, which scales one axis (input x or output x) whichever the storage order
                    for (u32 off = lo; off + 4 <= hi; off += 16) {
                        float f;
                        std::memcpy(&f, bytes + off, 4);
                        f *= 1.02f;
                        std::memcpy(bytes + off, &f, 4);
                    }
                    ++changed;
                    if (is_view_cb) {
                        ++changed_view_cb;
                    } else if (blk.source == CV::ConstSource::PassObject) {
                        ++changed_object;
                    }
                } else if (kind == SpotOcKind::MaterialN1 && c.alpha_test && (blk.source == CV::ConstSource::Material || blk.source == CV::ConstSource::MaterialSecond)) {
                    std::vector<u8> newer;
                    if (CV::OtherMaterialBytes(blk.owner, blk.source == CV::ConstSource::Material ? 0 : 1, blk.epoch, true, newer) && newer.size() == sb.cb.size &&
                        newer != blk.bytes) {
                        std::memcpy(bytes, newer.data(), newer.size());
                        ++changed;
                    }
                }
            }
            draws->push_back(std::move(d));
        }
        if (kind == SpotOcKind::ViewMatrix) {
            census.emplace("perturbed_blocks:view_cb", changed_view_cb);
            census.emplace("perturbed_blocks:per_object", changed_object);
        }
        if (!census.empty()) {
            std::scoped_lock lock{SVS().mutex};
            for (const auto& [k, n] : census) {
                SVS().oc_view_cb_slots[k] += n;
            }
        }
        if (changed == 0) {
            why = kind == SpotOcKind::ViewMatrix ? (matrix_slot != ~0u ? "no_draw_binds_vs_slot" : in.view_cb_object == 0 ? "view_cb_unknown" : "no_draw_binds_view_cb")
                                                 : "no_alpha_tested_caster_with_newer_version";
            return false;
        }
        task.view_oc_draws = std::move(draws);
        return true;
    }
    case SpotOcKind::Swap:
        why = "swap_retired";
        return false;
    default:
        return false;
    }
}

/// Outcheck: the slot's depth view saved before the legacy run (sampled: the first 8, then 1 in TLG_C8_OUTCHECK_EVERY). Null: not checked.
Core::Vkb::Stream::Outcheck::Check* SpotViewOutcheckBegin(ParTask& task, bool& control) {
    namespace G = Core::Vkb::Graphics;
    namespace O = Core::Vkb::Stream::Outcheck;
    namespace CVf = Core::C8::Verify;
    SpotViewState& sv = SVS();
    const C8OutcheckConfig& cfg = C8OC();
    task.view_oc_vctl = CVf::SpotControl::None;
    task.view_oc_keep_legacy = false;
    const CVf::SpotDecision& vd = task.view_verify; // (decided at the kick: KickDecide)
    const u64 seen = sv.oc_seen.fetch_add(1, std::memory_order_relaxed);
    const u32 slot = task.view_plan->slot;
    const bool vwant = vd.want; // (C8v: downstream / final-image frames force the sampling; decided at the kick)
    (void)slot;
    if (!vwant && seen >= 8 && seen % cfg.every != 0) {
        return nullptr;
    }
    const Core::C8::View::ViewPlan& plan = *task.view_plan;
    for (const auto& pd : plan.draws) {
        G::NativeWhy w{};
        if (!G::CanDrawNative(pd.desc, &w)) {
            O::Skip(C8WhyName(w));
            if (vwant) {
                CVf::LegacySlotSkippedFor(vd, C8WhyName(w));
            }
            return nullptr;
        }
    }
    if (plan.dsv.object == 0) {
        O::Skip("no_depth_target");
        if (vwant) {
            CVf::LegacySlotSkippedFor(vd, "no_depth_target");
        }
        return nullptr;
    }
    const std::array<O::Target, 1> targets = {O::Target{.view_id = plan.dsv.id, .depth = true}};
    const u64 k = sv.oc_sampled.fetch_add(1, std::memory_order_relaxed);
    // the control of this check (r3p8, review H3): every 4th sampled check with TLG_C8_OUTCHECK_CONTROL; a C8v verify frame decides its own instead
    SpotOcKind kind = SpotOcKind::None;
    if ((cfg.control || cfg.swap || cfg.material) && k % 4 == 3) {
        kind = cfg.swap ? SpotOcKind::Swap : cfg.material ? SpotOcKind::MaterialN1 : cfg.control_kind == '2' ? SpotOcKind::DropAll
               : cfg.control_kind == '3' ? SpotOcKind::RemoveCaster : cfg.control_kind == '1' ? SpotOcKind::ViewMatrix : SpotOcKind::None;
    }
    const CVf::SpotControl vctl = vd.control;
    if (vwant) {
        kind = vctl == CVf::SpotControl::RemoveCaster ? SpotOcKind::RemoveCaster : SpotOcKind::None;
        task.view_oc_vctl = vctl;
    }
    control = false;
    task.view_oc_kind = 0;
    if (kind != SpotOcKind::None) {
        const char* na = nullptr;
        if (SpotViewPrepareControl(task, kind, na)) {
            control = true; // (every control that changes the native unit sets Meta.control)
            task.view_oc_kind = static_cast<u8>(kind);
            sv.oc_kind_applied[static_cast<size_t>(kind)].fetch_add(1, std::memory_order_relaxed);
        } else {
            sv.oc_kind_not_applicable[static_cast<size_t>(kind)].fetch_add(1, std::memory_order_relaxed); // (the check runs as a normal one)
            std::scoped_lock lock{sv.mutex};
            sv.oc_not_applicable_why[na != nullptr ? na : "unknown"] += 1;
            if (vwant) {
                task.view_oc_vctl = CVf::SpotControl::None;
            }
        }
    }
    task.view_oc_verify_frame = vwant;
    // (r3p6) a check forced by a C8v frame is reported under its own view key (0x20000 | 0x40000 | slot), apart from the regular sampled checks, so a
    // difference that only appears with TLG_C8_VERIFY on is attributable to those frames; every control applied to the slot sets Meta.control
    O::Meta meta{.frame = Core::DebugServer::PresentCount(), .view = 0x20000u | (vwant ? 0x40000u : 0u) | plan.slot, .seq = plan.version.seq, .control = control};
    meta.keep_reference = vd.keep_legacy;
    task.view_oc_keep_legacy = meta.keep_reference;
    const char* why = nullptr;
    O::Check* check = O::Begin(std::span<const O::Target>{targets.data(), targets.size()}, meta, why);
    if (check != nullptr) { // r3m3: which clear preceded this check's S0
        std::scoped_lock lock{OCS().m};
        OCS().checked[plan.version.seq] = task.own_clear;
        while (OCS().checked.size() > 256) {
            OCS().checked.erase(OCS().checked.begin());
        }
    }
    if (check != nullptr && vwant && !CVf::AttachToCheck(vd, check)) {
        CVf::PreSlotFor(vd, plan.dsv.id); // main r3m1: the slot before any draw of the unit (the snapshot capture only)
    }
    if (check == nullptr && vwant) {
        CVf::LegacySlotSkippedFor(vd, why != nullptr ? why : "begin_refused");
    }
    return check;
}
/// Outcheck, after the legacy run: R, the save back, the plan's draws (DrawNativeEx; a control drops them all or draws them into the other slot), N
void SpotViewOutcheckNative(const ParTask& task, Core::Vkb::Stream::Outcheck::Check* check, bool control, const SpotViewVerifyNote& vnote) {
    namespace G = Core::Vkb::Graphics;
    namespace O = Core::Vkb::Stream::Outcheck;
    namespace CVf = Core::C8::Verify;
    SpotViewState& sv = SVS();
    // C8v: the legacy output of the slot, snapshotted for the downstream check, before Reference puts the saved state back
    CVf::LegacySlotDoneFor(task.view_verify, task.view_plan->dsv.id); // (fills the kick's reservation in this worker's placeholder)
    O::Reference(check);
    const SpotOcKind kind = control ? static_cast<SpotOcKind>(task.view_oc_kind) : SpotOcKind::None;
    const bool drop_all = kind == SpotOcKind::DropAll;
    const bool swap = false; // (retired: review H3)
    const u32 removed = kind == SpotOcKind::RemoveCaster && task.view_oc_removed >= 0 ? static_cast<u32>(task.view_oc_removed) : ~0u;
    const std::vector<Core::Vkb::Graphics::DrawDesc>* changed =
        (kind == SpotOcKind::ViewMatrix || kind == SpotOcKind::MaterialN1) && task.view_oc_draws != nullptr ? task.view_oc_draws.get() : nullptr;
    sv.oc_controls.fetch_add(control ? 1 : 0, std::memory_order_relaxed);
    const G::Site site{.ghidra = SpotIndexedSite, .family = static_cast<u8>(Core::C8::Pass::Spot)};
    u32 emitted = 0;
    bool failed = false;
    for (u32 i = 0; i < task.view_plan->draws.size(); ++i) {
        const auto& pd = task.view_plan->draws[i];
        if (drop_all) {
            break;
        }
        if (i == removed) {
            continue; // (RemoveCaster control)
        }
        const G::DrawResult r = G::DrawNativeEx(changed != nullptr && i < changed->size() ? (*changed)[i] : pd.desc, site);
        if (r.outcome != G::DrawOutcome::Recorded) {
            failed = true;
            break;
        }
        ++emitted;
    }
    sv.oc_native_draws.fetch_add(emitted, std::memory_order_relaxed);
    if (failed) {
        sv.oc_aborted.fetch_add(1, std::memory_order_relaxed);
        CVf::LegacySlotSkippedFor(task.view_verify, emitted == 0 ? "native_refused_at_draw" : "native_failed"); // main r3.1: no native end: not a check
        O::Abort(check, emitted == 0 ? "native_refused_at_draw" : "native_failed");
        return;
    }
    sv.oc_finished.fetch_add(1, std::memory_order_relaxed);
    // the instance log: what this check must be read with (join on the stream outcheck's first_differences "instance" = Meta.seq). A raw difference on an
    // instance whose verify found material_n1 draws (alpha-tested casters can change depth through their material constants) is the known legacy N+1
    // race, not a native error; one with no control, no verify difference and no removed draw is unexplained.
    {
        std::scoped_lock lock{sv.mutex};
        sv.oc_instances.push_back({{"instance", task.view_plan->version.seq}, {"meta_control", control}, {"verify_frame", task.view_oc_verify_frame},
                                   {"control_kind", SpotOcKindNames[static_cast<size_t>(kind)]},
                                   {"verify_control", task.view_oc_vctl == CVf::SpotControl::RemoveCaster ? "remove_caster" : "none"},
                                   {"removed_draw", removed == ~0u ? -1 : static_cast<s64>(removed)}, {"drop_all", drop_all}, {"swap", swap},
                                   {"keep_legacy", task.view_oc_keep_legacy}, {"emitted", emitted}, {"verify_paired", vnote.done},
                                   {"verify_material_n1", vnote.material_n1}, {"verify_material_n1_alpha_tested", vnote.material_n1_alpha},
                                   {"accepted_deviation", {{"material_n1_version", vnote.material_n1}}}, // (owner decision 15 Dec 2026: not a failure)
                                   {"verify_other_diffs", vnote.other_diffs}, {"verify_failures", vnote.other_diffs}});
        while (sv.oc_instances.size() > 256) {
            sv.oc_instances.pop_front();
        }
    }
    CVf::NativeSlotDoneFor(task.view_verify, task.view_plan->dsv.id); // main r3m1: the slot as the native unit drew it (before Finish: a control check restores R)
    O::Finish(check);
    CVf::FinalSampleTakenFor(task.view_verify);
}

nlohmann::json SpotViewReport() {
    namespace Gr = Core::C8::Graph;
    SpotViewState& sv = SVS();
    const auto v = [](const std::atomic<u64>& a) { return a.load(std::memory_order_relaxed); };
    nlohmann::json clear_check = nlohmann::json::object();
    {
        std::map<u64, u64> own_h, eng_h; // hash -> count
        u64 missing = 0;
        std::scoped_lock lock{OCS().m};
        for (const auto& [seq, own] : OCS().checked) {
            u64 h = 0;
            bool found = false;
            for (const u32 view : {0x20000u, 0x60000u}) { // (the slot check's key: regular, or a verify frame's)
                found = found || Core::Vkb::Stream::Outcheck::OutcheckS0Hash(view, seq, h);
            }
            if (!found) {
                ++missing;
                continue;
            }
            ++(own ? own_h : eng_h)[h];
        }
        u64 own_n = 0, eng_n = 0;
        for (const auto& [h, n] : own_h) {
            own_n += n;
        }
        for (const auto& [h, n] : eng_h) {
            eng_n += n;
        }
        clear_check = {{"own_clear_checks", own_n}, {"own_clear_distinct_s0", own_h.size()}, {"engine_clear_checks", eng_n},
                       {"engine_clear_distinct_s0", eng_h.size()}, {"s0_identical_single_value", own_h.size() == 1 && eng_h.size() == 1 && own_h.begin()->first == eng_h.begin()->first},
                       {"s0_not_found", missing}};
    }
    const nlohmann::json own_clear = {{"clear_validation", clear_check}, {"armed", v(OCS().armed)}, {"handed_to_task", v(OCS().handed_to_task)}, {"worker_cleared", v(OCS().worker)},
                                      {"worker_refused_must_be_0", v(OCS().worker_refused)}, {"render_thread_cleared", v(OCS().render_thread)},
                                      {"render_thread_refused_must_be_0", v(OCS().render_thread_refused)}, {"lost_must_be_0", v(OCS().lost)}};
    nlohmann::json declare_refused = nlohmann::json::object(), record = nlohmann::json::object();
    for (u32 i = 0; i < sv.declare_refused.size(); ++i) {
        if (v(sv.declare_refused[i]) != 0) {
            declare_refused[Gr::RefusalName(static_cast<Gr::Refusal>(i))] = v(sv.declare_refused[i]);
        }
    }
    for (u32 i = 0; i < sv.record.size(); ++i) {
        if (v(sv.record[i]) != 0) {
            record[Gr::StatusName(static_cast<Gr::RecordStatus>(i))] = v(sv.record[i]);
        }
    }
    nlohmann::json samples = nlohmann::json::array();
    {
        std::scoped_lock lock{sv.mutex};
        for (const auto& j : sv.samples) {
            samples.push_back(j);
        }
    }
    return {{"on", Core::C8::View::On()}, {"own_clear", own_clear},
            {"kick", {{"kicks", v(sv.kicks)}, {"cached_or_border", v(sv.cached_or_border)}, {"scan_declined", v(sv.scan_declined)}, {"no_frame_data", v(sv.no_frame_data)}, {"published", v(sv.published)},
                      {"refused_publish", v(sv.refused_publish)}, {"empty", v(sv.empty)}, {"build_failed", v(sv.build_failed)},
                      {"builder_guest_reads_must_be_0", v(sv.builder_guest_reads)}, {"declared", v(sv.declared)}, {"declare_refused", declare_refused}}},
            {"pilot", {{"admit_refused", v(sv.admit_refused)}, {"not_ready", v(sv.not_ready)}, {"assigned_other", v(sv.assigned_other)}, {"record", record},
                       {"committed_draws", v(sv.committed_draws)}, {"fallback_legacy", v(sv.fallback_legacy)}, {"partial_tail_omitted", v(sv.partial_tail_omitted)},
                       {"recorder_guest_reads_must_be_0", v(sv.recorder_guest_reads)}, {"scopes_with_reads", v(sv.scopes_with_reads)},
                       {"worker_choice", {{"assigned_at_kick", v(sv.assigned_at_kick)}, {"requeued_to_chosen", v(sv.requeued_to_chosen)},
                                          {"recorded_on_chosen", v(sv.recorded_on_chosen)}, {"assigned_other_must_be_0", v(sv.assigned_other)},
                                          {"assigned_to", {v(sv.assigned_to[0]), v(sv.assigned_to[1]), v(sv.assigned_to[2]), v(sv.assigned_to[3])}},
                                          {"committed_by", {v(sv.recorded_by[0]), v(sv.recorded_by[1]), v(sv.recorded_by[2]), v(sv.recorded_by[3])}}}},
                       {"delayed_worker", {{"flips_wanted", SpotViewDelayFlips()}, {"units", v(sv.delay_units)}, {"flips_held", v(sv.delay_flips)},
                                           {"material_epochs_advanced", v(sv.delay_epochs)}, {"timeouts", v(sv.delay_timeouts)},
                                           {"plan_hash_equal", v(sv.delay_plan_equal)}, {"plan_hash_differs_must_be_0", v(sv.delay_plan_differs)},
                                           {"input_hash_equal", v(sv.delay_input_equal)}, {"input_hash_differs_must_be_0", v(sv.delay_input_differs)},
                                           {"stale_refused", v(sv.delay_refused_stale)}, {"admitted_still_current", v(sv.delay_admitted_still_current)},
                                           {"units_epoch_advanced", v(sv.delay_units_epoch_advanced)}, {"queue_full_dropped", v(sv.delay_dropped)},
                                           {"late_shadow_recording",
                                            {{"units", v(sv.late_units)}, {"records_equal", v(sv.late_records_equal)}, {"records_differ", v(sv.late_records_differ)},
                                             {"differ_by_field", [&] { std::scoped_lock lock{sv.mutex}; return nlohmann::json(sv.late_diff_fields); }()},
                                             {"stage_unavailable", v(sv.late_stage_unavailable)}, {"stage_recorded", v(sv.late_stage_recorded)},
                                             {"stage_rejected", v(sv.late_stage_rejected)}, {"stage_dropped", v(sv.late_stage_dropped)},
                                             {"stage_rejected_why", [&] { std::scoped_lock lock{sv.mutex}; return nlohmann::json(sv.late_rejected_why); }()},
                                             {"stage_jobs_discarded", v(sv.late_stage_jobs_discarded)}}},
                                           {"pending", [] { std::scoped_lock lock{SVDQ().m}; return SVDQ().pending.size(); }()}}}}},
            // (r3p13) also here, not only in /c8_bench spot_view: the port handles, the AO consumer's target census, the group publish under the guest ring
            {"port_handles", [&] {
                 std::scoped_lock lock{sv.mutex};
                 return nlohmann::json{{"on", Core::Vkb::Graphics::PortHandlesOn()}, {"units", v(sv.port_units)}, {"draws_resolved", v(sv.port_resolved)},
                                       {"draws_refused", v(sv.port_refused)}, {"refused_why", sv.port_refused_why}, {"objects_copied", v(sv.port_objects)},
                                       {"resolver_guest_reads", v(sv.port_resolver_reads)}, {"resolve_ns", v(sv.port_resolve_ns)}};
             }()},
            {"ao_downstream", {{"calls", v(sv.ao_calls)}, {"target_uav", v(sv.ao_target_uav)}, {"target_srv", v(sv.ao_target_srv)},
                               {"uav_not_2d", v(sv.ao_uav_not_2d)}, {"srv_not_2d", v(sv.ao_srv_not_2d)}, {"uav_unknown", v(sv.ao_uav_unknown)},
                               {"srv_unknown", v(sv.ao_srv_unknown)}, {"same_image", v(sv.ao_same_image)},
                               {"last_uav", {{"vk_image_type", v(sv.ao_uav_type)}, {"layers", v(sv.ao_uav_layers)}, {"levels", v(sv.ao_uav_levels)},
                                             {"depth", v(sv.ao_uav_depth)}}},
                               {"last_srv", {{"vk_image_type", v(sv.ao_srv_type)}, {"layers", v(sv.ao_srv_layers)}, {"levels", v(sv.ao_srv_levels)}}}}},
            {"ao_edge", AoEdgeReport()},
            {"group_publish", {{"groups_published_engine_frame_ring", c_par_group_publish.load()}, {"groups_published_guest_ring", c_par_group_guest.load()},
                               {"guest_ring", Core::Vkb::GuestRing::Report()}}},
            {"verify", {{"views", v(sv.verify_views)}, {"equal", v(sv.verify_equal)}, {"mismatched", v(sv.verify_mismatched)},
                        {"describe_refused_why", [&] { std::scoped_lock lock{sv.mutex}; return nlohmann::json(sv.describe_refused_why); }()},
                        {"reference_faulted", v(sv.verify_reference_faulted)}, {"describe_refused", v(sv.verify_describe_refused)},
                        {"ref_draws", v(sv.verify_ref_draws)}, {"cand_draws", v(sv.verify_cand_draws)}, {"set_equal", v(sv.verify_set_equal)},
                        {"set_differs", v(sv.verify_set_differs)}, {"only_ref", v(sv.verify_only_ref)}, {"only_cand", v(sv.verify_only_cand)},
                        {"culled_size_mismatch", v(sv.culled_size_mismatch)}, {"paired_draws", v(sv.paired_draws)}, {"pairing_failed", v(sv.pairing_failed)},
                        {"plan_only_draws", {{"legacy_draw_refused", v(sv.extra_cand_legacy_draw_refused)}, {"legacy_not_issued", v(sv.extra_cand_legacy_not_issued)},
                                             {"visibility_live", v(sv.extra_cand_visibility_live)}}},
                        {"reference_only_draws_plan_missing", v(sv.extra_ref_plan_missing)},
                        {"material_version_census", {{"draws_checked", v(sv.material_draws_checked)}, {"same_as_plan", v(sv.material_same)},
                                                     {"reference_bound_newer_version", v(sv.material_ref_newer)}, {"reference_other", v(sv.material_ref_other)}}},
                        // owner decision (15 Dec 2026), quoted: "Keep the frame's own published material version." material_n1_version stays a raw difference
                        // and is classified as an accepted deviation: such views count in equal_with_accepted_deviation, not in mismatched
                        {"equal_with_accepted_deviation", v(sv.verify_equal_accepted_deviation)},
                        {"accepted_deviation", {{"material_n1_version", v(sv.diff_material_n1)},
                                                {"owner_decision", "Keep the frame's own published material version."},
                                                {"only_class", "a (the newer version was filled after the publication, or inside a later SceneDraw)"}}},
                        {"material_n1_publication_boundary",
                         [&] {
                             nlohmann::json j = nlohmann::json::object();
                             for (u32 i = 1; i < static_cast<u32>(Core::C8::View::N1Class::Count); ++i) {
                                 j[Core::C8::View::N1ClassName(static_cast<Core::C8::View::N1Class>(i))] = v(sv.n1_by_class[i]);
                             }
                             j["draws_b_boundary_mismatch"] = v(sv.diff_material_n1_boundary);
                             j["draws_c_unclear_mismatch"] = v(sv.diff_material_n1_unclear);
                             std::scoped_lock lock{sv.mutex};
                             j["samples"] = sv.n1_samples;
                             j["store"] = Core::C8::View::MaterialBoundaryReport();
                             return j;
                         }()},
                        {"diff_views", [&] { std::scoped_lock lock{sv.mutex}; return nlohmann::json(sv.diff_views); }()},
                        {"seal_check", {{"units", v(sv.seal_units)}, {"blocks", v(sv.seal_blocks)}, {"mismatch_must_be_0", v(sv.seal_mismatch)},
                                        {"late_units", v(sv.seal_late_units)}, {"late_mismatch_must_be_0", v(sv.seal_late_mismatch)}}},
                        {"raw_differences", {{"material_n1_version", v(sv.diff_material_n1)}, {"material_other", v(sv.diff_material_other)},
                                             {"per_object", v(sv.diff_per_object)}, {"group", v(sv.diff_group)}, {"resource_set", v(sv.diff_resource_set)},
                                             {"inherited", v(sv.diff_inherited)}, {"structure", v(sv.diff_structure)},
                                             {"material_n1_b_boundary", v(sv.diff_material_n1_boundary)}, {"material_n1_c_unclear", v(sv.diff_material_n1_unclear)},
                                             {"candidate_not_describable_yet", v(sv.diff_describe_refused)}}},
                        {"samples", samples}}},
            {"outcheck_instances", [&] { std::scoped_lock lock{sv.mutex}; return nlohmann::json(std::vector<nlohmann::json>(sv.oc_instances.begin(), sv.oc_instances.end())); }()},
            {"coverage", // (review M1: quote coverage from committed / checked, never from published)
             {{"published_nonempty", v(sv.published_nonempty)}, {"declared", v(sv.declared)},
              {"committed", v(sv.record[static_cast<size_t>(Gr::RecordStatus::Committed)])}, {"checked_verify_paired", v(sv.checked_views)},
              {"checked_outcheck_finished", v(sv.oc_finished)}, {"partial_effects_applied", v(sv.partial_effects_applied)},
              {"reference", "the port's legacy generator (Generate) under the reference sink, not the original game loop"}}},
            {"verify_negatives", [&] { // (review M2: TLG_C8_VIEW_NEGATIVES=1; each mutation must be caught by the real comparator)
                 nlohmann::json j = {{"on", SpotViewNegativesOn()}, {"baseline_equal", v(sv.neg_baseline_equal)},
                                     {"baseline_differs_skipped", v(sv.neg_baseline_differs)}};
                 for (size_t i = 0; i < std::size(SpotNegNames); ++i) {
                     j[SpotNegNames[i]] = {{"caught", v(sv.neg_caught[i])}, {"missed_must_be_0", v(sv.neg_missed[i])}, {"not_applicable", v(sv.neg_not_applicable[i])}};
                 }
                 std::scoped_lock lock{sv.mutex};
                 j["not_applicable_why"] = sv.neg_na_why;
                 return j;
             }()},
            {"outcheck_controls", [&] {
                 nlohmann::json j = nlohmann::json::object();
                 for (size_t i = 1; i < static_cast<size_t>(SpotOcKind::Count); ++i) {
                     j[SpotOcKindNames[i]] = {{"applied", v(sv.oc_kind_applied[i])}, {"not_applicable", v(sv.oc_kind_not_applicable[i])}};
                 }
                 std::scoped_lock lock{sv.mutex};
                 j["not_applicable_why"] = sv.oc_not_applicable_why;
                 j["view_matrix_cb_census"] = sv.oc_view_cb_slots; // (r3p9) per matrix control: the CB slots draws bind ("vs:<slot>:<source>[:view_cb]")
                 j["view_matrix_target_slot"] = SpotOcMatrixSlot() == ~0u ? nlohmann::json("view_cb_object") : nlohmann::json(SpotOcMatrixSlot());
                 return j;
             }()},
            {"outcheck", {{"seen", v(sv.oc_seen)}, {"sampled", v(sv.oc_sampled)}, {"controls", v(sv.oc_controls)}, {"swap_controls", v(sv.oc_swap)},
                          {"native_draws", v(sv.oc_native_draws)}, {"finished", v(sv.oc_finished)}, {"aborted", v(sv.oc_aborted)}}},
            {"view", Core::C8::View::Report()}};
}

/// /c8_bench "spot_view" (c8w-bench.md): the S1 view's counters the paired benchmark needs, compact (cumulative; the harness takes differences)
nlohmann::json SpotViewBenchSection() {
    namespace Gr = Core::C8::Graph;
    SpotViewState& sv = SVS();
    const auto v = [](const std::atomic<u64>& a) { return a.load(std::memory_order_relaxed); };
    return {{"kicks", v(sv.kicks)}, {"published", v(sv.published)}, {"declared", v(sv.declared)},
            {"committed", v(sv.record[static_cast<size_t>(Gr::RecordStatus::Committed)])}, {"committed_draws", v(sv.committed_draws)},
            {"fallbacks", {{"cached_or_border", v(sv.cached_or_border)}, {"scan_declined", v(sv.scan_declined)}, {"no_frame_data", v(sv.no_frame_data)},
                           {"refused_publish", v(sv.refused_publish)}, {"empty", v(sv.empty)}, {"build_failed", v(sv.build_failed)},
                           {"admit_refused", v(sv.admit_refused)}, {"not_ready", v(sv.not_ready)}, {"fallback_legacy", v(sv.fallback_legacy)}}},
            {"guest_reads", v(sv.builder_guest_reads) + v(sv.recorder_guest_reads)},
            // (r3p9) the plan's build and declaration moved to the worker: their cost there (the bench phases kick_build / kick_declare stay 0)
            {"recipe_sim", RecipeSimReport()}, {"worker", {{"split_resolves", v(sv.split_resolves)}, {"builds", v(sv.worker_builds)}, {"build_ns", v(sv.worker_build_ns)}, {"declare_ns", v(sv.worker_declare_ns)},
                        {"requeued_to_chosen", v(sv.requeued_to_chosen)}, {"declared_and_kept", v(sv.declare_self_preferred)}}},
            {"cost", Core::C8::View::Report()["cost"]},
            {"port_handles", [&] {
                 std::scoped_lock lock{sv.mutex};
                 return nlohmann::json{{"on", Core::Vkb::Graphics::PortHandlesOn()}, {"units", v(sv.port_units)}, {"draws_resolved", v(sv.port_resolved)},
                                       {"draws_refused", v(sv.port_refused)}, {"refused_why", sv.port_refused_why}, {"objects_copied", v(sv.port_objects)},
                                       {"resolver_guest_reads", v(sv.port_resolver_reads)}, {"resolve_ns", v(sv.port_resolve_ns)}};
             }()},
            {"ao_downstream", {{"calls", v(sv.ao_calls)}, {"target_uav", v(sv.ao_target_uav)}, {"target_srv", v(sv.ao_target_srv)},
                               {"uav_not_2d", v(sv.ao_uav_not_2d)}, {"srv_not_2d", v(sv.ao_srv_not_2d)}, {"uav_unknown", v(sv.ao_uav_unknown)},
                               {"srv_unknown", v(sv.ao_srv_unknown)}, {"same_image", v(sv.ao_same_image)},
                               {"last_uav", {{"vk_image_type", v(sv.ao_uav_type)}, {"layers", v(sv.ao_uav_layers)}, {"levels", v(sv.ao_uav_levels)},
                                             {"depth", v(sv.ao_uav_depth)}}},
                               {"last_srv", {{"vk_image_type", v(sv.ao_srv_type)}, {"layers", v(sv.ao_srv_layers)}, {"levels", v(sv.ao_srv_levels)}}}}}}; // (r3p10: publication / build sub-phases, CB slots kept and skipped)
}

/// exp-shadow-scene S7: the shadow scene's own pass into the slot. False: nothing was submitted
bool OwnShadowDrawIn(const Core::ShadowOwn::PassIn& in) {
    Core::ShadowOwn::Drawn drawn;
    if (in.dsv_view == 0 || !Core::ShadowOwn::Draw(in, drawn)) {
        return false;
    }
    PS().pend_draws.fetch_add(drawn.draws, std::memory_order_relaxed); // (the device's draw counters, as the original's: E1)
    PS().pend_triangles.fetch_add(drawn.triangles, std::memory_order_relaxed);
    return true;
}
/// What ours takes from the pass: the context (or its copy) and the render device (or its copy) at the hand-over
void OwnShadowInputs(Core::ShadowOwn::PassIn& in, u64 ctx, u64 rd) {
    struct A {
        Core::ShadowOwn::PassIn& in;
        u64 ctx, rd;
    } a{in, ctx, rd};
    (void)NativeDraw::GuardedCall([](void* p) {
        auto* a = static_cast<A*>(p);
        const u64 dsv = R<u64>(a->ctx + 0x44d0); // (the context's depth stencil view)
        a->in.sampler_object = R<u64>(a->ctx + 0x1e28), a->in.second_reference = R<float>(a->rd + 0x2910 + 0x1a0), a->in.dsv_view = dsv != 0 ? R<u64>(dsv + 0x10) : 0;
    }, &a);
}
/// The pass from its copies (handed over as the game's). False: the caller draws the view as before
bool OwnShadowDraw(const ParTask& task, Core::Vkb::Stream::Outcheck::Check** packed_probe = nullptr, u32 count = 1,
                   const std::vector<ShadowOwn::MissingDraw>* missing = nullptr,
                   const std::vector<ShadowOwn::BoundVersion>* versions = nullptr) {
    ParState& ps = PS();
    Core::ShadowOwn::PassIn in{.view_type = task.view, .leave_one_out = task.view_verify.want && task.view_verify.control == Core::C8::Verify::SpotControl::RemoveCaster};
    struct A { u64 desc, frame_view; } a{ParListFor(task.slot, true), 0};
    if (!NativeDraw::GuardedCall([](void* p) { auto* a = static_cast<A*>(p); a->frame_view = R<u64>(a->desc + 0x28); }, &a)) {
        return false;
    }
    in.frame_view = a.frame_view;
    in.packed_probe = packed_probe;
    in.probe_count = count;
    in.probe_indices = task.own_light == 1 ? 13536 : 49320;
    in.missing=missing;
    in.versions=versions;
    if (missing && task.own_light==1) in.probe_indices=990;
    if (task.view_verify.want) {
        in.check = task.own_seq;
    }
    OwnShadowInputs(in, reinterpret_cast<u64>(ps.snapshots[task.slot].data()), reinterpret_cast<u64>(ps.rd_snapshots[task.slot].data()));
    return OwnShadowDrawIn(in);
}
u64 OwnShadowSlotView(const ParTask& task) {
    struct A { u64 ctx, id; } a{reinterpret_cast<u64>(PS().snapshots[task.slot].data()), 0};
    (void)NativeDraw::GuardedCall([](void* p) { auto* a = static_cast<A*>(p); a->id = R<u64>(R<u64>(a->ctx + 0x44d0) + 0x10); }, &a);
    return a.id;
}
static void PackedRegion(const Core::Vkb::Stream::Outcheck::PlaneView& v) {
    if (v.stencil) return;
    if (v.meta->view == 0x60001 || (v.meta->view >= 0x6f002 && v.meta->view <= 0x6f004)) {
        if (v.width != 2048 || v.height != 2048 || v.layers != 1 || v.texel != 4) return;
        constexpr u32 at = (1052 * 2048 + 1030) * 4;
        u32 ref{}, candidate{};
        std::memcpy(&ref, v.ref + at, 4);
        std::memcpy(&candidate, v.native + at, 4);
        std::fprintf(stderr,"section-depth seq=%llu omitted=%d ref=%08x candidate=%08x exact=%d slot=%u\n",
                     (unsigned long long)v.meta->seq,int(v.meta->control),ref,candidate,int(v.exact_equal),v.meta->control ? u32(v.meta->view-0x6f002) : 0u);
        return;
    }
    const auto c = packed_check::Compare(v.ref, v.native, v.width, v.height, v.layers, v.texel);
    std::fprintf(stderr, "packed-region seq=%llu omitted=%d available=%d inside=%u outside=%u exact=%d\n",
                 (unsigned long long)v.meta->seq, int(v.meta->control), int(c.available),
                 c.inside, c.outside, int(v.exact_equal));
}

void ParWork(ParTask& task, u32 index) {
    if (task.kind == 1) {
        ParWorkG(task, index);
        return;
    }
    if (task.own_taken) { // (what ours cannot draw after all is cleared and counted there)
        if (OwnShadowDrawIn(task.own_in) && task.lighting_frame) task.lighting_frame->Shadow(task.own_light);
        return;
    }
    if (task.own_shadow && !task.view_verify.want && OwnShadowDraw(task)) {
        if (task.lighting_frame) task.lighting_frame->Shadow(task.own_light);
        return;
    }
    struct OriginalTime { // (only with the experiment on: what the same view costs its own path)
        bool on;
        std::chrono::steady_clock::time_point t0{std::chrono::steady_clock::now()};
        ~OriginalTime() {
            if (on) {
                Core::ShadowOwn::NoteOriginal(static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count()));
            }
        }
    } original_time{Core::ShadowOwn::On() && task.view == 1 && !task.own_shadow};
    const Core::ShadowOwn::GameTimer gpu_time{task.kind == 0 && !task.view_verify.want && task.view >= 1 ? task.view - 1 : ~0u};
    // diagnostic (TLG_C8_DIAG_TASK_SLEEP_US=N, default 0): a spotlight (view 1) task sleeps N us before its work: added latency without CPU or power (does the
    // placeholder's latency reach the frame?)
    static const u64 diag_sleep_us = [] { const char* e = std::getenv("TLG_C8_DIAG_TASK_SLEEP_US"); return e != nullptr ? std::strtoull(e, nullptr, 10) : 0ull; }();
    if (diag_sleep_us != 0 && task.view == 1) {
        std::this_thread::sleep_for(std::chrono::microseconds(diag_sleep_us));
    }
    if (task.own_clear) { // milestone 3: the slot's atlas clear, owned by this task: first in its placeholder, before every path that draws the slot
        const Core::Vkb::QueueScope queue{Core::Vkb::GraphicsQueue};
        const bool ok = Core::Vkb::ClearDepthStencil(task.own_clear_view, 1, task.own_clear_depth, 0);
        (ok ? OCS().worker : OCS().worker_refused).fetch_add(1, std::memory_order_relaxed);
    }
    // exp-shadow-scene S7, check mode: the slot as cleared is kept, the game draws (the reference), the slot is put back and ours draws; compared raw, and the
    // light mask is made from both (native_c8_verify)
    Core::Vkb::Stream::Outcheck::Check* own_check = nullptr;
    const u64 own_dsv = task.own_shadow && task.view_verify.want ? OwnShadowSlotView(task) : 0;
    const bool own_control = task.view_verify.control == Core::C8::Verify::SpotControl::RemoveCaster;
    static const int probe_light = [] {
        const char* p = std::getenv("TLG_SHADOW_PACKED_PROBE");
        return p && p[0]=='1' ? 0 : p && p[0]=='2' ? 1 : -1;
    }();
    static const bool trace_sections = [] {
        const char* p=std::getenv("TLG_SHADOW_PACKED_PROBE");
        return p && std::strcmp(p,"2-sections")==0;
    }();
    static const bool trace_missing=[] {
        const char* p=std::getenv("TLG_SHADOW_PACKED_PROBE");
        return p && std::strcmp(p,"unlearned")==0;
    }();
    static const bool trace_versions=[] {
        const char* p=std::getenv("TLG_SHADOW_PACKED_PROBE");
        return p && std::strcmp(p,"versions")==0;
    }();
    const bool trace_packed = trace_versions || trace_missing || (probe_light >= 0 && task.own_light == static_cast<u32>(probe_light));
    if (own_dsv != 0) {
        namespace O = Core::Vkb::Stream::Outcheck;
        const std::array<O::Target, 1> targets = {O::Target{.view_id = own_dsv, .depth = true}};
        O::Meta meta{.frame = Core::DebugServer::PresentCount(), .view = 0x60000u | task.own_light, .seq = task.own_seq, .control = own_control}; // (0x60000: the key native_c8_verify joins on, the first light)
        if (trace_packed && !own_control) meta.tolerant = PackedRegion;
        const char* why = nullptr;
        own_check = O::Begin(std::span<const O::Target>{targets.data(), targets.size()}, meta, why);
        if (own_check == nullptr || !Core::C8::Verify::AttachToCheck(task.view_verify, own_check)) {
            Core::C8::Verify::LegacySlotSkippedFor(task.view_verify, why != nullptr ? why : "not_attached");
        }
    }
    // C8 rev3 (S1 spot view): the pilot records the published plan through the graph; false: the legacy run below takes the whole view (once)
    if (task.view_mode == 2 && task.view_input != nullptr && SpotViewPilot(task, index)) {
        return;
    }
    // (r3p9) verify / outcheck: the plan is built here, on the worker, before the legacy reference run (the kick only published)
    if ((task.view_mode == 1 || task.view_mode == 3) && task.view_input != nullptr && task.view_plan == nullptr) {
        task.view_plan = SpotViewBuild(task, false); // (resolved after the reference run, below)
        if (task.view_plan == nullptr && task.view_mode == 3 && task.view_verify.token != 0) {
            Core::C8::Verify::LegacySlotSkippedFor(task.view_verify, "plan_build_failed"); // (the light mask's reservation is released with a reason)
        }
    }
    ParState& ps = PS();
    State& s = S();
    Plan plan;
    const u64 rd = reinterpret_cast<u64>(ps.rd_snapshots[task.slot].data()); // the render device as the hand-over left it
    ScanArgs scan_args{&plan, rd, ParListFor(task.slot, true), &s.table, true};
    {
        std::scoped_lock lock{s.mutex};
        CacheArgs cache_args{&s, rd};
        (void)NativeDraw::GuardedCall([](void* p) { CheckCacheImpl(*static_cast<CacheArgs*>(p)); }, &cache_args);
        if (!NativeDraw::GuardedCall([](void* p) { ScanImpl(*static_cast<ScanArgs*>(p)); }, &scan_args)) {
            plan.scanned = false;
        }
    }
    if (!plan.scanned) {
        ps.scan_faults.fetch_add(1, std::memory_order_relaxed);
        ps.serial_next[task.view].store(true, std::memory_order_relaxed);
        if (task.own_shadow && task.view_verify.want) {
            Core::C8::Verify::LegacySlotSkippedFor(task.view_verify, "scan_faulted");
            if (own_check != nullptr) {
                Core::Vkb::Stream::Outcheck::Abort(own_check, "scan_faulted");
            }
        }
        if (task.c8_mode != 0) {
            Core::C8::Fallback(Core::C8::Pass::Spot, "scan_faulted");
            Core::C8::NoteCoverage(Core::C8::Pass::Spot, task.c8_kind, 0, false, 0);
        }
        return;
    }
    t_par_lookup_failed = false;
    ParReasons(plan.reasons, task.view);
    // C8c (spot): the candidate is built first, from the same plan and snapshots the legacy run reads (H7: the visibility answers read once, for both)
    namespace CC = Core::C8;
    C8SpotPass& c8p = t_c8_spot;
    const char* c8_why = nullptr;
    bool c8_verify = false;
    if (task.c8_mode != 0) {
        C8SpotVisibility(plan, t_c8_spot_culled);
        const C8SpotInputs in{.ctx = ps.snapshots[task.slot].data(), .rs_object = ps.rs_objects[task.slot].data(), .culled = &t_c8_spot_culled};
        if (!plan.Ok()) {
            c8_why = "generator_declined";
        } else if (!C8BuildSpotGuarded(plan, in, c8p)) {
            c8_why = c8p.reason != nullptr ? c8p.reason : CC::Reason::BuildError;
        }
        if (Core::ShadowCensus::On()) [[unlikely]] {
            if (c8_why == nullptr) {
                C8SpotCensus(task.view, task.slot, task.c8_kind, plan, task.desc, c8p);
            } else {
                Core::ShadowCensus::NoteSpotSkipped(c8_why, task.view, task.c8_kind);
            }
        }
        if (c8_why == nullptr) {
            const u32 v = task.view & 15;
            C8S().view_kind0[v].fetch_add(c8p.kind0, std::memory_order_relaxed);
            C8S().view_kind2[v].fetch_add(c8p.kind2, std::memory_order_relaxed);
            C8S().view_ps_null[v].fetch_add(c8p.ps_null, std::memory_order_relaxed);
        }
        if (c8_why == nullptr && task.c8_mode == 2) {
            // Pilot: the candidate draws into this task's splice (SinkTo is set by the worker main); Generate does not run. A refusal before the first draw:
            // the legacy Generate below takes the whole view, in the same splice.
            u32 emitted = 0;
            s64 emitted_triangles = 0;
            const C8PilotResult result = C8SpotPilot(c8p, c8_why, emitted, emitted_triangles);
            if (result != C8PilotResult::Refused) {
                C8SpotEnd(c8p, emitted); // E2, E3
                // E1: the device counters at the next hand-over; E6: the statistics; the arena size (E4) stays as the legacy path learned it
                ps.pend_draws.fetch_add(emitted, std::memory_order_relaxed);
                ps.pend_triangles.fetch_add(emitted_triangles, std::memory_order_relaxed);
                ps.steps.fetch_add(plan.steps.size(), std::memory_order_relaxed);
                ps.drawn.fetch_add(emitted, std::memory_order_relaxed);
                ps.refused.fetch_add(c8p.refused, std::memory_order_relaxed);
                ps.unlearned.fetch_add(c8p.unlearned, std::memory_order_relaxed);
                ps.rs_fail.fetch_add(c8p.rs_fail, std::memory_order_relaxed);
                ps.group_fail.fetch_add(c8p.group_fail, std::memory_order_relaxed);
                C8S().view_tasks[task.view & 15].fetch_add(1, std::memory_order_relaxed);
                C8S().view_draws[task.view & 15].fetch_add(emitted, std::memory_order_relaxed);
                C8S().view_triangles[task.view & 15].fetch_add(static_cast<u64>(emitted_triangles), std::memory_order_relaxed);
                CC::Count(CC::Pass::Spot, CC::Counter::ViewsEligible);
                CC::Count(CC::Pass::Spot, CC::Counter::DrawsNative, emitted);
                if (result == C8PilotResult::Executed) {
                    CC::Count(CC::Pass::Spot, CC::Counter::ViewsExecutedNative);
                    C8S().kind_native[task.c8_kind & 15].fetch_add(1, std::memory_order_relaxed);
                }
                CC::NoteCoverage(CC::Pass::Spot, task.c8_kind, plan.steps.size(), true, emitted);
                return;
            }
            C8S().refused_pilot.fetch_add(1, std::memory_order_relaxed);
        }
        c8_verify = c8_why == nullptr && task.c8_mode != 2;
        if (!c8_verify) {
            CC::Fallback(CC::Pass::Spot, c8_why != nullptr ? c8_why : CC::Reason::BuildError); // (the legacy worker run below; nothing of the candidate ran)
            CC::NoteCoverage(CC::Pass::Spot, task.c8_kind, plan.steps.size(), false, 0);
        }
    }
    // Verify: the legacy run below is the reference (it draws as today), observed through the backend's sink on this thread; outcheck saves the depth first
    CC::PassRecord c8_ref;
    std::vector<std::pair<u32, u8>> c8_issued;
    bool oc_control = false;
    Core::Vkb::Stream::Outcheck::Check* const oc =
        c8_verify && task.c8_mode == 3 ? C8SpotOutcheckBegin(c8p, task.c8_id, oc_control) : nullptr;
    if (c8_verify) {
        c8_ref.id = task.c8_id;
    }
    // C8 rev3 (S1 spot view): verify / outcheck: the legacy run is the reference, observed through the sink; outcheck saves the slot first
    const bool view_check = (task.view_mode == 1 || task.view_mode == 3) && task.view_input != nullptr && task.view_plan != nullptr;
    CC::PassRecord view_ref;
    std::vector<std::pair<u32, u8>> view_issued;
    bool view_oc_control = false;
    Core::Vkb::Stream::Outcheck::Check* const view_oc = view_check && task.view_mode == 3 ? SpotViewOutcheckBegin(task, view_oc_control) : nullptr;
    if (view_check) {
        view_ref.id = {.pass = CC::Pass::Spot, .image = 0, .epoch = 0, .frame = task.view_input->version.seq, .view = task.view_input->slot, .pass_index = 0};
    }
    struct Args {
        Target t;
        const Plan* plan;
        u64 rd;
        const u8* rs_object;
    } args{};
    Target& t = args.t;
    ParArenaLazy(task); // (C8 owned arena: a native instance's legacy run)
    std::vector<ShadowOwn::MissingDraw> missing;
    std::vector<ShadowOwn::BoundVersion> versions;
    if (trace_packed && own_check && !own_control) {
        t.trace_packed_seq=task.own_seq;
        t.trace_sections=trace_sections;
        t.probe_indices=task.own_light == 1 ? 13536 : 49320;
        if (trace_versions) t.versions=&versions;
        if (trace_versions || trace_missing) {
            t.missing=&missing;
            t.trace_sections=true;
            if (task.own_light==1) t.probe_indices=990;
        }
    }
    ParTarget(t, task, index);
    args.plan = &plan;
    args.rd = rd;
    args.rs_object = ps.rs_objects[task.slot].data();
    if (view_check) {
        if (task.view_culled != nullptr && task.view_culled->size() == plan.steps.size()) {
            t.use_culled = task.view_culled.get(); // (the answers the publication used: H7)
        } else {
            SVS().culled_size_mismatch.fetch_add(1, std::memory_order_relaxed);
        }
        t.c8_ref = &view_ref; // (the observer: per issued draw its plan step and whether the sink took a record; nothing else reads c8_ref here)
        t.c8_issued = &view_issued;
    }
    if (c8_verify) {
        t.use_culled = &t_c8_spot_culled;
        t.c8_ref = &c8_ref;
        t.c8_issued = &c8_issued;
        C8SpotInterleaveBegin(c8p, t_c8_described);
        t_c8_described.ref = &c8_ref, t_c8_described.issued = &c8_issued, t_c8_described.ref_ctx = t.base; // (C8d: engine ranges from one capture)
        t.c8_interleave = &t_c8_described;
        t.c8_pre_draw_fn = &C8SpotPreDraw; // (the material's buffer read at the reference's bind)
    }
    struct SinkScope { // (outside the guarded call: cleared even when the run faults)
        explicit SinkScope(Core::C8::PassRecord* r) : on{r != nullptr} {
            if (on) {
                Core::Vkb::Graphics::SetReferenceSink(r);
            }
        }
        ~SinkScope() {
            if (on) {
                Core::Vkb::Graphics::SetReferenceSink(nullptr);
            }
        }
        bool on;
    };
    bool reference_faulted = false;
    const bool c8_aa = oc != nullptr && C8OC().aa; // (C8d: the A/A control: the snapshot before the reference, for the second legacy run)
    thread_local std::vector<u8> c8_aa_ctx;
    if (c8_aa) {
        c8_aa_ctx.assign(t.base, t.base + ps.snapshots[task.slot].size());
    }
    {
    const SinkScope sink_scope{c8_verify ? &c8_ref : view_check ? &view_ref : nullptr};
    if (!NativeDraw::GuardedCall(
            [](void* p) {
                auto* a = static_cast<Args*>(p);
                // the worker's copies of the resource set's buffer object and of its staging block (renamed / filled per primitive below)
                const u64 rs_buffer = R<u64>(a->rd + 0x2910 + 0xef0);
                if (rs_buffer != 0) {
                    std::memcpy(a->t.rs_clone, a->rs_object, 0x200); // (the object as the hand-over left it)
                    const u32 size = std::min<u32>(R<u32>(reinterpret_cast<u64>(a->rs_object) + 0x180), 4096);
                    std::memcpy(a->t.rs_stage, reinterpret_cast<const void*>(a->rd + 0x2910 + 0xe80), size);
                } else {
                    a->t.rs_clone = nullptr;
                }
                Generate(a->t, *a->plan);
            },
            &args)) {
        ps.worker_faults.fetch_add(1, std::memory_order_relaxed);
        reference_faulted = true;
    }
    }
    const SpotViewLegacy view_legacy{.issued = &view_issued, .refused = t.refused, .rs_fail = t.rs_fail, .group_fail = t.group_fail, .unlearned = t.unlearned,
                                     .worker_steps = static_cast<u32>(plan.steps.size()), .shared_culled = t.use_culled != nullptr};
    ParDone(t, task, plan.steps.size());
    if (task.own_shadow && task.view_verify.want) { // exp-shadow-scene S7, check: the game's slot is the reference; ours over the slot as it was cleared
        namespace O = Core::Vkb::Stream::Outcheck;
        Core::Vkb::Graphics::FlushBatch(); // (the game's last draws go into the stream before the copy)
        O::Check* extra[3]{};
        const u32 probes = trace_sections && trace_packed ? 3 : 1;
        for (u32 slot=0; slot<probes; ++slot) if (trace_packed && own_check && !reference_faulted && !own_control &&
            (trace_versions || plan.steps.size()>200)) {
            // R is still in the slot. Take a second copy, independent of
            // the normal R vs N comparison, for an omission control only.
            const std::array<O::Target,1> target{O::Target{.view_id=own_dsv,.depth=true}};
            O::Meta meta{.frame=Core::DebugServer::PresentCount(),.view=0x6f001u + task.own_light + slot,
                         .seq=task.own_seq,.control=true,.tolerant=[](const O::PlaneView& v){
                PackedRegion(v);
                if (!v.stencil) std::fprintf(stderr,"packed-probe seq=%llu equal_without=%d view=%x\n",
                    (unsigned long long)v.meta->seq,int(v.exact_equal),unsigned(v.meta->view));
            },.keep_reference=true};
            const char* why=nullptr;
            extra[slot]=O::Begin(target,meta,why);
            if (extra[slot]) O::Reference(extra[slot]);
            else std::fprintf(stderr,"packed-probe unavailable %s\n",why?why:"unknown");
        }
        if (own_check != nullptr) {
            O::Reference(own_check);
        }
        if (t.missing) std::fprintf(stderr,"unlearned-pass light=%u seq=%llu total=%u named=%zu\n",
            task.own_light,(unsigned long long)task.own_seq,t.unlearned,missing.size());
        const bool complete=!t.missing || missing.size()==t.unlearned;
        const bool drew = OwnShadowDraw(task, trace_packed && complete ? extra : nullptr,probes,t.missing,t.versions);
        for (auto* check : extra) if (check) O::Abort(check,"no unique packed draw");
        if (own_check != nullptr) {
            if (drew && !reference_faulted) {
                Core::C8::Verify::NativeSlotDoneFor(task.view_verify, own_dsv);
                O::Finish(own_check);
            } else {
                Core::C8::Verify::LegacySlotSkippedFor(task.view_verify, drew ? "reference_faulted" : "own_pass_refused");
                O::Abort(own_check, drew ? "reference_faulted" : "own_pass_refused");
            }
        }
    }
    if (view_check) {
        SpotViewVerifyNote vnote;
        if (task.view_plan != nullptr) {
            SpotViewResolve(*task.view_plan); // (r3p13: after the reference; before the outcheck's native run, which records through the handles)
        }
        SpotViewVerifyDone(task, view_ref, reference_faulted, view_legacy, &vnote);
        if (view_oc != nullptr) {
            if (reference_faulted) {
                Core::C8::Verify::LegacySlotSkippedFor(task.view_verify, "reference_faulted");
                Core::Vkb::Stream::Outcheck::Abort(view_oc, "reference_faulted");
            } else {
                SpotViewOutcheckNative(task, view_oc, view_oc_control, vnote);
            }
        }
    }
    Core::Vkb::Stream::Outcheck::Check* oc_native = oc;
    if (c8_aa && !reference_faulted) {
        oc_native = nullptr;
        C8OutcheckAA(oc, task, index, t, c8_aa_ctx, [&](Target& t2) {
            Args a2{};
            a2.t = std::move(t2);
            a2.plan = &plan;
            a2.rd = rd;
            a2.rs_object = ps.rs_objects[task.slot].data();
            const bool ok = NativeDraw::GuardedCall(
                [](void* p) {
                    auto* a = static_cast<Args*>(p);
                    if (R<u64>(a->rd + 0x2910 + 0xef0) != 0) {
                        std::memcpy(a->t.rs_clone, a->rs_object, 0x200);
                        const u32 size = std::min<u32>(R<u32>(reinterpret_cast<u64>(a->rs_object) + 0x180), 4096);
                        std::memcpy(a->t.rs_stage, reinterpret_cast<const void*>(a->rd + 0x2910 + 0xe80), size);
                    } else {
                        a->t.rs_clone = nullptr;
                    }
                    Generate(a->t, *a->plan);
                },
                &a2);
            t2 = std::move(a2.t);
            return ok;
        });
    }
    if (c8_verify) {
        C8SpotVerifyDone(task, plan, c8p, t, c8_ref, c8_issued, reference_faulted, oc_native, oc_control);
        if ((Core::ShadowLive::On() || Core::ShadowCapture::On()) && task.c8_mode == 1) [[unlikely]] {
            C8SpotLive(plan, scan_args.desc, rd, reinterpret_cast<u64>(ps.snapshots[task.slot].data()), c8p, c8_issued, reference_faulted); // (still inside the slot's placeholder: behind its draws in the stream)
        }
    }
}
std::array<std::atomic<u64>, 16> g_worker_ns_by{}, g_worker_tasks_by{}; ///< census: worker walk time and tasks by pass (view, 15 = G-buffer chunk)
void ParWorkerMain(u32 index) {
#ifdef _WIN32
    SetThreadDescription(GetCurrentThread(), index == 0 ? L"vkb:Pass1" : index == 1 ? L"vkb:Pass2" : index == 2 ? L"vkb:Pass3" : L"vkb:Pass4");
#endif
    Common::SetCurrentThreadName(index == 0 ? "vkb:Pass1" : index == 1 ? "vkb:Pass2" : index == 2 ? "vkb:Pass3" : "vkb:Pass4"); // (rev3: per-worker attribution tests)
    ParState& ps = PS();
    t_par_worker = true;
    for (;;) {
        ParTask task;
        {
            std::unique_lock lock{ps.m};
            // the oldest task for any worker or routed to this one (C8 rev3: the graph's worker choice, made before recording)
            auto mine = ps.tasks.end();
            ps.cv.wait(lock, [&] {
                mine = std::find_if(ps.tasks.begin(), ps.tasks.end(), [&](const ParTask& x) { return x.target_worker == ~0u || x.target_worker == index; });
                return mine != ps.tasks.end();
            });
            task = std::move(*mine);
            ps.tasks.erase(mine);
        }
        if (task.target_worker != ~0u && task.target_worker < 16) {
            g_par_routed[task.target_worker].fetch_sub(1, std::memory_order_relaxed);
        }
        g_par_busy[index & 15].store(1, std::memory_order_relaxed);
        t_par_worker_main = true;
        t_par_requeue_to = ~0u;
        const auto t0 = std::chrono::steady_clock::now();
        Core::Vkb::Stream::PassTracePick(task.splice);
        Core::Vkb::Graphics::SetDepthPass(task.kind == 0);
        Core::Vkb::Stream::SinkTo(task.splice);
        Core::TestDelay::TwinImageThread(true, task.twin_image);
        Core::TestDelay::XtickThread(true, task.xtick_gen);
        Core::Vkb::Aa::UseFrameState(&task.aa);
        ParWork(task, index);
        if (t_par_requeue_to != ~0u) { // routed to the graph's chosen worker: nothing was recorded here; the splice stays open for it
            Core::TestDelay::TwinImageThread(false, ~0u);
            Core::TestDelay::XtickThread(false, 0);
            Core::Vkb::Aa::UseFrameState(nullptr);
            Core::Vkb::Graphics::SetDepthPass(false);
            Core::Vkb::Stream::SinkTo(nullptr);
            task.target_worker = t_par_requeue_to;
            t_par_requeue_to = ~0u;
            g_par_routed[task.target_worker & 15].fetch_add(1, std::memory_order_relaxed);
            g_par_busy[index & 15].store(0, std::memory_order_relaxed);
            {
                std::scoped_lock lock{ps.m};
                ps.tasks.push_front(std::move(task));
            }
            ps.cv.notify_all();
            continue;
        }
        Core::TestDelay::TwinImageThread(false, ~0u);
        Core::TestDelay::XtickThread(false, 0);
        Core::Vkb::Graphics::FlushBatch();
        Core::Vkb::Aa::UseFrameState(nullptr);
        Core::Vkb::Graphics::SetDepthPass(false);
        Core::Vkb::Stream::SinkTo(nullptr);
        Core::Vkb::Stream::PassTraceWorkerEnd(task.splice);
        if (task.ao_edge != 0) {
            Core::Vkb::Stream::SinkTo(task.splice);
            AoEdgeDone(task.ao_edge); // (r3p15: the placeholder's last job: the value the unit's work goes out with)
            Core::Vkb::Stream::SinkTo(nullptr);
        }
        Core::Vkb::Stream::CloseSplice(task.splice);
        g_par_busy[index & 15].store(0, std::memory_order_relaxed);
        ps.busy[task.slot].store(false, std::memory_order_release);
        const u64 worked = static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
        ps.worker_ns.fetch_add(worked, std::memory_order_relaxed);
        g_worker_ns_by[task.kind == 1 ? 15u : (task.view & 15u)].fetch_add(worked, std::memory_order_relaxed);
        g_worker_tasks_by[task.kind == 1 ? 15u : (task.view & 15u)].fetch_add(1, std::memory_order_relaxed);
    }
}
std::array<std::array<std::atomic<u64>, 2>, 12> g_refuse{}; ///< ParKickG census: [reason][passes, batches]
std::atomic<u64> c_gsplit{0}, c_gchunks{0}; ///< G-buffer passes split over the workers, their chunks
constexpr u32 GSplitMinBatches = 64;
void ParPublish() {
    ParState& ps = PS();
    nlohmann::json reasons = nlohmann::json::object();
    {
        std::scoped_lock lock{ps.reasons_mutex};
        for (const auto& [r, n] : ps.reasons) {
            reasons[r] = n;
        }
    }
    nlohmann::json out = {{"calls", ps.calls.load()}, {"passes", ps.passes.load()}, {"no_slot", ps.no_slot.load()}, {"copy_faults", ps.copy_faults.load()},
                          {"scan_faults", ps.scan_faults.load()}, {"worker_faults", ps.worker_faults.load()}, {"learn_frames", ps.learn_frames.load()}, {"g_held", ps.g_held.load()}, {"g_learn_asked", ps.g_learn_asked.load()},{"list_checked", ps.list_checked.load()}, {"cbs_frozen", ps.cbs_frozen.load()}, {"list_changed", ps.list_changed.load()},
                          {"views_off", ps.views_off.load()}, {"steps", ps.steps.load()}, {"drawn", ps.drawn.load()}, {"refused", ps.refused.load()},
                          {"unlearned", ps.unlearned.load()}, {"rs_fail", ps.rs_fail.load()}, {"group_fail", ps.group_fail.load()}, {"arena_short", ps.arena_short.load()}, {"c8_owned_arena_skipped_lazy_failed", {C8OwnedArenaOn(), c_owned_arena_skipped.load(), c_owned_arena_lazy.load(), c_owned_arena_lazy_failed.load()}},
                          {"worker_ms", static_cast<double>(ps.worker_ns.load()) / 1e6}, {"reasons", reasons},
                          {"groups_published", c_par_group_publish.load()}, {"groups_published_guest_ring", c_par_group_guest.load()}, {"moved_checked", ps.moved_checked.load()}, {"moved_cb", ps.moved_cb.load()}, {"moved_vb", ps.moved_vb.load()}, {"draw", NativeDraw::WorkerDrawStats()}};
    {
        static const char* why[12] = {"no list", "mode 1", "query mode 1", "query mode 2", "query mode 5", "view off", "loop asked (learn)", "list unreadable",
                                      "first-use pieces missing (learn)", "no worker slot", "list copy failed", "TAKEN by a worker"};
        nlohmann::json g = nlohmann::json::object();
        for (u32 i = 0; i < 12; ++i) {
            g[why[i]] = {g_refuse[i][0].load(), g_refuse[i][1].load()};
        }
        out["gbuffer_kick_passes_batches"] = g;
        out["gbuffer_split_passes"] = c_gsplit.load();
        out["gbuffer_split_chunks"] = c_gchunks.load();
        nlohmann::json wb = nlohmann::json::array();
        for (u32 i = 0; i < 16; ++i) {
            wb.push_back({g_worker_tasks_by[i].load(), g_worker_ns_by[i].load() / 1000});
        }
        out["worker_tasks_us_by_pass"] = wb;
    }
    DebugServer::Publish("par_zpass", std::move(out));
}
/// P2: the engine-visible part of the pass's instance group binds (FUN_01ee4e50's uploader: the staged data into a new ring block, the node's buffer renamed, the
/// double buffer toggled), made on the engine's thread at the hand-over, in the pass's batch order: later passes read a group's buffer as the pass left it. The worker draws
/// from its own copies of the same staged data.
void ParPublishGroups(u64 list, u32 stamp) {
    struct Args {
        u64 list;
        u32 stamp;
    } args{list, stamp};
    (void)NativeDraw::GuardedCall(
        [](void* p) {
            auto* a = static_cast<Args*>(p);
            const u64 array = R<u64>(a->list);
            const u32 count = R<u32>(a->list + 8);
            const u64 holder = R<u64>(Global(GlobalDeviceHolder));
            for (u32 b = 0; b < count && b < 100000; ++b) {
                const u64 batch = R<u64>(array + u64{b} * 8);
                const u64 group = batch != 0 && R<u64>(batch + 0x20) != 0 ? R<u64>(batch + 0x38) : 0;
                const u64 group_inner = group != 0 ? R<u64>(group + 8) : 0;
                const u64 group_object = group_inner != 0 ? R<u64>(group_inner + 0x38) : 0;
                if (group_object == 0 || R<u32>(R<u64>(group_object + 0x28) + 0x48) == 0) {
                    continue;
                }
                const u64 uploader = R<u64>(group_object + 0xf0);
                if (uploader == 0) {
                    continue;
                }
                const u64 node = R<u64>(uploader);
                const u64 buffer = R<u64>(node + 0x10);
                const s32 index = R<s32>(uploader + 0x28);
                const u64 value = R<u64>(uploader + 0x18 + static_cast<u64>(index & 1) * 8);
                const u64 staged = R<u64>(uploader + 8);
                const s32 staged_bytes = R<s32>(uploader + 0x10);
                if ((index != 0 && index != 1) || buffer == 0 || R<s32>(buffer + 0x124) != 1 || (R<u8>(buffer + 0x188) & 4) == 0 || R<u32>(buffer + 0x180) == 0 ||
                    staged_bytes < 0 || value == 0) {
                    continue;
                }
                std::memcpy(reinterpret_cast<void*>(value), reinterpret_cast<const void*>(staged), static_cast<size_t>(staged_bytes));
                W<u64>(node, value);
                const u32 size = R<u32>(buffer + 0x180);
                // C8 guest ring (TLG_C8_GUEST_RING=1): the rename's block is port memory with a guest address (the engine's readers find it through the buffer
                // object as in its frame ring); full or off: the engine's frame ring block, as before (the counted group_publish adapter)
                const Core::Vkb::GuestRing::Block guest = Core::Vkb::GuestRing::Alloc(size, 0x10);
                void* block = guest.address != 0 ? static_cast<void*>(guest.data)
                                                 : reinterpret_cast<void*>(reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64)>(Global(FunctionAllocFrameGarlic))(
                                                       R<u64>(holder + 0x10238), size, 0x10));
                std::memcpy(block, reinterpret_cast<const void*>(value), size);
                WriteRename(buffer, guest.address != 0 ? guest.address : reinterpret_cast<u64>(block), size, a->stamp);
                W<u8>(uploader + 0x28, R<u8>(uploader + 0x28) ^ 1);
                (guest.address != 0 ? c_par_group_guest : c_par_group_publish).fetch_add(1, std::memory_order_relaxed);
            }
        },
        &args);
}
/// A free context copy slot with the context copied into it (ParSlots: none)
u32 ParSnapshot(u64 ctx, u64 rd) {
    ParState& ps = PS();
    u32 slot = ParSlots;
    for (u32 i = 0; i < ParSlots; ++i) {
        bool expected = false;
        if (ps.busy[i].compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
            slot = i;
            break;
        }
    }
    if (slot == ParSlots) {
        ps.no_slot.fetch_add(1, std::memory_order_relaxed);
        return ParSlots;
    }
    std::vector<u8>& snap = ps.snapshots[slot];
    if (snap.size() != ParCtxBytes) {
        snap.assign(ParCtxBytes, 0);
    }
    std::vector<u8>& rd_snap = ps.rd_snapshots[slot];
    if (rd_snap.size() != ParRdBytes) {
        rd_snap.assign(ParRdBytes, 0);
    }
    struct CopyArgs {
        u8* dst;
        u64 src;
        u8* rd_dst;
        u64 rd;
        u8* rs_dst;
        bool ok;
    } copy{snap.data(), ctx, rd_snap.data(), rd, ps.rs_objects[slot].data(), false};
    if (!NativeDraw::GuardedCall(
            [](void* p) {
                auto* c = static_cast<CopyArgs*>(p);
                std::memcpy(c->dst, reinterpret_cast<const void*>(c->src), ParCtxBytes);
                std::memcpy(c->rd_dst, reinterpret_cast<const void*>(c->rd), ParRdBytes);
                if (const u64 rs_buffer = R<u64>(c->rd + 0x2910 + 0xef0); rs_buffer != 0) {
                    std::memcpy(c->rs_dst, reinterpret_cast<const void*>(rs_buffer), 0x200);
                }
                c->ok = R<u32>(c->rd + 0x10978) <= ParRdMaxList;
            },
            &copy) ||
        !copy.ok) {
        ps.busy[slot].store(false, std::memory_order_release);
        ps.copy_faults.fetch_add(1, std::memory_order_relaxed);
        return ParSlots;
    }
    {
        std::scoped_lock lock{ps.m};
        if (!ps.started) {
            ps.started = true;
            using GuestMalloc = u64(PS4_SYSV_ABI*)(u64);
            for (auto& mem : ps.mem) { // the game's malloc (libc thunk 0x024bdc18), on the engine's thread
                const u64 a = reinterpret_cast<GuestMalloc>(Global(0x024bdc18))(0x200);
                const u64 b = reinterpret_cast<GuestMalloc>(Global(0x024bdc18))(0x200);
                mem.rs_object = IsHeapPointer(a) ? reinterpret_cast<u8*>(a) : nullptr;
                mem.group_object = IsHeapPointer(b) ? reinterpret_cast<u8*>(b) : nullptr;
                LOG_INFO(Core, "P2: worker buffer object copies in the game heap: {:#x} {:#x}", a, b);
            }
            for (auto& pool : ps.cb_clones) {
                const u64 a = reinterpret_cast<GuestMalloc>(Global(0x024bdc18))(u64{ParState::ParCbClones} * 0x200);
                pool = IsHeapPointer(a) ? reinterpret_cast<u8*>(a) : nullptr;
            }
            for (u32 i = 0; i < ParWorkers(); ++i) {
                std::thread{ParWorkerMain, i}.detach();
            }
        }
    }
    if (u8* pool = ps.cb_clones[slot]; pool != nullptr) {
        struct FreezeArgs {
            u8* snap;
            u8* pool;
            u32 used;
            std::array<u64, ParState::ParCbClones> originals;
        } f{snap.data(), pool, 0, {}};
        (void)NativeDraw::GuardedCall(
            [](void* p) {
                auto* f = static_cast<FreezeArgs*>(p);
                for (u32 stage = 0; stage < 5; ++stage) {
                    for (u32 i = 0; i < 16; ++i) {
                        const u64 at = 0x280 + stage * 0x80 + i * 8;
                        u64 object = 0;
                        std::memcpy(&object, f->snap + at, 8);
                        if (object == 0 || !IsHeapPointer(object) || (object & 7) != 0) {
                            continue;
                        }
                        u64 clone = 0;
                        for (u32 k = 0; k < f->used; ++k) { // (the same object in two slots: one clone)
                            if (f->originals[k] == object) {
                                clone = reinterpret_cast<u64>(f->pool + k * 0x200);
                                break;
                            }
                        }
                        if (clone == 0) {
                            if (f->used == ParState::ParCbClones) {
                                continue;
                            }
                            u8* c = f->pool + f->used * 0x200;
                            std::memcpy(c, reinterpret_cast<const void*>(object), 0x200);
                            f->originals[f->used++] = object;
                            clone = reinterpret_cast<u64>(c);
                        }
                        std::memcpy(f->snap + at, &clone, 8);
                    }
                }
            },
            &f);
        ps.cbs_frozen.fetch_add(f.used, std::memory_order_relaxed);
    }
    return slot;
}
/// Copies the pass's draw list into the slot (the engine's thread, at the hand-over). `desc` 0: a G-buffer pass (only the list). False: unreadable (no hand-over).
bool ParCopyList(u32 slot, u64 desc, u64 list) {
    ParState::ListCopy& c = PS().lists[slot];
    struct Args {
        ParState::ListCopy* c;
        u64 desc, list;
        bool ok;
    } a{&c, desc, list, false};
    (void)NativeDraw::GuardedCall(
        [](void* p) {
            auto* a = static_cast<Args*>(p);
            ParState::ListCopy& c = *a->c;
            if (a->desc != 0) {
                std::memcpy(c.desc.data(), reinterpret_cast<const void*>(a->desc), c.desc.size());
                a->list = R<u64>(a->desc);
            }
            c.live_list = a->list;
            if (a->list == 0) {
                a->ok = true; // (the scan declines it)
                return;
            }
            std::memcpy(c.list.data(), reinterpret_cast<const void*>(a->list), c.list.size());
            const u64 array = R<u64>(a->list);
            const u32 count = R<u32>(a->list + 8);
            if (array == 0 || count > 100000) {
                a->ok = true; // (the scan declines it)
                return;
            }
            c.batches.resize(count);
            std::memcpy(c.batches.data(), reinterpret_cast<const void*>(array), u64{count} * 8);
            const u64 copied = reinterpret_cast<u64>(c.batches.data());
            std::memcpy(c.list.data(), &copied, 8);
            a->ok = true;
        },
        &a);
    if (!a.ok) {
        return false;
    }
    if (desc != 0) {
        const u64 list_copy = c.live_list != 0 ? reinterpret_cast<u64>(c.list.data()) : 0;
        std::memcpy(c.desc.data(), &list_copy, 8);
    }
    return true;
}
/// The worker: the copied desc / list for the scan; counts whether the engine's list changed since the hand-over
u64 ParListFor(u32 slot, bool desc) {
    ParState& ps = PS();
    ParState::ListCopy& c = ps.lists[slot];
    struct Args {
        ParState::ListCopy* c;
        bool changed;
    } a{&c, false};
    if (c.live_list != 0 && NativeDraw::GuardedCall(
                                [](void* p) {
                                    auto* a = static_cast<Args*>(p);
                                    const ParState::ListCopy& c = *a->c;
                                    const u64 array = R<u64>(c.live_list);
                                    const u32 count = R<u32>(c.live_list + 8);
                                    a->changed = count != c.batches.size() ||
                                                 (array != 0 && count <= 100000 && std::memcmp(reinterpret_cast<const void*>(array), c.batches.data(), u64{count} * 8) != 0);
                                },
                                &a)) {
        ps.list_checked.fetch_add(1, std::memory_order_relaxed);
        if (a.changed) {
            ps.list_changed.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (desc) {
        return reinterpret_cast<u64>(c.desc.data());
    }
    return c.live_list != 0 ? reinterpret_cast<u64>(c.list.data()) : 0;
}
/// The shared tail of a hand-over: the counters of the worker's earlier passes, its ring block, the placeholder, the task
// ------------------------------------------------------------------------------------------------- (r3p14, r3p15) the S15 AO's order after slot 0's unit
/// G (r3g10): the S15 shadowed AO (async queue, site 0x01c63c52) sometimes read slot 0 before this frame's unit. r3p14 waited on the CPU for the worker; r3p15
/// removes that wait: the stream position is always unit-first (ParSend puts the placeholder into the stream on the render thread before S15 makes the AO
/// dispatch, and the resolver stops at a placeholder until it is closed), so a CPU wait cannot change anything the GPU sees. What can reorder them is issue 74:
/// held work goes to the GPU at its own queue's game submit, so the AO's async work (released at the async submit) can reach the single Vulkan queue before the
/// graphics work that holds the unit (released at the game's graphics submit). Census per slot-0 ticket: the placeholder's stream serial and the timeline value
/// its last job went out with; the AO's stream serial and the values of markers right before and after its dispatch. TLG_C8_AO_GPU_EDGE=1 (default off): a GPU
/// dependency through the stream's own label marks: a graphics signal right after the placeholder, an async-queue wait for it right before the AO dispatch, so
/// the AO's held work stays held until the graphics work up to the unit is released (issue 74's wait rule). Report: /zpassgen c8.spot_view.ao_edge.
struct AoOrderEntry {
    u64 ticket{}, unit_serial{}, ao_serial{};
    std::atomic<u64> unit_value{0}, ao_before{0}, ao_after{0};
    bool ao_seen{false}, evaluated{false};
};
struct AoEdge {
    std::mutex m;
    u64 kicked{0};
    std::array<AoOrderEntry, 64> ring{};
    std::atomic<u64> tickets{0}, tickets_native{0}, calls{0}, none_pending{0}, gpu_edges{0};
    std::atomic<u64> ao_after_unit_in_stream{0}, ao_before_unit_in_stream{0}, unit_not_in_stream_yet{0};
    std::atomic<u64> gpu_unit_first{0}, gpu_same_submission{0}, gpu_ao_overtook_unit{0}, gpu_ambiguous{0}, gpu_unresolved{0};
};
AoEdge& AOE() {
    static AoEdge e;
    return e;
}
bool AoGpuEdgeOn() {
    static const bool on = [] { const char* v = std::getenv("TLG_C8_AO_GPU_EDGE"); return v != nullptr && v[0] == '1'; }();
    return on;
}
/// A port-owned label for the stream's marks (never a guest address: 0xc8a0 in bits 32..47; the stream keys the dword pair)
u64 AoEdgeLabel(u64 ticket) {
    return (0xc8a0ull << 32) | ((ticket & 0x3fffffffull) << 2);
}
u64 AoEdgeKick(bool native) {
    AoEdge& e = AOE();
    std::scoped_lock lock{e.m};
    e.tickets.fetch_add(1, std::memory_order_relaxed);
    e.tickets_native.fetch_add(native ? 1 : 0, std::memory_order_relaxed);
    const u64 t = ++e.kicked;
    AoOrderEntry& x = e.ring[t & 63];
    x.ticket = t, x.unit_serial = 0, x.ao_serial = 0, x.ao_seen = false, x.evaluated = false;
    x.unit_value.store(0), x.ao_before.store(0), x.ao_after.store(0);
    return t;
}
/// ParSend, right after the placeholder went into the stream (render thread)
void AoEdgePlaced(u64 ticket, u64 open_serial) {
    if (ticket == 0) {
        return;
    }
    AoEdge& e = AOE();
    {
        std::scoped_lock lock{e.m};
        if (e.ring[ticket & 63].ticket == ticket) {
            e.ring[ticket & 63].unit_serial = open_serial;
        }
    }
    if (AoGpuEdgeOn()) {
        const Core::Vkb::QueueScope scope{Core::Vkb::GraphicsQueue};
        Core::Vkb::Stream::NoteSignal(Core::Vkb::GraphicsQueue, AoEdgeLabel(ticket)); // (after the placeholder: after every job of the unit)
    }
}
/// A marker job: the timeline value its submission goes out with (a ticket while held, resolved later)
void AoEdgeMarker(u32 queue, u64 ticket, int which) {
    const Core::Vkb::QueueScope scope{queue};
    Core::Vkb::Stream::Defer(Core::Vkb::Stream::Work::Other, [ticket, which](vk::CommandBuffer) {
        Core::Vkb::Stream::RecordedNothing();
        AoOrderEntry& x = AOE().ring[ticket & 63];
        if (x.ticket == ticket) {
            (which == 0 ? x.unit_value : which == 1 ? x.ao_before : x.ao_after).store(Core::Vkb::Stream::RecordingValueOrTicket(), std::memory_order_release);
        }
    });
}
/// The worker, as the last job of a slot-0 placeholder (before CloseSplice)
void AoEdgeDone(u64 ticket) {
    if (ticket != 0) {
        AoEdgeMarker(Core::Vkb::GraphicsQueue, ticket, 0);
    }
}
/// Classify the AO / unit pairs whose values are known (lock held)
void AoEdgeEvaluate(AoEdge& e) {
    for (AoOrderEntry& x : e.ring) {
        if (x.ticket == 0 || !x.ao_seen || x.evaluated || x.ticket + 8 > e.kicked) {
            continue;
        }
        x.evaluated = true;
        const u64 u = Core::Vkb::Stream::ResolveValue(x.unit_value.load(std::memory_order_acquire));
        const u64 b = Core::Vkb::Stream::ResolveValue(x.ao_before.load(std::memory_order_acquire));
        const u64 a = Core::Vkb::Stream::ResolveValue(x.ao_after.load(std::memory_order_acquire));
        const auto known = [](u64 v) { return v != 0 && v != ~0ull && v < (1ull << 62); };
        if (!known(u) || !known(b) || !known(a)) {
            e.gpu_unresolved.fetch_add(1, std::memory_order_relaxed);
        } else if (a < u) {
            e.gpu_ao_overtook_unit.fetch_add(1, std::memory_order_relaxed); // (the AO's submission went to the queue before the unit's)
        } else if (b > u) {
            e.gpu_unit_first.fetch_add(1, std::memory_order_relaxed);
        } else if (b == u && a == u) {
            e.gpu_same_submission.fetch_add(1, std::memory_order_relaxed); // (one submission: stream order, unit first)
        } else {
            e.gpu_ambiguous.fetch_add(1, std::memory_order_relaxed);
        }
    }
}
nlohmann::json AoEdgeReport() {
    AoEdge& e = AOE();
    const auto v = [](const std::atomic<u64>& a) { return a.load(std::memory_order_relaxed); };
    return {{"tickets", v(e.tickets)}, {"tickets_native_unit", v(e.tickets_native)}, {"ao_calls", v(e.calls)}, {"none_pending", v(e.none_pending)},
            {"ao_after_unit_in_stream", v(e.ao_after_unit_in_stream)}, {"ao_before_unit_in_stream", v(e.ao_before_unit_in_stream)},
            {"unit_not_in_stream_yet", v(e.unit_not_in_stream_yet)},
            {"gpu_order", {{"unit_first", v(e.gpu_unit_first)}, {"same_submission", v(e.gpu_same_submission)},
                           {"ao_overtook_unit", v(e.gpu_ao_overtook_unit)}, {"ambiguous", v(e.gpu_ambiguous)}, {"unresolved", v(e.gpu_unresolved)}}},
            {"gpu_edge", {{"on", AoGpuEdgeOn()}, {"waits_placed", v(e.gpu_edges)}}}};
}
void ParSend(ParTask task) {
    ParState& ps = PS();
    if (task.kind == 0 && task.view == 1 && Core::C8::View::On()) {
        task.ao_edge = AoEdgeKick(task.view_mode == 2); // (r3p14: slot 0's task; the AO waits for it)
    }
    task.aa = Core::Vkb::Aa::TakeFrameState();
    const u64 rd = task.rd;
    if (const s64 d = ps.pend_draws.exchange(0, std::memory_order_relaxed); d != 0) {
        W<s32>(rd + 0x10, R<s32>(rd + 0x10) + static_cast<s32>(d));
    }
    if (const s64 tr = ps.pend_triangles.exchange(0, std::memory_order_relaxed); tr != 0) {
        W<s32>(rd + 0x14, R<s32>(rd + 0x14) + static_cast<s32>(tr));
    }
    const u64 bytes = std::clamp<u64>(ps.need[task.view].load(std::memory_order_relaxed) * 2, ParArenaMin, ParArenaMax);
    if (task.own_taken) { // (exp-shadow-scene: ours writes no ring data)
        task.arena = nullptr, task.arena_size = 0;
    } else if (task.c8_mode == 2 && C8OwnedArenaOn()) { // C8 owned arena: none for a native instance (taken on the worker if it falls back)
        task.arena = nullptr;
        task.arena_size = 0;
        task.arena_lazy = bytes;
        c_owned_arena_skipped.fetch_add(1, std::memory_order_relaxed);
    } else {
        const u64 holder = R<u64>(Global(GlobalDeviceHolder));
        task.arena = reinterpret_cast<u8*>(reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64)>(Global(FunctionAllocFrameGarlic))(R<u64>(holder + 0x10238), bytes, 0x100));
        task.arena_size = task.arena != nullptr ? bytes : 0;
    }
    // debug (TLG_VKB_PAR_INLINE=1): the worker's code runs here, on the engine's thread, without a placeholder (the worker's inputs without another thread)
    static const bool inline_run = [] { const char* e = std::getenv("TLG_VKB_PAR_INLINE"); return e != nullptr && e[0] == '1'; }();
    if (inline_run) {
        const bool was = t_par_worker;
        t_par_worker = true;
        Core::Vkb::Graphics::SetDepthPass(task.kind == 0);
        ParWork(task, 3);
        AoEdgeDone(task.ao_edge); // (r3p15: inline: its marker, on this thread before the AO)
        static const bool copy_back = [] { const char* e = std::getenv("TLG_VKB_PAR_COPYBACK"); return e != nullptr && e[0] == '1'; }();
        if (copy_back) { // debug: the context words the pass loop writes (0 .. 0xd80) as the worker's copy left them (is the end state the difference?)
            std::memcpy(reinterpret_cast<void*>(R<u64>(task.rd + 0x2d8)), ps.snapshots[task.slot].data(), 0xd80);
        }
        Core::Vkb::Graphics::FlushBatch();
        Core::Vkb::Graphics::SetDepthPass(false);
        t_par_worker = was;
        ps.busy[task.slot].store(false, std::memory_order_release);
        ps.passes.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    task.splice = Core::Vkb::Stream::OpenSplice();
    AoEdgePlaced(task.ao_edge, task.splice->open_serial); // (r3p15: the slot-0 placeholder's stream position)
    task.splice->label = task.kind == 1 ? 15u : (task.view & 15u); // census: the wait by pass
    task.twin_image = Core::TestDelay::TwinImageNow();
    task.xtick_gen = Core::TestDelay::XtickGenNow();
    if (task.target_worker != ~0u) {
        g_par_routed[task.target_worker & 15].fetch_add(1, std::memory_order_relaxed); // (before the push: the worker's decrement follows its pop)
    }
    {
        std::scoped_lock lock{ps.m};
        ps.tasks.push_back(task);
    }
    if (task.target_worker != ~0u) {
        ps.cv.notify_all(); // (C8 rev3: routed to one worker; notify_one could wake another, which would sleep again)
    } else {
        ps.cv.notify_one();
    }
    ps.passes.fetch_add(1, std::memory_order_relaxed);
    // debug (TLG_VKB_PAR_SYNC=1, no gain by design): the engine's thread waits until the worker is done (rules a timing race in or out)
    static const bool sync = [] { const char* e = std::getenv("TLG_VKB_PAR_SYNC"); return e != nullptr && e[0] == '1'; }();
    if (sync) {
        while (ps.busy[task.slot].load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
    }
}
/// P2: a G-buffer pass (RenderDev_DrawGBufferPrimitives) handed to the worker. The context's end state as the loop leaves it: the stage mode word, ctx + 0x68 (the last
/// batch with a mesh: its group's word or 0), the epilogue (ctx + 0x580 and + 0x980, 0x400 bytes each, cleared; the default raster state; the flags state object and the last
/// batch's flags value when the pass has flags)
bool ParKickG(u64 rd, u64 mode, u64 list, u64 args, u64 flags, u64 query_mode) {
    ParState& ps = PS();
    const u64 batches = list != 0 ? R<u32>(list + 8) : 0;
    // C8d (G-buffer): a pass refused here stays on this thread (the engine's loop or the inline generator): one attempted instance, a fallback by reason
    const bool c8 = Core::C8::PassOn(Core::C8::Pass::GBuffer);
    const auto refuse = [&](u32 why) { // census: the G-buffer passes left on the engine's thread, by reason, with their batches
        g_refuse[why][0].fetch_add(1, std::memory_order_relaxed);
        g_refuse[why][1].fetch_add(batches, std::memory_order_relaxed);
        if (c8) {
            static constexpr const char* reasons[11] = {"par_g_no_list",     "par_g_mode_1",       "par_g_query_mode_1",   "par_g_query_mode_2",
                                                        "par_g_query_mode_5", "par_g_view_off",     "par_g_loop_asked",     "par_g_list_unreadable",
                                                        "par_g_learn",       "par_g_no_slot",      "par_g_list_copy_failed"};
            Core::C8::Count(Core::C8::Pass::GBuffer, Core::C8::Counter::ViewsAttempted);
            Core::C8::Fallback(Core::C8::Pass::GBuffer, why < 11 ? reasons[why] : "par_g_refused");
            Core::C8::NoteCoverage(Core::C8::Pass::GBuffer, 0, 0, false, 0);
        }
        return false;
    };
    if ((ps.calls.fetch_add(1, std::memory_order_relaxed) & 255) == 0) {
        ParPublish();
    }
    if (list == 0) {
        return refuse(0);
    }
    if (mode == 1) {
        return refuse(1);
    }
    if (query_mode == 1 || query_mode == 2 || query_mode == 5) {
        return refuse(2 + (query_mode == 2 ? 1 : query_mode == 5 ? 2 : 0));
    }
    if (ps.view_off[ParGView].load(std::memory_order_relaxed)) {
        return refuse(5);
    }
    if (ParTakeLoopFor(list)) {
        return refuse(6);
    }
    struct Head {
        u64 rd, list, flags, ctx, v68;
        u32 last_flags;
        bool ok, learn;
    } head{rd, list, flags, 0, 0, 0, false, false};
    if (!NativeDraw::GuardedCall(
            [](void* p) {
                auto* h = static_cast<Head*>(p);
                h->ctx = R<u64>(h->rd + 0x2d8);
                const u64 array = R<u64>(h->list);
                const u32 count = R<u32>(h->list + 8);
                if (h->ctx == 0 || (count != 0 && (array == 0 || count > 100000))) {
                    return;
                }
                const s32 indirect_mode = R<s32>(h->rd + 0x38e0);
                h->v68 = R<u64>(h->rd + 0x3d90);
                h->last_flags = static_cast<u32>(h->flags);
                for (u32 b = count; b-- > 0;) {
                    const u64 batch = R<u64>(array + u64{b} * 8);
                    if (batch == 0) {
                        continue;
                    }
                    if (b == count - 1) {
                        h->last_flags = (static_cast<u32>(R<u16>(batch + 0x66) & 4) << 4) | static_cast<u32>(h->flags);
                    }
                    if (R<u64>(batch + 0x20) != 0) {
                        h->v68 = R<u64>(batch + 0x38) != 0 ? (indirect_mode == 0 ? R<u64>(h->rd + 0x3da8) : R<u64>(h->rd + 0x3d90)) : 0;
                        break;
                    }
                }
                // issue 130 (floors): what ScanGBuffer leaves out because the engine's loop creates it at first use (render data, the primitive's cached variant). A worker
                // would draw the pass without those pieces and the loop would never run to create them, so such a pass stays on this thread this time (the loop then makes
                // them and the worker takes the pass from the next frame on). Same tests as the scan, any pass, read on the live list before the hand-over
                for (u32 b = 0; b < count && !h->learn; ++b) {
                    const u64 batch = R<u64>(array + u64{b} * 8);
                    if (batch == 0 || R<u64>(batch + 0x48) != 0) {
                        continue;
                    }
                    if (const u64 second = R<u64>(batch + 0x28); second != 0) {
                        const u64 second_data = R<u64>(second + 0x38);
                        if (second_data == 0 || R<u64>(second_data + 0x20) == 0) {
                            h->learn = true;
                            break;
                        }
                    }
                    const u64 mesh = R<u64>(batch + 0x20);
                    if (mesh == 0) {
                        continue;
                    }
                    const u64 render_data = R<u64>(mesh + 0x38);
                    if (render_data == 0 || R<u64>(render_data + 0x20) == 0) {
                        h->learn = true;
                        break;
                    }
                    if (const u64 group = R<u64>(batch + 0x38); group != 0) {
                        const u64 group_inner = R<u64>(group + 8);
                        const u64 group_object = group_inner != 0 ? R<u64>(group_inner + 0x38) : 0;
                        if (group_object == 0 || R<u32>(R<u64>(group_object + 0x28) + 0x48) == 0) {
                            continue; // the scan reads no primitives of this batch
                        }
                    }
                    const u16 prim_count = R<u16>(batch + 100);
                    const u64 prim_array = R<u64>(batch + 0x58);
                    for (u32 p = 0; p < prim_count; ++p) {
                        const u64 record = prim_array + u64{p} * 0x38;
                        const u64 data = R<u64>(record + 0x28);
                        if (data == 0 || R<s32>(record + 0x24) >= 0) {
                            continue;
                        }
                        if (R<u64>(data + 0x40) == 0 || R<u32>(record + 0x30) != 0) {
                            h->learn = true;
                            break;
                        }
                    }
                }
                h->ok = true;
            },
            &head) ||
        !head.ok) {
        return refuse(7);
    }
    if (head.learn) {
        ps.g_held.fetch_add(1, std::memory_order_relaxed);
        return refuse(8);
    }
    const u64 ctx = head.ctx;
    const u32 slot = ParSnapshot(ctx, rd);
    if (slot == ParSlots) {
        return refuse(9);
    }
    if (!ParCopyList(slot, 0, list)) {
        PS().busy[slot].store(false, std::memory_order_release);
        return refuse(10);
    }
    // 2026-12-02 (look-up view of the heaviest save: one worker walking ~3,500 draws was the frame's chain, the recorder waiting at its splice 6 ms a frame):
    // a large pass is split in two chunks of about equal primitives, each with its own copy slot taken here, before the hand-over below changes the context
    // (both chunks start from the pass's state), and its own splice placeholder, opened in order. The engine-visible end state stays the whole list's.
    if (Core::TestDelay::GbufHalf()) [[unlikely]] { // bound test: half the batches
        ParState::ListCopy& lc = PS().lists[slot];
        u32 n;
        std::memcpy(&n, lc.list.data() + 8, 4);
        n /= 2;
        std::memcpy(lc.list.data() + 8, &n, 4);
    }
    // N chunks (TLG_VKB_PAR_GCHUNKS / /test_delay?gchunks=N, at most the pass workers), cut at equal shares of the primitives
    std::array<u32, 4> slots{slot, ParSlots, ParSlots, ParSlots};
    u32 chunks = 1;
    const u32 want = Core::TestDelay::GSplit() && batches >= GSplitMinBatches ? std::min<u32>({Core::TestDelay::GChunks(), ParWorkers(), 4u}) : 1u;
    for (; chunks < want; ++chunks) {
        const u32 extra = ParSnapshot(ctx, rd);
        if (extra == ParSlots) {
            break;
        }
        if (!ParCopyList(extra, 0, list)) {
            PS().busy[extra].store(false, std::memory_order_release);
            break;
        }
        slots[chunks] = extra;
    }
    if (chunks > 1) {
        std::vector<u64> all = PS().lists[slot].batches;
        {
            u32 listed; // (the half bound test shortens the copy's count, not its vector)
            std::memcpy(&listed, PS().lists[slot].list.data() + 8, 4);
            if (listed < all.size()) {
                all.resize(listed);
            }
        }
        const u32 count = static_cast<u32>(all.size());
        std::vector<u32> weight(count, 1);
        std::pair<std::vector<u32>*, const std::vector<u64>*> weigh{&weight, &all}; // each batch weighs its primitive count
        (void)NativeDraw::GuardedCall(
            [](void* p) {
                auto* w = static_cast<std::pair<std::vector<u32>*, const std::vector<u64>*>*>(p);
                for (size_t i = 0; i < w->second->size(); ++i) {
                    const u64 batch = (*w->second)[i];
                    (*w->first)[i] = batch != 0 ? std::max<u32>(1, R<u16>(batch + 100)) : 1;
                }
            },
            &weigh);
        u64 total = 0;
        for (const u32 w : weight) {
            total += w;
        }
        std::array<u32, 5> cut{};
        cut[chunks] = count;
        u64 acc = 0;
        u32 i = 0;
        for (u32 c = 1; c < chunks; ++c) {
            for (; i < count && acc * chunks < total * c; ++i) {
                acc += weight[i];
            }
            cut[c] = i;
        }
        bool ok = true;
        for (u32 c = 0; c < chunks; ++c) {
            ok &= cut[c + 1] > cut[c];
        }
        if (!ok) {
            for (u32 c = 1; c < chunks; ++c) {
                PS().busy[slots[c]].store(false, std::memory_order_release);
                slots[c] = ParSlots;
            }
            chunks = 1;
        } else {
            for (u32 c = 0; c < chunks; ++c) {
                ParState::ListCopy& lc = PS().lists[slots[c]];
                lc.batches.assign(all.begin() + cut[c], all.begin() + cut[c + 1]);
                const u64 array = reinterpret_cast<u64>(lc.batches.data());
                const u32 n = cut[c + 1] - cut[c];
                std::memcpy(lc.list.data(), &array, 8);
                std::memcpy(lc.list.data() + 8, &n, 4);
            }
            c_gsplit.fetch_add(1, std::memory_order_relaxed);
            c_gchunks.fetch_add(chunks, std::memory_order_relaxed);
        }
    }
    g_refuse[11][0].fetch_add(1, std::memory_order_relaxed); // taken
    g_refuse[11][1].fetch_add(batches, std::memory_order_relaxed);
    NativeDraw::HandOverTargets(ctx);
    const u32 c8_targets = R<u32>(ctx + 0x4484); // (C8d: the pass's colour targets, 5 or 6; the end state below does not write them)
    const u64 published_before = c_par_group_publish.load(std::memory_order_relaxed);
    ParPublishGroups(list, R<u32>(ctx + 0x47ac));
    const u64 published = c_par_group_publish.load(std::memory_order_relaxed) - published_before;
    if (R<u32>(ctx + 0x4480) != 4) {
        W<u32>(ctx + 0x4480, 4);
        W<u8>(ctx + 0x447c, R<u8>(ctx + 0x447c) | 1);
    }
    W<u64>(ctx + 0x68, head.v68);
    std::memset(reinterpret_cast<void*>(ctx + 0x580), 0, 0x400);
    std::memset(reinterpret_cast<void*>(ctx + 0x980), 0, 0x400);
    if (const u64 raster = R<u64>(rd + 0x3bf0); R<u64>(ctx + 0x46c8) != raster) {
        W<u64>(ctx + 0x46c8, raster);
        W<u8>(ctx + 0x46d8, 1);
    }
    W<u64>(ctx + 0x46e0, R<u64>(rd + 0x3c28));
    W<u32>(ctx + 0x46e8, flags != 0 ? head.last_flags : 0);
    W<u8>(ctx + 0x46ec, 1);
    ParTask task;
    static const bool moved_census = [] { const char* e = std::getenv("TLG_VKB_PAR_MOVED"); return e != nullptr && e[0] == '1'; }();
    if (moved_census) {
        struct Walk {
            u64 list;
            std::unordered_map<u64, std::pair<u64, u64>>* out;
        } walk{list, nullptr};
        task.moved = std::make_shared<std::unordered_map<u64, std::pair<u64, u64>>>();
        walk.out = task.moved.get();
        (void)NativeDraw::GuardedCall(
            [](void* p) {
                auto* w = static_cast<Walk*>(p);
                const u64 array = R<u64>(w->list);
                const u32 count = R<u32>(w->list + 8);
                for (u32 b = 0; b < count && b < 100000; ++b) {
                    const u64 batch = R<u64>(array + u64{b} * 8);
                    const u64 mesh = batch != 0 ? R<u64>(batch + 0x20) : 0;
                    const u64 render_data = mesh != 0 ? R<u64>(mesh + 0x38) : 0;
                    const u64 inner = render_data != 0 ? R<u64>(render_data + 0x20) : 0;
                    if (inner == 0) {
                        continue;
                    }
                    const u64 obj = R<u64>(R<u64>(batch + 0x68) + 0x130);
                    const u64 cb = obj != 0 ? (u64{R<u32>(obj + 0x60)} | u64{R<u32>(obj + 0x64) & 0xffu} << 32) : 0;
                    const u64 view = R<u64>(R<u64>(R<u64>(inner + 0x48) + 0x38) + 0x28);
                    const u64 vb = view != 0 && R<u64>(view + 0x30) != 0 ? R<u64>(R<u64>(view + 0x30) + 0x30) : 0;
                    (*w->out)[batch] = {cb, vb};
                }
            },
            &walk);
    }
    // C8 native leaves (TLG_C8_NATIVE_LEAVES=1, G-buffer family on): PS SRV 60's view lookup (FUN_01c59060) answered natively where the render data exists and
    // has no pending update (pilot), or the engine's answer compared with the native one (verify; W3's lookup counters); else the engine's (counted adapter)
    bool b60_engine = true;
    {
        namespace CC = Core::C8;
        const bool leaves = c8 && C8NativeLeavesOn() && CC::Live();
        std::optional<C8LookupScope> lookups; // (only with the leaves on: off, the lookup mode of the thread is not touched)
        if (leaves) {
            lookups.emplace(CC::PilotOn(CC::Pass::GBuffer), CC::VerifyOn(CC::Pass::GBuffer));
        }
        struct B60 {
            u64 args, value;
        } b60{args, 0};
        (void)NativeDraw::GuardedCall(
            [](void* p) {
                auto* b = static_cast<B60*>(p);
                const u64 object = HandleLookup(R<u64>(Global(GlobalObjectTable)), R<u64>(R<u64>(b->args + 0x2d0) + 0x30));
                b->value = object != 0 ? R<u64>(object + 0x48) : 0;
            },
            &b60);
        task.v_b60 = b60.value;
        b60_engine = !lookups.has_value() || !t_c8_native_lookup || t_c8_lookup_native == 0;
    }
    task.rd = rd;
    task.kind = 1;
    task.mode = mode, task.list = list, task.args = args, task.flags = flags, task.query_mode = query_mode;
    task.view = ParGView;
    task.slot = slot;
    // C8d: the mode, the live switch and the identity, decided here for every chunk (each chunk an instance: pass_index = chunk; one sequence number per pass).
    // Ineligible: a family switched off by a failed native draw; the A/B switch; the moved census (its checks belong to the legacy run); real buffer binds; the
    // bound test that skips the walk. Outcheck: at most one chunk per sampled pass (alternating), the others verify only.
    u8 c8_mode = 0;
    u64 c8_seq = 0;
    u32 c8_oc_chunk = ~0u;
    if (c8) {
        namespace CC = Core::C8;
        CC::Count(CC::Pass::GBuffer, CC::Counter::ViewsAttempted, chunks);
        for (u32 c = 0; c < chunks; ++c) {
            C8GB().kind_views[C8GbufKind(c, c8_targets)].fetch_add(1, std::memory_order_relaxed);
        }
        const char* why = C8GB().disabled.load(std::memory_order_relaxed) ? "family_disabled"
                          : !CC::Live()                                     ? "live_off"
                          : task.moved != nullptr                           ? "par_moved_census"
                          : ParRealBuffers()                                ? "par_real_buffers"
                          : Core::TestDelay::GSkip()                        ? "par_g_skip_test"
                                                                            : nullptr;
        if (why != nullptr) {
            for (u32 c = 0; c < chunks; ++c) {
                CC::Fallback(CC::Pass::GBuffer, why);
                CC::NoteCoverage(CC::Pass::GBuffer, C8GbufKind(c, c8_targets), 0, false, 0);
            }
        } else {
            c8_mode = CC::PilotOn(CC::Pass::GBuffer) ? 2 : CC::OutcheckOn(CC::Pass::GBuffer) ? 3 : 1;
            c8_seq = C8GB().seq.fetch_add(1, std::memory_order_relaxed);
            if (c8_mode == 3) {
                const u64 seen = C8GB().oc_seen.fetch_add(1, std::memory_order_relaxed);
                if (seen < 8 || seen % C8OC().every == 0) {
                    // (alternated over the sampled passes: `seen` itself is a multiple of `every` here, even when `every` is, so seen % chunks stayed 0)
                    c8_oc_chunk = static_cast<u32>(C8GB().oc_pick.fetch_add(1, std::memory_order_relaxed) % chunks);
                }
            }
            // the original calls this pass still makes on the render thread (adapters, per pass): the group publish (per published group batch), ParSend's ring
            // arena, the PS SRV 60 lookup
            if (!(c8_mode == 2 && C8OwnedArenaOn())) { // (C8 owned arena: a native instance takes none; a fallback's is counted on the worker)
                CC::NoteAdapter(CC::Pass::GBuffer, CC::AdapterKind::FrameRing);
            }
            if (published != 0) {
                CC::NoteAdapter(CC::Pass::GBuffer, CC::AdapterKind::GroupPublish, published);
            }
            if (b60_engine) {
                CC::NoteAdapter(CC::Pass::GBuffer, CC::AdapterKind::ViewLookup); // (PS SRV 60's view, looked up once per pass on this thread, carried in the task)
            }
        }
    }
    for (u32 c = 0; c < chunks; ++c) { // in order: each chunk's splice placeholder opens after the one before
        ParTask t = task;
        t.slot = slots[c];
        if (c8_mode != 0) {
            t.c8_mode = c8_mode;
            t.c8_kind = static_cast<u8>(C8GbufKind(c, c8_targets));
            t.c8_id = {.pass = Core::C8::Pass::GBuffer, .image = 0, .epoch = 0, .frame = c8_seq, .view = c8_targets, .pass_index = c};
            t.c8_oc = c == c8_oc_chunk;
            t.c8_chunks = static_cast<u8>(chunks);
        }
        ParSend(t);
    }
    return true;
}
// ------------------------------------------------------------------------------------------------- milestone 3: the slot-0 atlas clear owned by the slot task
/// The render thread, the pass not handed over: the clear now, in stream order before any inline drawing of the slot
void SpotClearNow() {
    if (!t_spot_clear.pending) {
        return;
    }
    t_spot_clear.pending = false;
    const Core::Vkb::QueueScope queue{Core::Vkb::GraphicsQueue}; // issue 74, as the B11 hook's clear
    const bool ok = Core::Vkb::ClearDepthStencil(t_spot_clear.view_id, 1, t_spot_clear.depth, 0);
    (ok ? OCS().render_thread : OCS().render_thread_refused).fetch_add(1, std::memory_order_relaxed);
}
/// The context as the loop leaves it: its prologue (the stage mode word and its dirty bit, no input layout) and its epilogue (no material block, the default raster state)
void ZPassEndState(u64 rd, u64 ctx) {
    if (R<u32>(ctx + 0x4480) != 4) {
        W<u32>(ctx + 0x4480, 4);
        W<u8>(ctx + 0x447c, R<u8>(ctx + 0x447c) | 1);
    }
    W<u64>(ctx + 0x68, 0);
    W<u64>(ctx + 0x980, 0);
    if (const u64 raster = R<u64>(rd + 0x3bf0); R<u64>(ctx + 0x46c8) != raster) {
        W<u64>(ctx + 0x46c8, raster);
        W<u8>(ctx + 0x46d8, 1);
    }
}
/// The engine's thread: hand the pass to the worker. False: nothing done (the caller runs the pass as before).
bool ParKick(u64 rd, u64 desc, u32 view) {
    if (Core::SceneCapture::t_draws != nullptr) [[unlikely]] {
        return false; // (offline cave dataset: this pass's draws are noted, in order, on this thread)
    }
    ParState& ps = PS();
    if ((ps.calls.fetch_add(1, std::memory_order_relaxed) & 255) == 0) {
        ParPublish();
    }
    // C8c (spot): every instance that reaches the hand-over with the family on is attempted; one the hand-over declines takes the inline generator or the
    // engine's loop on this thread (counted as a fallback by reason)
    const bool c8 = Core::C8::PassOn(Core::C8::Pass::Spot);
    float c8_scale = 0.0f;
    u32 c8_cache_bits = 0;
    const u32 c8_kind = c8 ? C8SpotKind(desc, view, &c8_scale, &c8_cache_bits) : 0;
    if (c8) {
        Core::C8::Count(Core::C8::Pass::Spot, Core::C8::Counter::ViewsAttempted);
        C8S().kind_views[c8_kind & 15].fetch_add(1, std::memory_order_relaxed);
    }
    const auto c8_decline = [&](const char* reason) {
        if (c8) {
            Core::C8::Fallback(Core::C8::Pass::Spot, reason);
            Core::C8::NoteCoverage(Core::C8::Pass::Spot, c8_kind, 0, false, 0);
        }
        return false;
    };
    if (ps.view_off[view].load(std::memory_order_relaxed) || ps.serial_next[view].exchange(false, std::memory_order_relaxed)) {
        return c8_decline("par_view_off_or_learn");
    }
    struct Head {
        u64 rd, desc, ctx;
        bool ok;
    } head{rd, desc, 0, false};
    // what the scan would refuse for the whole pass, read here (the worker has no way back once the pass is handed over)
    if (!NativeDraw::GuardedCall(
            [](void* p) {
                auto* h = static_cast<Head*>(p);
                h->ctx = R<u64>(h->rd + 0x2d8);
                h->ok = h->ctx != 0 && R<u64>(h->desc) != 0 && R<u32>(h->desc + 0x10) == 3 && R<u64>(h->rd + 0x8930) == 0;
            },
            &head) ||
        !head.ok) {
        return c8_decline("par_pass_refused");
    }
    // A P1b worker cannot ask the render thread to learn an absent key
    // after publishing its placeholder. Probe before copying or issuing
    // anything. Decline to HandlePass's normal scan, engine loop and Learn.
    // Restricted to legacy spot generation. A fresh worker scan still
    // protects against invalidation after publication.
    static const bool first_use=[] {
        const auto* v=std::getenv("TLG_SPOT_FIRST_USE");
        return v && v[0]=='1' && !v[1];
    }();
    if(first_use && !c8 && !Core::ShadowOwn::On()) {
        auto& state=S();
        Plan probe;
        ScanArgs scan{&probe,rd,desc,&state.table,true};
        CacheArgs cache{&state,rd};
        bool learned=false;
        {
            std::scoped_lock lock{state.mutex};
            learned=NativeDraw::GuardedCall([](void* p){CheckCacheImpl(*static_cast<CacheArgs*>(p));},&cache) &&
                    NativeDraw::GuardedCall([](void* p){ScanImpl(*static_cast<ScanArgs*>(p));},&scan) &&
                    probe.Ok();
        }
        if(!learned) {
            static std::atomic<u64> handed{};
            const auto n=++handed;
            if(n<=8 || !(n%128)) std::fprintf(stderr,"first-use declined before handoff %llu view=%u steps=%zu\n",
                  (unsigned long long)n,view,probe.steps.size());
            return false;
        }
    }
    const u32 slot = ParSnapshot(head.ctx, rd);
    if (slot == ParSlots) {
        return c8_decline("par_no_slot");
    }
    if (!ParCopyList(slot, desc, 0)) {
        PS().busy[slot].store(false, std::memory_order_release);
        return c8_decline("par_list_copy");
    }
    NativeDraw::HandOverTargets(head.ctx);
    const u64 ctx = head.ctx;
    const u64 published_before = c_par_group_publish.load(std::memory_order_relaxed);
    ParPublishGroups(R<u64>(desc), R<u32>(ctx + 0x47ac));
    const u64 published = c_par_group_publish.load(std::memory_order_relaxed) - published_before; // (this thread is the only publisher of cascade groups)
    // C8 rev3 (S1 spot view, TLG_C8_SPOT_VIEW=1): the publication point: the slot is cleared, the view constants and the group publish are done, the context
    // still holds A4h's state (before the end-state writes below). Taken: the C8c candidate path is off for this instance; refused: the existing paths.
    ParTask view_task;
    view_task.slot = slot;
    const u8 view_mode = SpotViewMode(view);
    const bool view_taken = view_mode != 0 && SpotViewKick(view_task, rd, desc, ctx, view, view_mode);
    ZPassEndState(rd, ctx);
    ParTask task;
    task.rd = rd;
    task.desc = desc;
    task.kind = 0;
    task.view = view;
    task.slot = slot;
    if (c8) {
        // the mode, the live switch and the identity, decided here (rule 6.2.1). Ineligible: a family switched off by a failed native draw; the A/B switch;
        // the engine's cached spot shadow states (+ 0xa41 bits; K4 / K5, never seen in the cave); scale > 1 (A4h's border quads after the pass)
        namespace CC = Core::C8;
        const char* why = C8S().disabled.load(std::memory_order_relaxed) ? "family_disabled"
                          : !CC::Live()                                   ? "live_off"
                          : c8_cache_bits != 0                            ? "cached_light_view"
                          : c8_scale > 1.0f                               ? "border_scale"
                                                                          : nullptr;
        task.c8_kind = static_cast<u8>(c8_kind & 15);
        if (why != nullptr && Core::ShadowCensus::On()) [[unlikely]] {
            Core::ShadowCensus::NoteSpotSkipped(why, view, c8_kind); // (exp-shadow-scene census)
        }
        if (why != nullptr) {
            task.c8_mode = 0;
            CC::Fallback(CC::Pass::Spot, why);
            CC::NoteCoverage(CC::Pass::Spot, c8_kind, 0, false, 0);
        } else {
            task.c8_mode = CC::PilotOn(CC::Pass::Spot) ? 2 : CC::OutcheckOn(CC::Pass::Spot) ? 3 : 1;
            task.c8_id = {.pass = CC::Pass::Spot,
                          .image = 0,
                          .epoch = 0,
                          .frame = C8S().seq.fetch_add(1, std::memory_order_relaxed),
                          .view = static_cast<u64>((view - 1) & 3u),
                          .pass_index = 0};
            // the original calls this instance still makes on the render thread (adapters, per pass): A4h's clear, view constants and depth decompress around
            // the hook, the group publish (per published group batch), ParSend's worker ring arena
            // (C8 native leaves, TLG_C8_NATIVE_LEAVES=1: A4h made the clear itself and leaves the decompress out; NativeRenderFrame::SpotNativeLeaves)
            const u32 leaves = Core::NativeRenderFrame::SpotNativeLeaves();
            if ((leaves & 1) == 0) {
                CC::NoteAdapter(CC::Pass::Spot, CC::AdapterKind::AtlasClear);
            }
            if (!(C8NativeLeavesOn() && CC::PilotOn(CC::Pass::Spot))) { // (C8 native leaves: the pilot's view constants leaf notes an engine update it leaves itself)
                CC::NoteAdapter(CC::Pass::Spot, CC::AdapterKind::ViewConstants);
            }
            if ((leaves & 2) == 0) {
                CC::NoteAdapter(CC::Pass::Spot, CC::AdapterKind::DecompressDepth);
            }
            if (!(task.c8_mode == 2 && C8OwnedArenaOn())) { // (C8 owned arena: a native instance takes none; a fallback's is counted on the worker)
                CC::NoteAdapter(CC::Pass::Spot, CC::AdapterKind::FrameRing);
            }
            if (published != 0) {
                CC::NoteAdapter(CC::Pass::Spot, CC::AdapterKind::GroupPublish, published);
            }
        }
    }
    (void)published;
    if (view_taken) {
        task.c8_mode = 0; // (the rev3 view replaces the C8c candidate for this instance; the C8c counters above saw the attempt)
        task.view_mode = view_task.view_mode;
        task.view_input = std::move(view_task.view_input);
        task.view_plan = std::move(view_task.view_plan);
        task.view_ticket = view_task.view_ticket;
        task.view_culled = std::move(view_task.view_culled);
        task.view_swap_dsv = view_task.view_swap_dsv;
        // (r3p5: these were set on view_task by SpotViewKick but never carried over, so the delayed-worker test never fired and the kick-time worker
        // choice was lost; carry every view field)
        task.view_plan_hash = view_task.view_plan_hash;
        task.view_kick_present = view_task.view_kick_present;
        task.view_delay = view_task.view_delay;
        task.view_epoch_at_kick = view_task.view_epoch_at_kick;
        task.view_late_plan = std::move(view_task.view_late_plan);
        task.target_worker = view_task.target_worker;
        task.view_published_ns = view_task.view_published_ns;
        task.view_oc_vctl = view_task.view_oc_vctl;
        task.view_oc_keep_legacy = view_task.view_oc_keep_legacy;
        task.view_verify = view_task.view_verify;
    }
    std::optional<u32> own_light; // exp-shadow-scene: the light view ours knows this one as (its place in the scene's chain; the atlas slot may be any)
    if (Core::ShadowOwn::Live() && !view_taken && task.c8_mode == 0) {
        struct A { u64 desc, frame_view; } a{desc, 0};
        if (NativeDraw::GuardedCall([](void* p) { auto* a = static_cast<A*>(p); a->frame_view = R<u64>(a->desc + 0x28); }, &a)) {
            own_light = Core::ShadowOwn::LightOf(a.frame_view);
        }
        if (!own_light && view == 1) {
            own_light = 0; // (slot 0 and nobody published it: the attempt is made and its refusal counted)
        }
    }
    if (own_light) { // exp-shadow-scene S7: uncached, no border step
        float scale = 0.0f;
        u32 cache_bits = 0;
        (void)C8SpotKind(desc, view, &scale, &cache_bits);
        task.own_shadow = cache_bits == 0 && scale <= 1.0f;
        task.own_light = *own_light;
        if (Core::LightingOwn::Checking()) task.lighting_frame=Core::LightingOwn::Atlas();
        if (task.own_shadow && Core::ShadowOwn::CheckOn()) {
            static std::array<std::atomic<u64>, Core::ShadowOwn::MostLights> seq{};
            task.own_seq = seq[*own_light].fetch_add(1, std::memory_order_relaxed);
            if (*own_light == 0) {
                task.view_verify = Core::C8::Verify::KickDecide(0, task.own_seq, OwnShadowSlotView(task));
            } else if (Core::C8::Verify::WantSlot(0)) { // (the same frames: the slot's raw comparison alone, /stats outcheck view 0x60000 + light; the light mask's dual run knows the first light only)
                task.view_verify.want = true, task.view_verify.control = Core::C8::Verify::SpotControlFor(0);
            }
        }
    }
    if (t_spot_clear.pending) { // milestone 3: the clear goes with the task (the worker makes it first, in this placeholder)
        task.own_clear = true, task.own_clear_view = t_spot_clear.view_id, task.own_clear_depth = t_spot_clear.depth;
        t_spot_clear.pending = false;
        OCS().handed_to_task.fetch_add(1, std::memory_order_relaxed);
    }
    ParSend(task);
    return true;
}
} // namespace

bool SpotClearOwnable() {
    // 1: the slot task owns the clear; 2 (r3m3, validation): every other slot-0 pass, the original engine clear on the others (compared by S0)
    static const int sw = [] { const char* e = std::getenv("TLG_C8_VIEW_OWN_CLEAR"); return e == nullptr ? 0 : e[0] == '1' ? 1 : e[0] == '2' ? 2 : 0; }();
    if (Core::ShadowOwn::Live() && Cfg().on && Core::Vkb::SkipEnginePs4()) { // exp-shadow-scene S7: our pass clears the slot itself; the worker does it when the game's path draws
        return true;
    }
    if (sw == 0 || !Cfg().on || !Core::C8::View::On() || !Core::Vkb::SkipEnginePs4()) {
        return false;
    }
    static std::atomic<u64> alternate{0};
    return sw == 1 || (alternate.fetch_add(1, std::memory_order_relaxed) & 1) == 0;
}
void OwnShadowKick(u64 rd, u64 frame_view, u32 view_type) {
    ParState& ps = PS();
    ParTask task;
    task.rd = rd, task.desc = 0, task.kind = 0, task.view = view_type, task.own_taken = true;
    if (Core::LightingOwn::Checking()) {
        task.lighting_frame=Core::LightingOwn::Atlas();
        task.own_light=Core::ShadowOwn::LightOf(frame_view).value_or(~0u);
    }
    task.own_in = {.frame_view = frame_view, .view_type = view_type, .only_ours = true};
    const u64 ctx = R<u64>(rd + 0x2d8);
    OwnShadowInputs(task.own_in, ctx, rd);
    // what later passes see of this one, as after the game's own hand-over
    NativeDraw::HandOverTargets(ctx);
    ParPublishGroups(frame_view + 0x478, R<u32>(ctx + 0x47ac)); // (the list holds the instance groups)
    ZPassEndState(rd, ctx);
    if (t_spot_clear.pending) { // (ours clears with its own pass)
        t_spot_clear.pending = false;
        OCS().handed_to_task.fetch_add(1, std::memory_order_relaxed);
    }
    for (u32 i = 0; i < ParSlots; ++i) { // a place among the worker's passes: no copy is made into it
        bool expected = false;
        if (ps.busy[i].compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
            task.slot = i;
            ParSend(task);
            return;
        }
    }
    ps.no_slot.fetch_add(1, std::memory_order_relaxed);
    Core::Vkb::Graphics::FlushBatch(); // (no place: on this thread, behind what it has recorded)
    if (OwnShadowDrawIn(task.own_in) && task.lighting_frame) task.lighting_frame->Shadow(task.own_light);
}
bool SortedForwardState(u64 rd,u64 camera,u64 env,u32 count,bool apply) {
    if (!rd || !camera || !env || !count || Core::C8::PassOn(Core::C8::Pass::Forward)) return false;
    FPlan plan;
    plan.render_device=rd;
    plan.a1=env;
    plan.a2=camera;
    FScanArgs scan{&plan,camera+0x760};
    {
        std::scoped_lock lock{S().mutex};
        if(!NativeDraw::GuardedCall([](void* data){ScanForwardPass(*static_cast<FScanArgs*>(data));},&scan) ||
           !plan.Ok() || plan.batches.size()!=count || plan.steps.size()!=count) return false;
        for(u32 i=0;i<count;++i) {
            const auto& b=plan.batches[i];
            if(b.special || b.level.first_step!=i || b.level.step_count!=1 ||
               (!b.valid_first && b.base_vertex)) return false;
        }
    }
    if(!apply) return true;
    // Keep the original prologue, refs, material updates, counters and exit
    // state. This adapter cannot issue any of the legacy indexed draws.
    Target live;
    live.live=true;
    live.base=reinterpret_cast<u8*>(plan.ctx);
    live.indexed_site=ForwardIndexedSite;
    live.indexed_a4=1;
    live.c8_z_fn=[](void*,Target& t,u32,u32 kind,u64 n,u64 first,u64 base) {
        const auto ctx=reinterpret_cast<u64>(t.base);
        NativeDraw::TargetSideEffects(6,reinterpret_cast<const u64*>(ctx+0x4488),R<u64>(ctx+0x44d0),R<u32>(ctx+0x47ac));
        NativeDraw::DrawContextEffects(ctx,kind,n,first,base,true);
        return true;
    };
    GenerateForward(live,plan);
    return true;
}
bool ForwardDepthState(u64 rd, u64 camera, u32 draws, const ForwardMatch& matches, bool apply) {
    // The camera loop is serial. Reuse its exact per-draw CPU effects, including
    // material bindings, shader references, variant stores and statistics.
    // The +760 list stays live for S16 and is a veto, never the source of our plan.
    if (!Enabled() || !draws) return false;
    const std::array<u64,6> desc{camera+0x760,0,0,0,3,0};
    auto& s=S();
    Plan plan;
    struct Check {
        ScanArgs scan;
        u32 draws;
        const ForwardMatch& match;
        bool valid{};
    } check{{&plan,rd,reinterpret_cast<u64>(desc.data()),&s.table},draws,matches};
    {
        std::scoped_lock lock{s.mutex};
        if (!NativeDraw::GuardedCall([](void* data){
            auto& c=*static_cast<Check*>(data);
            ScanImpl(c.scan);
            const auto& p=*c.scan.plan;
            if (!p.Ok() || p.batches.size()!=c.draws || p.steps.size()!=c.draws ||
                p.group_batches || p.group_batches_skipped) return;
            for (u32 i=0;i<c.draws;++i) {
                const auto& b=p.batches[i];
                const auto& step=p.steps[i];
                if (b.only_580 || b.group || b.special || b.visibility || b.first_step!=i || b.step_count!=1 ||
                    !step.variant || step.variant!=R<u64>(R<u64>(step.record+0x28)+0x48) ||
                    !c.match(i,R<u64>(b.batch+0x70),step.material,R<u32>(step.record+0x10),
                             R<u32>(step.record+0x14)*3u,(R<u32>(step.material+0xd4)&0x2e)!=0)) return;
            }
            c.valid=true;
        },&check) || !check.valid) return false;
    }
    if (!apply) return true;
    NativeDraw::TargetSideEffects(0,nullptr,R<u64>(plan.ctx+0x44d0),R<u32>(plan.ctx+0x47ac));
    Target live;
    live.live=true;
    live.base=reinterpret_cast<u8*>(plan.ctx);
    live.c8_z_fn=[](void*,Target& t,u32,u32,u64 count,u64 first,u64 a3) {
        NativeDraw::DrawContextEffects(reinterpret_cast<u64>(t.base),0,count,first,a3,true);
        return true;
    };
    Generate(live,plan);
    return true;
}
void GBufferDrawnByOurs(u64 rd, u64 list, u64 flags, u32 draws, u64 triangles) {
    struct Head {
        u64 rd, list, flags, ctx, v68;
        u32 last_flags;
    } head{rd, list, flags, 0, 0, 0};
    if (!NativeDraw::GuardedCall([](void* p) { // (what ParKickG takes from the list for the end state)
            auto* h = static_cast<Head*>(p);
            h->ctx = R<u64>(h->rd + 0x2d8), h->v68 = R<u64>(h->rd + 0x3d90), h->last_flags = static_cast<u32>(h->flags);
            if (const auto* end=Core::GeometryOwn::ExitFor(h->list-0x478)) {
                using Slot=lighting::GeometryExit::Slot;
                h->last_flags=end->Stencil(h->last_flags);
                switch (end->Binding(R<s32>(h->rd+0x38e0)==0)) {
                case Slot::Clear: h->v68=0; break;
                case Slot::Group: h->v68=R<u64>(h->rd+0x3da8); break;
                case Slot::Default: break;
                }
                return;
            }
            const u64 array = R<u64>(h->list);
            const u32 count = std::min(R<u32>(h->list + 8), 100000u);
            for (u32 b = count; b-- > 0;) {
                const u64 batch = R<u64>(array + u64{b} * 8);
                if (batch == 0) {
                    continue;
                }
                if (b == count - 1) {
                    h->last_flags = (static_cast<u32>(R<u16>(batch + 0x66) & 4) << 4) | static_cast<u32>(h->flags);
                }
                if (R<u64>(batch + 0x20) != 0) {
                    h->v68 = R<u64>(batch + 0x38) != 0 ? (R<s32>(h->rd + 0x38e0) == 0 ? R<u64>(h->rd + 0x3da8) : R<u64>(h->rd + 0x3d90)) : 0;
                    break;
                }
            }
        }, &head) || head.ctx == 0) {
        return;
    }
    const u64 ctx = head.ctx;
    NativeDraw::HandOverTargets(ctx);
    ParPublishGroups(list, R<u32>(ctx + 0x47ac));
    if (R<u32>(ctx + 0x4480) != 4) {
        W<u32>(ctx + 0x4480, 4);
        W<u8>(ctx + 0x447c, R<u8>(ctx + 0x447c) | 1);
    }
    W<u64>(ctx + 0x68, head.v68);
    std::memset(reinterpret_cast<void*>(ctx + 0x580), 0, 0x400);
    std::memset(reinterpret_cast<void*>(ctx + 0x980), 0, 0x400);
    if (const u64 raster = R<u64>(rd + 0x3bf0); R<u64>(ctx + 0x46c8) != raster) {
        W<u64>(ctx + 0x46c8, raster);
        W<u8>(ctx + 0x46d8, 1);
    }
    W<u64>(ctx + 0x46e0, R<u64>(rd + 0x3c28));
    W<u32>(ctx + 0x46e8, flags != 0 ? head.last_flags : 0);
    W<u8>(ctx + 0x46ec, 1);
    PS().pend_draws.fetch_add(draws, std::memory_order_relaxed); // (the device's draw counters, as the original's)
    PS().pend_triangles.fetch_add(static_cast<s64>(triangles), std::memory_order_relaxed);
}
void ArmSpotClear(u64 view_id, float depth) {
    t_spot_clear = {.pending = true, .view_id = view_id, .depth = depth};
    OCS().armed.fetch_add(1, std::memory_order_relaxed);
}
bool DisarmSpotClear(bool count_lost) {
    if (!t_spot_clear.pending) {
        return false;
    }
    t_spot_clear.pending = false; // (never consumed: the slot was drawn without it; counted, must stay 0)
    if (count_lost) {
        OCS().lost.fetch_add(1, std::memory_order_relaxed);
    }
    return true;
}
// P1b can omit an unknown StepKey until a later serial
// call learns it. Invoke the original entry on the render thread *before*
// ParKick, when the complete camera list is still available. Keep R in
// the game, including on an aborted check or a deliberately damaged N.
static bool SerialSpotReference(u64 rd,u64 desc,u64 original) {
    namespace O=Core::Vkb::Stream::Outcheck;
    namespace G=Core::Vkb::Graphics;
    static const bool enabled=[] {
        const auto* e=std::getenv("TLG_SHADOW_SERIAL_REFERENCE");
        return e && e[0]=='1';
    }();
    if (!Core::ShadowOwn::On() || !Core::ShadowOwn::Live() || Core::SceneCapture::t_draws) return false;
    const bool compare=enabled && Core::ShadowOwn::CheckOn();
    struct Read {
        u64 rd,desc,ctx{},camera{};
        u32 view{};
    } a{rd,desc};
    if (!NativeDraw::GuardedCall([](void* p){
        auto& a=*static_cast<Read*>(p);
        a.view=R<u32>(a.desc+8);
        if ((a.view==1 || a.view==2) && R<u32>(a.desc+0x10)==3 && R<u64>(a.desc)) {
            a.ctx=R<u64>(a.rd+0x2d8);
            a.camera=R<u64>(a.desc+0x28);
        }
    },&a) || !a.ctx || !a.camera) return false;
    float scale{};
    u32 cache_bits{};
    (void)C8SpotKind(desc,a.view,&scale,&cache_bits);
    if (cache_bits || !(scale<=1.0f)) return false;
    const auto light=Core::ShadowOwn::LightOf(a.camera);
    if (!light || *light>=2 || Core::ShadowOwn::Owns(a.camera)) return false;
    // If the planner declined, the scene thread kept the original list.
    // Send it through the complete loop even outside the diagnostic.
    const bool fallback=!Core::ShadowOwn::PublishedFor(*light,a.camera);
    if (!compare && !fallback) return false;
    static std::array<std::atomic<u64>,2> counters{};
    const u64 seq=++counters[*light];
    bool control=!fallback && (seq%16)==0;
    Core::ShadowOwn::PassIn pass{.frame_view=a.camera,.view_type=a.view,.check=seq,.leave_one_out=control};
    OwnShadowInputs(pass,a.ctx,rd);
    if (!pass.dsv_view) return false;
    // Query only. Never use the scan to supply the reference or candidate.
    State& state=S();
    Plan observation;
    ScanArgs scan{&observation,rd,desc,&state.table,true};
    struct Tally {
        ScanArgs* scan;
        size_t unknown{},ambiguous{},incomplete{};
    } tally{&scan};
    {
        std::scoped_lock lock{state.mutex};
        CacheArgs cache{&state,rd};
        if (NativeDraw::GuardedCall([](void* p){CheckCacheImpl(*static_cast<CacheArgs*>(p));},&cache))
            if (!NativeDraw::GuardedCall([](void* p){
                auto& t=*static_cast<Tally*>(p);
                ScanImpl(*t.scan);
                for (const auto& step:t.scan->plan->steps) {
                    if (!step.variant) {
                        if (t.scan->table->contains(step.key)) ++t.ambiguous;
                        else ++t.unknown;
                    } else if (!R<u64>(step.variant+8) || !R<u64>(step.variant+0x18)) ++t.incomplete;
                }
            },&tally)) observation.scanned=false;
    }
    const size_t missing=tally.unknown+tally.ambiguous+tally.incomplete;
    // Keep first-use samples intact. Controls belong on warm frames.
    if (missing) pass.leave_one_out=control=false;
    if (compare && !fallback && !missing && observation.scanned && seq%4) return false;
    SpotClearNow();
    G::FlushBatch();
    const O::Target target{.view_id=pass.dsv_view,.depth=true};
    const O::Meta meta{.frame=Core::DebugServer::PresentCount(),.view=0x6d000u+*light,
        .seq=seq,.control=control,.tolerant=[](const O::PlaneView& v) {
            if (v.stencil) return;
            size_t diff=0,active=0;
            if (v.texel==4 && v.layers==1 && v.width==2048 && v.height==2048) {
                for (u64 k=0;k<2048ull*2048;++k) {
                    u32 r{},n{};
                    std::memcpy(&r,v.ref+4*k,4);
                    std::memcpy(&n,v.native+4*k,4);
                    diff+=r!=n;
                    active+=r!=0x3f800000u;
                }
            }
            std::fprintf(stderr,"serial-depth light=%u seq=%llu control=%d exact=%d pixels=%zu active=%zu\n",
                unsigned(v.meta->view-0x6d000u),(unsigned long long)v.meta->seq,int(v.meta->control),
                int(v.exact_equal),diff,active);
        },.tag=missing||fallback ? 1u : 0u,.keep_reference=true,.verify_restored=true};
    const char* why=nullptr;
    auto* check=compare ? O::Begin({&target,1},meta,why) : nullptr;
    using Loop=void(PS4_SYSV_ABI*)(u64,u64);
    std::vector<ShadowOwn::SerialBinding> bound;
    if (check && !fallback && !control && observation.scanned) {
        bound.reserve(observation.steps.size());
        ShadowOwn::serialBindings=&bound;
    }
    {
        // This fallback precedes ParKick, so the worker timer never runs.
        // Never credit a comparison-only reference as a fallback.
        const ShadowOwn::GameTimer gpu_time{fallback && !compare ? *light : ~0u};
        reinterpret_cast<Loop>(original)(rd,desc);
        ShadowOwn::serialBindings=nullptr;
        G::FlushBatch();
    }
    if (observation.scanned && !observation.steps.empty()) {
        std::scoped_lock lock{state.mutex};
        CacheArgs cache{&state,rd};
        LearnArgs learn{&observation,&state};
        if (NativeDraw::GuardedCall([](void* p){CheckCacheImpl(*static_cast<CacheArgs*>(p));},&cache))
            (void)NativeDraw::GuardedCall([](void* p){LearnImpl(*static_cast<LearnArgs*>(p));},&learn);
    }
    const bool learned=fallback && Core::ShadowOwn::ObserveFallback(*light,pass);
    if (!compare) return true;
    bool drew=false;
    if (check) {
        O::Check* extra{};
        std::vector<ShadowOwn::BoundVersion> versions;
        auto join=std::tie(observation,bound,versions);
        if (!bound.empty() && NativeDraw::GuardedCall([](void* arg) {
            auto& [plan,records,out]=*static_cast<std::tuple<Plan&,decltype(bound)&,decltype(versions)&>*>(arg);
            for (const auto& batch:plan.batches) if (!batch.group) {
                for (u32 j=0;j<batch.step_count;++j) {
                    const auto& step=plan.steps[batch.first_step+j];
                    const u32 first=R<u32>(step.record+0x10), count=R<u32>(step.record+0x14)*3u;
                    const u64 owner=R<u64>(step.material+0x38);
                    if (!owner) continue;
                    for (const auto& b:records) {
                        if (b.object!=batch.pass_object_288 || !b.vertex || b.vertex!=b.pixel ||
                            b.count!=count || b.first!=first) continue;
                        for (unsigned slot=0;slot<3;++slot) if (b.vertex==R<u64>(owner+0xc0+slot*0xb0)) {
                            out.push_back({R<u64>(batch.batch+0x70),step.material,b.vertex,first,count});
                            break;
                        }
                    }
                }
            }
        },&join) && !versions.empty()) {
            O::Meta side{.frame=meta.frame,.view=0x6e000u+*light,.seq=seq,.control=true,
                .tolerant=[](const O::PlaneView& v) {
                    if (!v.stencil) std::fprintf(stderr,"serial-version light=%u seq=%llu exact=%d\n",
                        unsigned(v.meta->view-0x6e000u),(unsigned long long)v.meta->seq,int(v.exact_equal));
                },.keep_reference=true};
            extra=O::Begin({&target,1},side,why);
            if (extra) {
                O::Reference(extra);
                pass.packed_probe=&extra;
                pass.versions=&versions;
            }
        }
        O::Reference(check);
        Core::ShadowOwn::Drawn result;
        drew=!fallback && Core::ShadowOwn::Draw(pass,result);
        if (extra) O::Abort(extra,"declined serial material diagnostic");
        if (drew) O::Finish(check);
        else O::Abort(check,fallback?"serial_unplanned":"serial_native_refused");
    }
    std::fprintf(stderr,"serial-engine entry=01c74a00 light=%u seq=%llu frame=%llu control=%d scanned=%d steps=%zu missing=%zu unknown=%zu ambiguous=%zu incomplete=%zu fallback=%d observed=%d compared=%d reason=%s\n",
        unsigned(*light),(unsigned long long)seq,(unsigned long long)meta.frame,int(control),
        int(observation.scanned),observation.steps.size(),missing,
        tally.unknown,tally.ambiguous,tally.incomplete,int(fallback),int(learned),int(drew),
        check?(drew?"none":fallback?"unplanned":"native-refused"):(why?why:"no-check"));
    return true;
}
bool HandlePass(u64 render_device, u64 desc, u64 original_loop) {
    const Config& cfg = Cfg();
    if (!cfg.on || original_loop == 0) {
        SpotClearNow(); // milestone 3 (before the engine's loop draws the slot)
        return false;
    }
    using Loop = void(PS4_SYSV_ABI*)(u64, u64);
    if (SerialSpotReference(render_device,desc,original_loop)) return true;
    if (ParOn() && Core::Vkb::Stream::RecorderOn()) { // P1: the cascades on the worker
        struct ViewArgs {
            u64 desc;
            u32 view;
        } va{desc, 0xffffffffu};
        if (NativeDraw::GuardedCall([](void* p) { auto* v = static_cast<ViewArgs*>(p); v->view = static_cast<u32>(R<u64>(v->desc + 8)); }, &va) && (va.view == 1 || va.view == 2) &&
            cfg.views[va.view] && ParKick(render_device, desc, va.view)) {
            return true; // (a pending slot-0 clear went with the task: ParKick hands it over at its ParSend)
        }
    }
    SpotClearNow(); // milestone 3: the pass is drawn here or by the engine's loop: the clear first
    State& s = S();
    Plan plan;
    ScanArgs scan_args{&plan, render_device, desc, &s.table};
    // the scan and the learning read the engine's objects: guarded, and under the state lock for the table
    bool handled_view = false;
    {
        std::scoped_lock lock{s.mutex};
        u32 view = 0xffffffffu;
        struct HeaderArgs {
            u64 desc;
            u32 view;
        } header{desc, view};
        if (!NativeDraw::GuardedCall([](void* p) { auto* h = static_cast<HeaderArgs*>(p); h->view = static_cast<u32>(R<u64>(h->desc + 8)); }, &header)) {
            return false;
        }
        view = header.view;
        handled_view = view < cfg.views.size() && cfg.views[view];
        if (!handled_view) {
            if (Core::C8::PassOn(Core::C8::Pass::ZPass) && C8ZView(view)) {
                C8ZDecline(view, "generator_view_off", 0, true); // (C8e: the engine's loop runs it)
            }
            return false;
        }
        CacheArgs cache_args{&s, render_device};
        if (!NativeDraw::GuardedCall([](void* p) { CheckCacheImpl(*static_cast<CacheArgs*>(p)); }, &cache_args)) {
            ++s.scan_faults;
        }
        ViewStats& vs = s.views[view];
        ++vs.passes;
        struct KindArgs {
            u64 desc;
            u32 kind;
        } kind_args{desc, 0xffffffffu};
        if (NativeDraw::GuardedCall([](void* p) { auto* k = static_cast<KindArgs*>(p); k->kind = R<u32>(k->desc + 0x10); }, &kind_args)) {
            ++vs.kinds[kind_args.kind];
        }
        if (vs.disabled) {
            plan.Decline("generator switched off for this view type by a verify difference");
        } else if (!Timed(CallId::ScanDepth, [&] { return NativeDraw::GuardedCall([](void* p) { ScanImpl(*static_cast<ScanArgs*>(p)); }, &scan_args); })) {
            ++s.scan_faults;
            ++vs.not_scanned;
            plan.scanned = false;
            plan.steps.clear();
            plan.batches.clear();
            plan.Decline("scan faulted");
        }
        plan.view_type = view;
        if (!plan.Ok()) {
            for (const char* r : plan.reasons) {
                ++vs.declines[r];
            }
        }
    }
    ViewStats* stats = nullptr;
    {
        std::scoped_lock lock{s.mutex};
        stats = &s.views[plan.view_type];
        if (plan.Ok()) {
            ++stats->eligible;
        }
    }
    // C8e (TLG_C8_PASSES=zpass): the render thread's Z views 0 / 5 / 6 / 7 under the family (C8ZPass: false is a fallback before anything was done)
    const bool c8z = Core::C8::PassOn(Core::C8::Pass::ZPass) && C8ZView(plan.view_type);
    if (plan.Ok()) {
        if (!c8z || !C8ZPass(plan)) {
            Target live;
            live.live = true;
            live.base = reinterpret_cast<u8*>(plan.ctx);
            Timed(CallId::PassDepth, [&] { Generate(live, plan); });
        }
        std::scoped_lock lock{s.mutex};
        ++stats->generated;
        stats->generated_batches += plan.batches.size();
        stats->generated_draws += plan.steps.size();
        stats->group_batches += plan.group_batches;
        stats->group_batches_skipped += plan.group_batches_skipped;
        return true;
    }
    if (c8z) {
        C8ZDecline(plan.view_type, "generator_declined", plan.steps.size(), true); // (the engine's loop runs it, and the generator learns from it)
    }
    reinterpret_cast<Loop>(original_loop)(render_device, desc);
    // learn what the loop chose
    {
        std::scoped_lock lock{s.mutex};
        ++stats->loop_passes;
        if (plan.scanned && !plan.steps.empty()) {
            CacheArgs cache_args{&s, render_device};
            if (!NativeDraw::GuardedCall([](void* p) { CheckCacheImpl(*static_cast<CacheArgs*>(p)); }, &cache_args)) {
                ++s.scan_faults;
            }
            LearnArgs learn_args{&plan, &s};
            if (!NativeDraw::GuardedCall([](void* p) { LearnImpl(*static_cast<LearnArgs*>(p)); }, &learn_args)) {
                ++s.learn_faults;
            }
        }
    }
    return true;
}

bool GBufferEnabled() {
    return GCfg().on;
}

bool HandleGBuffer(u64 render_device, u64 mode, u64 list, u64 args, u64 flags, u64 query_mode, u64 param7, u64 original_loop) {
    const GConfig& cfg = GCfg();
    if (!cfg.on || original_loop == 0) {
        return false;
    }
    (void)param7;
    using Loop = void(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64, u64, u64);
    if (Core::SceneCapture::t_draws == nullptr && ParOn() && ParGOn() && Core::Vkb::Stream::RecorderOn() && ParKickG(render_device, mode, list, args, flags, query_mode)) {
        return true; // P2: the pass is the worker's
    }
    State& s = S();
    GStats& gs = GS();
    GPlan plan;
    plan.mode = static_cast<u32>(mode);
    plan.flags = static_cast<u32>(flags);
    plan.query_mode = static_cast<u32>(query_mode);
    GScanArgs scan_args{&plan, render_device, list, args};
    {
        std::scoped_lock lock{s.mutex};
        ++gs.v.passes;
        ++gs.arguments[static_cast<u32>(mode) * 1000 + static_cast<u32>(query_mode)];
        if (gs.v.disabled) {
            plan.Decline("generator switched off by a verify difference");
        } else if (!Timed(CallId::ScanGBuffer, [&] { return NativeDraw::GuardedCall([](void* p) { ScanGBuffer(*static_cast<GScanArgs*>(p)); }, &scan_args); })) {
            ++gs.v.not_scanned;
            plan.scanned = false;
            plan.Decline("scan faulted");
        }
        if (!plan.Ok()) {
            for (const char* r : plan.reasons) {
                ++gs.v.declines[r];
            }
        }
    }
    if (plan.Ok()) {
        std::scoped_lock lock{s.mutex};
        ++gs.eligible;
    }
    // W4 / C8l (TLG_GEN_MODE1=1; TLG_C8_PASSES=gbuffer_mode1): S6's mode 1 list (the generator's mode 1 binding order; the family over it)
    const bool m1 = plan.mode == 1;
    const bool c8m1 = m1 && Core::C8::PassOn(Core::C8::Pass::GBufferMode1);
    if (m1) {
        GMode1Stats& m = GM1();
        m.passes.fetch_add(1, std::memory_order_relaxed);
        if (plan.Ok()) {
            m.generated.fetch_add(1, std::memory_order_relaxed);
            m.draws.fetch_add(plan.steps.size(), std::memory_order_relaxed);
            for (const GBatch& gb : plan.batches) {
                m.pair_batches.fetch_add(gb.has_mesh && gb.pair ? 1 : 0, std::memory_order_relaxed);
                m.vb_batches.fetch_add(gb.has_mesh && !gb.pair ? 1 : 0, std::memory_order_relaxed);
                m.skipped_batches.fetch_add(!gb.has_mesh ? 1 : 0, std::memory_order_relaxed);
                m.tail_batches.fetch_add(gb.m1_tail ? 1 : 0, std::memory_order_relaxed);
            }
        }
    }
    if (plan.Ok()) {
        if (m1 && GenMode1Check() && GenMode1Proof(plan, original_loop, mode, list, args, flags, query_mode, param7)) {
            // (W4 port proof: the list ran twice, the engine's loop (R) and the generator (N); N's output is the frame's)
        } else if (!c8m1 || !C8M1Pass(plan)) {
            Target live;
            live.live = true;
            live.base = reinterpret_cast<u8*>(plan.ctx);
            live.indexed_site = GBufferIndexedSite;
            live.indirect_site = GBufferIndirectSite;
            live.indexed_a4 = 0;
            Timed(CallId::PassGBuffer, [&] { GenerateGBuffer(live, plan, plan.flags); });
        }
        std::scoped_lock lock{s.mutex};
        ++gs.v.generated;
        gs.v.generated_batches += plan.batches.size();
        gs.v.generated_draws += plan.steps.size();
        gs.v.group_batches += plan.group_batches;
        return true;
    }
    if (c8m1) {
        C8M1Decline("generator_declined", plan.steps.size());
        Core::C8::NoteLegacy(Core::C8::Pass::GBufferMode1, Core::C8::LegacyKind::EngineLoop, 1, Core::C8::LegacyScope::Fallback);
    }
    reinterpret_cast<Loop>(original_loop)(render_device, mode, list, args, flags, query_mode, param7);
    std::scoped_lock lock{s.mutex};
    ++gs.v.loop_passes;
    return true;
}

bool ForwardEnabled() {
    return FCfg().on;
}

bool HandleForward(u64 render_device, u64 a1, u64 a2, u64 list, u64 mode, u64 original_loop) {
    const FConfig& cfg = FCfg();
    if (!cfg.on || original_loop == 0) {
        return false;
    }
    using Loop = void(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64);
    State& s = S();
    FStats& fs = FS();
    FPlan plan;
    plan.render_device = render_device;
    plan.a1 = a1;
    plan.a2 = a2;
    plan.mode = static_cast<u32>(mode);
    last_forward_ctx.store(R<u64>(render_device + 0x2d8), std::memory_order_relaxed);
    FScanArgs scan_args{&plan, list};
    {
        std::scoped_lock lock{s.mutex};
        ++fs.v.passes;
        if (fs.v.disabled) {
            plan.Decline("generator switched off by a verify difference");
        } else if (!Timed(CallId::ScanForward, [&] { return NativeDraw::GuardedCall([](void* p) { ScanForwardPass(*static_cast<FScanArgs*>(p)); }, &scan_args); })) {
            ++fs.v.not_scanned;
            plan.scanned = false;
            plan.Decline("scan faulted");
        }
        if (!plan.Ok()) {
            for (const char* r : plan.reasons) {
                ++fs.v.declines[r];
            }
        }
    }
    if (plan.Ok()) {
        std::scoped_lock lock{s.mutex};
        ++fs.eligible;
    }
    // C8g (TLG_C8_PASSES=forward): the list under the family (C8FPass: false is a fallback before anything was done)
    const bool c8f = Core::C8::PassOn(Core::C8::Pass::Forward);
    if (plan.Ok()) {
        if (!c8f || !C8FPass(plan)) {
            Target live;
            live.live = true;
            live.base = reinterpret_cast<u8*>(plan.ctx);
            live.indexed_site = ForwardIndexedSite;
            live.indexed_a4 = 1;
            Timed(CallId::PassForward, [&] { GenerateForward(live, plan); });
        }
        std::scoped_lock lock{s.mutex};
        ++fs.v.generated;
        fs.v.generated_batches += plan.batches.size();
        fs.v.generated_draws += plan.steps.size();
        return true;
    }
    if (c8f) {
        C8FDecline(plan.mode, "generator_declined", plan.steps.size());
        Core::C8::NoteLegacy(Core::C8::Pass::Forward, Core::C8::LegacyKind::EngineLoop, 1, Core::C8::LegacyScope::Fallback);
    }
    reinterpret_cast<Loop>(original_loop)(render_device, a1, a2, list, mode);
    std::scoped_lock lock{s.mutex};
    ++fs.v.loop_passes;
    return true;
}

bool DecalEnabled() {
    return DCfg().on;
}

/// C8b fur (native plan/c8/c8b-fur.md): TLG_C8_FUR=1 lets the fur-branch calls of TransparentListPass (kinds 9 = level 0 and 11 = level 1 while desc + 0x5a0 != 0)
/// go native. FurShells rewrites everything it reads of this pass's boundary but the SRV wipe and the shader pair, both boundary entries verify compares. Off: they
/// keep the decline. Kind 10 (full resolution, drawn before the fur branch) is never declined for fur (the old `type >= 9` test caught it too).
bool C8FurOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_C8_FUR"); return e != nullptr && e[0] == '1'; }();
    return on;
}

#include "native/frame_passes/particle_live.inc"

bool HandleDecal(u64 render_device, u64 view, u64 a3, u64 a4, u64 desc, u32 flags, s32 type, u32 width, u32 height, u64 original_loop) {
    const DConfig& cfg = DCfg();
    if (!cfg.on || original_loop == 0) {
        return false;
    }
    using Loop = void(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64, u64, u64, u64, u64);
    const auto run_loop = [&] {
        reinterpret_cast<Loop>(original_loop)(render_device, view, a3, a4, desc, flags, static_cast<u64>(static_cast<u32>(type)), width, height);
    };
    State& s = S();
    DStats& ds = DS();
    DPlan plan;
    plan.render_device = render_device;
    plan.view = view;
    plan.a3 = a3;
    plan.a4 = a4;
    plan.desc = desc;
    plan.flags = flags;
    plan.type = type;
    plan.width = width;
    plan.height = height;
    DScanArgs scan_args{&plan};
    {
        std::scoped_lock lock{s.mutex};
        if (ds.v.disabled) {
            plan.Decline("generator switched off by a verify difference");
        } else if (!Timed(CallId::ScanDecal, [&] { return NativeDraw::GuardedCall([](void* p) { ScanDecalPass(*static_cast<DScanArgs*>(p)); }, &scan_args); })) {
            ++ds.v.not_scanned;
            plan.scanned = false;
            plan.Decline("scan faulted");
        }
        if (plan.no_work) {
            ++ds.loops_without_work;
        } else {
            ++ds.v.passes;
            if (!plan.Ok()) {
                for (const char* r : plan.reasons) {
                    ++ds.v.declines[r];
                }
            }
        }
    }
    // C8 (TLG_C8_MODE, decal family selected): every pass instance is attempted; it is eligible (verify: the candidate was described; pilot: it executed natively)
    // or falls back to the paths below with a reason. Coverage by list kind (6 .. 11).
    const bool c8 = Core::C8::PassOn(Core::C8::Pass::Decal);
    const bool fur_call = (plan.type == 9 || plan.type == 11) && R<u32>(desc + 0x5a0) != 0;
    // coverage slot: kinds 6 .. 11; the fur branch's calls apart (12 = kind 9 under fur, 14 = kind 11 under fur), with their own denominators and checker identity
    const u32 kind_slot = fur_call ? static_cast<u32>(plan.type) + 3 : plan.type >= 0 && plan.type < 16 ? static_cast<u32>(plan.type) : 15;
    if (c8) {
        Core::C8::Count(Core::C8::Pass::Decal, Core::C8::Counter::ViewsAttempted);
        C8D().kind_views[kind_slot].fetch_add(1, std::memory_order_relaxed);
    }
    if (plan.no_work) {
        if (c8) {
            Core::C8::Fallback(Core::C8::Pass::Decal, Core::C8::Reason::EmptyView);
            Core::C8::NoteCoverage(Core::C8::Pass::Decal, kind_slot, 0, false, 0);
            Core::C8::NoteLegacy(Core::C8::Pass::Decal, Core::C8::LegacyKind::EngineLoop, 1, Core::C8::LegacyScope::Fallback);
        }
        run_loop(); // the engine's function does nothing for an empty list
        return true;
    }
    if (plan.Ok()) {
        std::scoped_lock lock{s.mutex};
        ++ds.eligible;
    }
    if (!c8 && (type == 9 || type == 10) && Particles() != ParticleMode::Off &&
        RunParticles(plan)) return true;
    if (c8) {
        const bool pilot = Core::C8::PilotOn(Core::C8::Pass::Decal);
        C8DecalPass& pass = t_c8_decal;
        const char* why = nullptr;
        if (!plan.Ok()) {
            why = "generator_declined";
        } else if (C8D().disabled.load(std::memory_order_relaxed)) {
            why = "family_disabled";
        } else if (!Core::C8::Live()) {
            why = "live_off"; // (A/B window: /test_delay c8=0)
        } else if (fur_call && !C8FurOn()) {
            why = "fur_branch"; // (kinds 9 / 11 between which FurShells runs; TLG_C8_FUR=1 takes them native, c8b-fur.md)
        } else if (!C8BuildDecalPass(plan, pass)) {
            why = pass.reason != nullptr ? pass.reason : Core::C8::Reason::BuildError;
        }
        if (why == nullptr && pilot) {
            // Pilot: the candidate draws; the legacy producer and the per-draw context capture do not run. Any original call this instance still made would count in
            // the NativeInstance scope (the leak gate); its adapters count apart.
            plan.c8_scope = static_cast<s32>(Core::C8::LegacyScope::NativeInstance);
            C8PilotResult result = C8PilotResult::Refused;
            u32 emitted = 0;
            Timed(CallId::PassDecal, [&] { result = C8DecalPilot(plan, pass, why, emitted); });
            if (result != C8PilotResult::Refused) {
                Core::C8::Count(Core::C8::Pass::Decal, Core::C8::Counter::ViewsEligible);
                Core::C8::Count(Core::C8::Pass::Decal, Core::C8::Counter::DrawsNative, emitted);
                if (result == C8PilotResult::Executed) {
                    Core::C8::Count(Core::C8::Pass::Decal, Core::C8::Counter::ViewsExecutedNative);
                    C8D().kind_native[kind_slot].fetch_add(1, std::memory_order_relaxed);
                }
                Core::C8::NoteCoverage(Core::C8::Pass::Decal, kind_slot, plan.steps.size(), true, emitted);
                return true;
            }
        } else if (why == nullptr) {
            // Verify: the reference (GenerateDecal, live) runs alone and draws; its captured records and the candidate's described ones are compared, and so are
            // the boundaries: the live context and device words after the reference against C8DecalEnd run dry over a copy of the context taken before it
            const Core::C8::PassIdentity id{.pass = Core::C8::Pass::Decal,
                                            .image = 0,
                                            .epoch = 0,
                                            .frame = C8D().seq.fetch_add(1, std::memory_order_relaxed),
                                            .view = static_cast<u64>(kind_slot),
                                            .pass_index = 0};
            Core::C8::PassRecord ref;
            ref.id = id;
            DRefObserver observer;
            observer.sink = &ref;
            plan.c8_scope = static_cast<s32>(Core::C8::LegacyScope::Reference);
            plan.observer = &observer;
            // Outcheck: a sampled instance's targets are saved before the reference draws (the same frame, the same targets; native_vkb_stream.h Outcheck)
            bool oc_control = false;
            Core::Vkb::Stream::Outcheck::Check* const oc = Core::C8::OutcheckOn(Core::C8::Pass::Decal) ? C8OutcheckBegin(pass, id, oc_control) : nullptr;
            thread_local std::vector<u8> before; // the context before the reference (the dry run's target)
            constexpr size_t CopyBytes = 0x13100; // (the context words the backend reads end at + 0x130e8, as the P2 snapshot copies; the boundary's highest is + 0x13088)
            before.resize(CopyBytes);
            std::memcpy(before.data(), reinterpret_cast<const void*>(plan.ctx), CopyBytes);
            const s32 rd10_before = R<s32>(render_device + 0x10), rd14_before = R<s32>(render_device + 0x14);
            Target live;
            live.live = true;
            live.base = reinterpret_cast<u8*>(plan.ctx);
            {
                struct SinkScope {
                    explicit SinkScope(Core::C8::PassRecord* r) { Core::Vkb::Graphics::SetReferenceSink(r); }
                    ~SinkScope() { Core::Vkb::Graphics::SetReferenceSink(nullptr); }
                } sink_scope{&ref};
                Timed(CallId::PassDecal, [&] { GenerateDecal(live, plan); });
            }
            plan.observer = nullptr;
            if (oc != nullptr) {
                C8OutcheckNative(pass, oc, oc_control); // (the targets keep the native output; the candidate's descriptions are unchanged for the compare below)
            }
            // The boundary entries. Candidate: C8DecalEnd dry over the copy (as if every described draw were issued). Reference: what the loop left.
            std::vector<Core::C8::SideEffect> ref_effects, cand_effects;
            {
                Target dry;
                dry.live = false;
                dry.base = before.data();
                C8BoundaryDevice dev;
                C8DecalEnd(plan, pass, pass.count, dry, true, dev);
                C8BoundaryEffects(before.data(), pass.block.data(), dev.rd10_add, dev.rd14_add, dev.fwd_block_hash, true, dev.stamped,
                                  [&](u32) { return dev.stamp; }, cand_effects);
                const u8* now = reinterpret_cast<const u8*>(plan.ctx);
                const u64 tables = R<u64>(plan.ctx + 0x13048);
                const u64 tables_hash = tables != 0 ? Core::C8::Hash64(reinterpret_cast<const void*>(tables), 0x340) : 0;
                C8BoundaryEffects(now, reinterpret_cast<const u8*>(render_device + DecalStageBase), R<s32>(render_device + 0x10) - rd10_before,
                                  R<s32>(render_device + 0x14) - rd14_before, tables_hash, tables == R<u64>(plan.ctx + 0x13070), dev.stamped,
                                  [&](u32 i) { return R<u32>(dev.stamped[i] + 0x2c); }, ref_effects);
            }
            u64 captured = 0;
            for (const u8 c : observer.captured) {
                captured += c;
            }
            C8D().ref_issued.fetch_add(observer.steps.size(), std::memory_order_relaxed);
            C8D().ref_captured.fetch_add(captured, std::memory_order_relaxed);
            Core::C8::Count(Core::C8::Pass::Decal, Core::C8::Counter::DrawsReference, observer.steps.size());
            if (C8DecalCompare(pass, ref, observer, id, std::move(ref_effects), std::move(cand_effects))) {
                Core::C8::Count(Core::C8::Pass::Decal, Core::C8::Counter::ViewsEligible);
                Core::C8::Count(Core::C8::Pass::Decal, Core::C8::Counter::DrawsNative, pass.count);
                C8D().kind_native[kind_slot].fetch_add(1, std::memory_order_relaxed);
                Core::C8::NoteCoverage(Core::C8::Pass::Decal, kind_slot, plan.steps.size(), true, pass.count);
            } else {
                Core::C8::Fallback(Core::C8::Pass::Decal, "vkb_describe_refused"); // (the reference ran: it was the fallback)
                Core::C8::NoteCoverage(Core::C8::Pass::Decal, kind_slot, plan.steps.size(), false, 0);
            }
            std::scoped_lock lock{s.mutex};
            ++ds.v.generated;
            ds.v.generated_batches += plan.batches.size();
            ds.v.generated_draws += plan.steps.size();
            return true;
        }
        // Fallback for the whole pass, before any side effect of the candidate (in pilot also after a refusal before the first draw): the paths below run it,
        // their original calls counted in the Fallback scope (apart from the leak gate)
        Core::C8::Fallback(Core::C8::Pass::Decal, why);
        Core::C8::NoteCoverage(Core::C8::Pass::Decal, kind_slot, plan.steps.size(), false, 0);
        plan.c8_scope = static_cast<s32>(Core::C8::LegacyScope::Fallback);
    }
    if (plan.Ok()) {
        Target live;
        live.live = true;
        live.base = reinterpret_cast<u8*>(plan.ctx);
        Timed(CallId::PassDecal, [&] { GenerateDecal(live, plan); });
        if ((type==9 || type==10) && Particles()==ParticleMode::Exercise) CheckParticleRecovery();
        std::scoped_lock lock{s.mutex};
        ++ds.v.generated;
        ds.v.generated_batches += plan.batches.size();
        ds.v.generated_draws += plan.steps.size();
        return true;
    }
    if (c8) {
        Core::C8::NoteLegacy(Core::C8::Pass::Decal, Core::C8::LegacyKind::EngineLoop, 1, Core::C8::LegacyScope::Fallback);
    }
    run_loop();
    std::scoped_lock lock{s.mutex};
    ++ds.v.loop_passes;
    return true;
}

bool SkinEnabled() {
    return SCfg().on;
}

bool HandleSkin(u64 system, u64 scene, u64 async_flag, u64 original_loop, u64 matrix_bytes) {
    const SConfig& cfg = SCfg();
    if (!cfg.on || original_loop == 0) {
        return false;
    }
    using Loop = void(PS4_SYSV_ABI*)(u64, u64, u64);
    State& s = S();
    SStats& ss = SS();
    SkinPlan plan;
    plan.system = system;
    plan.scene = scene;
    plan.async = (async_flag & 0xff) != 0;
    const auto run_loop = [&] { reinterpret_cast<Loop>(original_loop)(system, scene, async_flag); };
    SkinScanArgs scan_args{&plan};
    {
        std::scoped_lock lock{s.mutex};
        if (ss.v.disabled) {
            plan.Decline("generator switched off by a verify difference");
        } else if (!Timed(CallId::ScanSkin, [&] { return NativeDraw::GuardedCall([](void* p) { ScanSkin(*static_cast<SkinScanArgs*>(p)); }, &scan_args); })) {
            ++ss.v.not_scanned;
            plan.scanned = false;
            plan.Decline("scan faulted");
        }
        if (plan.no_work) {
            ++ss.loops_without_work;
        } else {
            ++ss.v.passes;
            if (!plan.Ok()) {
                for (const char* r : plan.reasons) {
                    ++ss.v.declines[r];
                }
            }
        }
    }
    if (plan.no_work) {
        run_loop();
        return true;
    }
    if (plan.Ok()) {
        std::scoped_lock lock{s.mutex};
        ++ss.eligible;
    }
    if (plan.Ok()) {
        Target live;
        live.live = true;
        live.base = reinterpret_cast<u8*>(plan.ctx);
        Timed(CallId::PassSkin, [&] {
            if (Core::C8::PassOn(Core::C8::Pass::Skin)) { // C8 async (TLG_C8_PASSES=skin)
                C8Skin(live, plan);
            } else if (SkinMode() != M4SkinMode::Off) {
                M4SkinRun run{plan};
                const auto start=std::chrono::steady_clock::now();
                const bool ready=run.Init(matrix_bytes);
                run.matrix_capacity=matrix_bytes;
                GenerateSkin(live, plan, nullptr, ready ? &run : nullptr);
                auto& stats=SkinCounters();
                if (ready && run.cursor!=run.commands.size()) ++stats.diverged;
                stats.cpu_ns+=std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now()-start).count();
            } else {
                GenerateSkin(live, plan);
            }
        });
        std::scoped_lock lock{s.mutex};
        ++ss.v.generated;
        ss.v.generated_batches += plan.nodes.size();
        ss.v.generated_draws += live.draws;
        return true;
    }
    run_loop();
    std::scoped_lock lock{s.mutex};
    ++ss.v.loop_passes;
    return true;
}

bool WetEnabled() {
    return WCfg().on;
}

bool HandleWet(u64 system, u64 ctx, u64 scene, u64 original_loop) {
    const WConfig& cfg = WCfg();
    if (!cfg.on || original_loop == 0) {
        return false;
    }
    using Loop = void(PS4_SYSV_ABI*)(u64, u64, u64);
    State& s = S();
    WStats& ws = WS();
    WetPlan plan;
    plan.system = system;
    plan.ctx = ctx;
    plan.scene = scene;
    const auto run_loop = [&] { reinterpret_cast<Loop>(original_loop)(system, ctx, scene); };
    WetScanArgs scan_args{&plan};
    {
        std::scoped_lock lock{s.mutex};
        if (ws.v.disabled) {
            plan.scanned = true;
            plan.Decline("generator switched off by a verify difference");
        } else if (!Timed(CallId::ScanWet, [&] { return NativeDraw::GuardedCall([](void* p) { ScanWet(*static_cast<WetScanArgs*>(p)); }, &scan_args); })) {
            ++ws.v.not_scanned;
            plan.scanned = false;
            plan.Decline("scan faulted");
        }
        if (plan.no_work) {
            ++ws.loops_without_work;
        } else {
            ++ws.v.passes;
            if (!plan.Ok()) {
                for (const char* r : plan.reasons) {
                    ++ws.v.declines[r];
                }
            }
        }
    }
    if (plan.no_work) {
        run_loop();
        return true;
    }
    if (plan.Ok()) {
        std::scoped_lock lock{s.mutex};
        ++ws.eligible;
    }
    if (plan.Ok()) {
        Target live;
        live.live = true;
        live.base = reinterpret_cast<u8*>(plan.ctx);
        Timed(CallId::PassWet, [&] {
            if (Core::C8::PassOn(Core::C8::Pass::Wet)) { // C8 async (TLG_C8_PASSES=wet)
                C8Wet(live, plan);
            } else {
                GenerateWet(live, plan);
            }
        });
        std::scoped_lock lock{s.mutex};
        ++ws.v.generated;
        ws.v.generated_draws += live.draws;
        return true;
    }
    run_loop();
    std::scoped_lock lock{s.mutex};
    ++ws.v.loop_passes;
    return true;
}

bool InstEnabled() {
    return ICfg().on;
}

bool HandleInst(u64 holder, u64 scene, u64 original_loop) {
    if (NativePhysicsTrico::DbgViewCheckOn()) {
        NativePhysicsTrico::DbgInstNote(1, "HandleInst called");
    }
    const IConfig& cfg = ICfg();
    if (!cfg.on || original_loop == 0) {
        return false;
    }
    using Loop = void(PS4_SYSV_ABI*)(u64, u64);
    State& s = S();
    IStats& is = IS();
    InstPlan plan;
    plan.holder = holder;
    plan.scene = scene;
    const auto run_loop = [&] { reinterpret_cast<Loop>(original_loop)(holder, scene); };
    InstScanArgs scan_args{&plan};
    {
        std::scoped_lock lock{s.mutex};
        if (is.v.disabled) {
            plan.scanned = true;
            plan.Decline("generator switched off by a verify difference");
        } else if (!Timed(CallId::ScanInst, [&] { return NativeDraw::GuardedCall([](void* p) { ScanInst(*static_cast<InstScanArgs*>(p)); }, &scan_args); })) {
            ++is.v.not_scanned;
            plan.scanned = false;
            plan.Decline("scan faulted");
        }
        if (plan.no_work) {
            ++is.loops_without_work;
        } else {
            ++is.v.passes;
            if (!plan.Ok()) {
                for (const char* r : plan.reasons) {
                    ++is.v.declines[r];
                }
            }
        }
    }
    if (plan.no_work) {
        run_loop();
        return true;
    }
    if (plan.Ok()) {
        std::scoped_lock lock{s.mutex};
        ++is.eligible;
    }
    if (plan.Ok()) {
        Target live;
        live.live = true;
        live.base = reinterpret_cast<u8*>(plan.ctx);
        Timed(CallId::PassInst, [&] {
            if (Core::C8::PassOn(Core::C8::Pass::Instancing)) { // C8h (TLG_C8_PASSES=instancing)
                C8Instancing(live, plan);
            } else {
                GenerateInst(live, plan);
            }
        });
        std::scoped_lock lock{s.mutex};
        ++is.v.generated;
        is.v.generated_draws += live.draws;
        return true;
    }
    run_loop();
    std::scoped_lock lock{s.mutex};
    ++is.v.loop_passes;
    return true;
}

nlohmann::json Report() {
    auto& s = S();
    std::scoped_lock lock{s.mutex};
    const Config& cfg = Cfg();
    nlohmann::json out = nlohmann::json::object();
    out["enabled"] = cfg.on;
    out["job_loop"] = NativeJobGen::Report(); // B7 (core/native_job_gen.cpp)
    out["render_frame"] = NativeRenderFrame::Report(); // A4 (native_render_frame.cpp)
    out["pass_loops"] = NativePassLoops::Report(); // A5b (native_pass_loops.cpp)
    out["c8_instancing"] = C8InstancingReport(); // C8h
    out["c8_skin"] = C8SkinReport(); // C8 async
    out["c8_wet"] = C8WetReport(); // C8 async
    out["scene_prepare"] = NativeScenePrepare::Report(); // A1b / A1c (native_scene_prepare.cpp)
    out["physics"] = NativePhysics::Report(); // A15 (native_physics.cpp)
    out["physics_delay"] = NativePhysicsDelay::Report(); // A15 delayed tasks (native_physics_delay.cpp)
    out["physics_trico"] = NativePhysicsTrico::Report(); // A15 Trico (native_physics_trico.cpp)
    out["render_scene"] = NativeRenderScene::Report(); // A6b (native_render_scene.cpp)
    out["frame_start"] = NativeFrameStart::Report(); // A8 (native_frame_start.cpp)
    out["begin_recording"] = NativeBeginRecording::Report(); // A8b (native_begin_recording.cpp)
    out["post_effects"] = NativePostEffects::Report(); // A10 (native_post_effects.cpp)
    out["readbacks"] = NativeReadbacks::Report(); // A11 (native_readbacks.cpp)
    out["animation"] = NativeAnimation::Report(); // A12 (native_animation.cpp)
    out["scripts"] = NativeScripts::Report(); // A13 (native_scripts.cpp)
    out["ai"] = NativeAi::Report(); // A14 (native_ai.cpp)
    out["frame"] = NativeFrame::Report(); // A16 (native_frame.cpp)
    out["scene_prep"] = NativeScenePrep::Report(); // A9 / A2 / A3 (native_scene_prep.cpp)
    out["memory"] = NativeMemory::Report(); // A17a (native_memory.cpp)
    out["loading"] = NativeLoading::Report(); // A17b (native_loading.cpp)
    out["sound"] = NativeSound::Report(); // A17c (native_sound.cpp)
    out["world"] = NativeWorld::Report(); // A17d (native_world.cpp)
    out["site_generators"] = NativeSiteGen::Report(); // B7 (core/native_site_gen.cpp)
    out["c8"] = Core::C8::Report(); // C8 native front end (native_c8.cpp)
    out["c8"]["decal_producer"] = C8DecalReport(); // C8b: the native decal producer's own counters, adapters included
    out["c8"]["tile_cull_producer"] = Core::NativePostEffects::C8TileCullReport(); // C8f: the tile light cull (native_post_effects.cpp)
    out["c8"]["zpass_producer"] = C8ZReport();
    out["c8"]["forward_producer"] = C8FReport();
    out["c8"]["gbuffer_mode1_producer"] = C8M1Report(); // C8l (W4): S6's mode 1 list (generator counters under "generator")
    out["c8"]["item_verify_records"] = C8ItemVerifyReport(); // C8o: the particle item draw's port against the engine's (records under Pass::Post, view 0x102)
    out["c8"]["post_producer"] = C8ZReportOf(C8PZ()); // C8j: the port's post draws (S20 temporal, S24 SMAA), by effect // C8g: the forward lists (the Z family's counters, plus the variant cache)
    out["c8"]["outcheck_draw_notes"] = C8OcNotesReport(); // C8d: per sampled worker check, the redraws whose inputs may have moved since the reference // C8e: the render thread's Z views (by view: decision refusals, pilot, verify boundary, outcheck)
    out["c8"]["gbuffer_producer"] = C8GbufReport(); // C8d: the G-buffer view's (per chunk: census, verify refusals; pilot image skips)
    out["c8"]["spot_view"] = SpotViewReport();     // C8 rev3: the S1 spot view (publication, graph pilot, raw verify, slot outcheck)
    out["c8"]["spot_producer"] = C8SpotReport();   // C8c: the spot shadow view's (per view: stage 0 draws, census, verify refusals)
    nlohmann::json views_on = nlohmann::json::array();
    for (u32 i = 0; i < cfg.views.size(); ++i) {
        if (cfg.views[i]) {
            views_on.push_back(i);
        }
    }
    out["view_types_handled"] = views_on;
    u64 ambiguous = 0;
    for (const auto& [key, entry] : s.table) {
        ambiguous += entry.ambiguous ? 1 : 0;
    }
    out["variant_table"] = {{"keys", s.table.size()}, {"ambiguous_keys", ambiguous}, {"learned", s.learned}, {"conflicts", s.conflicts}, {"resets_after_a_cache_change", s.table_resets},
                            {"variants_not_in_the_engine_cache", s.learn_not_in_cache}, {"learn_faults", s.learn_faults}, {"scan_faults", s.scan_faults}, {"cache_entries", s.cache_seen.size()}};
    auto& views = out["views"] = nlohmann::json::object();
    for (const auto& [view, v] : s.views) {
        nlohmann::json entry = {{"passes", v.passes},
                                {"generated_passes_without_the_loop", v.generated},
                                {"generated_batches", v.generated_batches},
                                {"generated_draws", v.generated_draws},
                                {"passes_run_by_the_loop", v.loop_passes},
                                {"switched_off_by_verify", v.disabled},
                                {"scan_faults", v.not_scanned},
                                {"instance_group_batches_generated", v.group_batches},
                                {"instance_group_batches_with_no_instances", v.group_batches_skipped}};
        nlohmann::json kinds = nlohmann::json::object();
        for (const auto& [kind, count] : v.kinds) {
            kinds[std::to_string(kind)] = count;
        }
        entry["passes_by_kind_desc_0x10"] = kinds;
        nlohmann::json declines = nlohmann::json::object();
        for (const auto& [reason, count] : v.declines) {
            declines[reason] = count;
        }
        entry["declined_passes_by_reason"] = declines;
        views[std::to_string(view)] = entry;
    }
    {
        const GStats& gs = GS();
        const ViewStats& v = gs.v;
        nlohmann::json g = {{"enabled", GCfg().on},
                            {"passes", v.passes},
                            {"generated_passes_without_the_loop", v.generated},
                            {"generated_batches", v.generated_batches},
                            {"generated_draws", v.generated_draws},
                            {"instance_group_batches", v.group_batches},
                            {"passes_run_by_the_loop", v.loop_passes},
                            {"switched_off_by_verify", v.disabled},
                            {"scan_faults", v.not_scanned},
                            {"passes_by_mode_times_1000_plus_query_mode", gs.arguments}};
        nlohmann::json declines = nlohmann::json::object();
        for (const auto& [reason, count] : v.declines) {
            declines[reason] = count;
        }
        g["declined_passes_by_reason"] = declines;
        out["gbuffer"] = g;
        const ViewStats& f = FS().v;
        nlohmann::json fj = {{"enabled", FCfg().on},
                             {"passes", f.passes},
                             {"generated_passes_without_the_loop", f.generated},
                             {"generated_batches", f.generated_batches},
                             {"generated_draws", f.generated_draws},
                             {"passes_run_by_the_loop", f.loop_passes},
                             {"switched_off_by_verify", f.disabled},
                             {"scan_faults", f.not_scanned}};
        nlohmann::json fdeclines = nlohmann::json::object();
        for (const auto& [reason, count] : f.declines) {
            fdeclines[reason] = count;
        }
        fj["declined_passes_by_reason"] = fdeclines;
        out["forward"] = fj;
        const ViewStats& dj = DS().v;
        nlohmann::json dd = {{"enabled", DCfg().on},
                             {"passes", dj.passes},
                             {"loops_without_work", DS().loops_without_work},
                             {"generated_passes_without_the_loop", dj.generated},
                             {"generated_batches", dj.generated_batches},
                             {"generated_draws", dj.generated_draws},
                             {"passes_run_by_the_loop", dj.loop_passes},
                             {"switched_off_by_verify", dj.disabled},
                             {"scan_faults", dj.not_scanned}};
        nlohmann::json ddeclines = nlohmann::json::object();
        for (const auto& [reason, count] : dj.declines) {
            ddeclines[reason] = count;
        }
        dd["declined_passes_by_reason"] = ddeclines;
        out["decal"] = dd;
        const ViewStats& sj = SS().v;
        nlohmann::json sk = {{"enabled", SCfg().on},
                             {"passes", sj.passes},
                             {"loops_without_work", SS().loops_without_work},
                             {"generated_passes_without_the_loop", sj.generated},
                             {"generated_dispatches", sj.generated_draws},
                             {"passes_run_by_the_loop", sj.loop_passes},
                             {"switched_off_by_verify", sj.disabled},
                             {"scan_faults", sj.not_scanned}};
        nlohmann::json sdeclines = nlohmann::json::object();
        for (const auto& [reason, count] : sj.declines) {
            sdeclines[reason] = count;
        }
        sk["declined_passes_by_reason"] = sdeclines;
        out["skinning"] = sk;
        const ViewStats& wj = WS().v;
        nlohmann::json wt = {{"enabled", WCfg().on},
                             {"passes", wj.passes},
                             {"loops_without_work", WS().loops_without_work},
                             {"generated_passes_without_the_loop", wj.generated},
                             {"generated_dispatches", wj.generated_draws},
                             {"passes_run_by_the_loop", wj.loop_passes},
                             {"jobs_skipped_for_render_data_created_late", wet_skipped_jobs.load()},
                             {"dispatches_by_phase", {{"elapse", wet_dispatches[0].load()}, {"intersect", wet_dispatches[1].load()}, {"force", wet_dispatches[2].load()}, {"readbacks_done_live", wet_dispatches[3].load()}}},
                             {"switched_off_by_verify", wj.disabled},
                             {"scan_faults", wj.not_scanned}};
        nlohmann::json wdeclines = nlohmann::json::object();
        for (const auto& [reason, count] : wj.declines) {
            wdeclines[reason] = count;
        }
        wt["declined_passes_by_reason"] = wdeclines;
        out["wet"] = wt;
        const ViewStats& ij = IS().v;
        nlohmann::json inst = {{"enabled", ICfg().on},
                               {"passes", ij.passes},
                               {"loops_without_work", IS().loops_without_work},
                               {"generated_passes_without_the_loop", ij.generated},
                               {"generated_dispatches", ij.generated_draws},
                               {"passes_run_by_the_loop", ij.loop_passes},
                               {"switched_off_by_verify", ij.disabled},
                               {"scan_faults", ij.not_scanned},
                               {"dispatches_by_loop", {{"loop1", inst_dispatches[0].load()}, {"loop2", inst_dispatches[1].load()}, {"loop3_counts", inst_dispatches[2].load()}, {"loop4_nine_passes", inst_dispatches[3].load()}, {"loop5", inst_dispatches[4].load()}}}};
        nlohmann::json ideclines = nlohmann::json::object();
        for (const auto& [reason, count] : ij.declines) {
            ideclines[reason] = count;
        }
        inst["declined_passes_by_reason"] = ideclines;
        out["instancing"] = inst;
    }
    if (CensusOn()) {
        LARGE_INTEGER frequency;
        QueryPerformanceFrequency(&frequency);
        nlohmann::json census = nlohmann::json::object();
        const double to_ms = 1000.0 / static_cast<double>(frequency.QuadPart);
        for (u32 i = 0; i < static_cast<u32>(CallId::Count); ++i) {
            const u64 calls = Census()[i].calls.load(), ticks = Census()[i].ticks.load();
            if (calls != 0) {
                census[CallNames[i]] = {{"calls", calls}, {"total_ms", ticks * to_ms}, {"microseconds_per_call", ticks * to_ms * 1000.0 / static_cast<double>(calls)}};
            }
        }
        for (u32 kind = 0; kind < 2; ++kind) {
            u64 calls, tag, original, taken;
            NativeDraw::IssueCensusRead(kind, calls, tag, original, taken);
            if (calls != 0) {
                census[kind == 0 ? "draw issue, indexed: the tag (TagIndexed)" : "draw issue, indirect: the tag (TagIndirect)"] = {{"calls", calls}, {"total_ms", tag * to_ms}, {"microseconds_per_call", tag * to_ms * 1000.0 / static_cast<double>(calls)}, {"draws_the_tag_took_over", taken}};
                census[kind == 0 ? "draw issue, indexed: the engine's draw function after the tag" : "draw issue, indirect: the engine's draw function after the tag"] = {{"calls", calls - taken}, {"total_ms", original * to_ms}, {"microseconds_per_call", original * to_ms * 1000.0 / static_cast<double>(std::max<u64>(1, calls - taken))}};
            }
        }
        {
            std::array<u64, 5> ticks{};
            u64 calls = 0;
            NativeDraw::TagCensusRead(ticks, calls);
            constexpr const char* names[5] = {"tag phase 0: probes, policy, class checks", "tag phase 1: resource tracking (the engine's, RefreshTargets) and the registry", "tag phase 2: signature of the context (Compute)",
                                              "tag phase 3: record build (MakeRecord, SignRecord)", "tag phase 4: tag words, execution eligibility, native execution side effects"};
            for (u32 i = 0; i < 5 && calls != 0; ++i) {
                census[names[i]] = {{"calls", calls}, {"total_ms", ticks[i] * to_ms}, {"microseconds_per_call", ticks[i] * to_ms * 1000.0 / static_cast<double>(calls)}};
            }
        }
        {
            std::vector<std::pair<u64, u32>> changed;
            for (u32 i = 0; i < reuse_changed_words.size(); ++i) {
                if (const u64 n = reuse_changed_words[i].load()) {
                    changed.emplace_back(n, i * 8);
                }
            }
            std::sort(changed.rbegin(), changed.rend());
            nlohmann::json words = nlohmann::json::object();
            for (size_t i = 0; i < changed.size() && i < 40; ++i) {
                words[fmt::format("{:#x}", changed[i].second)] = changed[i].first;
            }
            census["context words (0 to 0xd80) that changed between consecutive draws: offset -> draws"] = words;
        }
        census["context state equal to the previous draw's (only the draw arguments differ)"] = {{"draws", Reuse().draws.load()}, {"same_as_previous", Reuse().same_as_previous.load()}, {"same_as_one_of_the_last_8", Reuse().same_as_one_of_last_8.load()}};
        {
            std::array<u64, 6> ticks{};
            u64 calls = 0;
            NativeDraw::MakeRecordCensusRead(ticks, calls);
            constexpr const char* names[6] = {"record build 0: setup", "record build 1: Synthesize (registers)", "record build 2: Fixed::Build (fixed function state)", "record build 3: user data bindings, vertex stage",
                                              "record build 4: user data bindings, pixel stage", "record build 5: draw argument registers and the rest"};
            for (u32 i = 0; i < 6 && calls != 0; ++i) {
                census[names[i]] = {{"calls", calls}, {"total_ms", ticks[i] * to_ms}, {"microseconds_per_call", ticks[i] * to_ms * 1000.0 / static_cast<double>(calls)}};
            }
        }
        {
            u64 lookups, hits_big, hits_small;
            NativeDraw::RecordCacheCensusRead(lookups, hits_big, hits_small);
            census["a cache of records keyed by the whole signature (all groups but the draw arguments), direct mapped"] = {{"lookups", lookups}, {"hits_with_1M_entries", hits_big}, {"hits_with_64K_entries", hits_small}};
        }
        {
            u64 scan, fill, tables, slots;
            NativeDraw::UserDataCensusRead(scan, fill, tables, slots);
            if (tables != 0) {
                census["user data tables (resource, constant buffer, sampler pointers): the slot scan"] = {{"tables", tables}, {"total_ms", scan * to_ms}, {"microseconds_per_table", scan * to_ms * 1000.0 / static_cast<double>(tables)}};
                census["user data tables: filling the descriptors"] = {{"tables", tables}, {"slots_filled", slots}, {"total_ms", fill * to_ms}, {"microseconds_per_table", fill * to_ms * 1000.0 / static_cast<double>(tables)},
                                                                       {"nanoseconds_per_slot", fill * to_ms * 1e6 / static_cast<double>(std::max<u64>(1, slots))}};
            }
        }
        {
            std::array<u64, 6> m{};
            NativeDraw::MergeCensusRead(m);
            if (m[0] != 0) {
                census["records equal to an earlier record of the thread except for the draw arguments"] = {{"draws", m[0]}, {"equal_to_the_previous_record", m[1]}, {"equal_to_one_of_the_last_16", m[2]},
                                                                                                                   {"registers_and_fixed_state_equal_to_the_previous", m[3]}, {"registers_equal_to_the_previous", m[4]}};
            }
        }
        out["engine_call_census"] = census;
    }
    if (CensusOn()) {
        nlohmann::json audit = nlohmann::json::object();
        NativeDraw::InputTableAuditRead(audit);
        out["input_table_audit"] = audit;
    }
    {
        nlohmann::json sites = nlohmann::json::object();
        NativeDraw::DrawSiteCensusRead(sites);
        if (sites["total_draws"].get<u64>() != 0) {
            out["draw_site_census"] = std::move(sites);
        }
    }
    {
        nlohmann::json list = nlohmann::json::object();
        NativeDraw::NativeListRead(list);
        out["native_list"] = std::move(list);
    }
    out["forward_prologue_FUN_01c710f0"] = {{"made_natively_live_and_shadow", Leaf().prologue_native.load()},
                                            {"blocks_compared_with_the_engines", Leaf().block_compared.load()},
                                            {"blocks_differing", Leaf().block_differing.load()}};
    if (const u64 ctx = last_forward_ctx.load(); ctx != 0) {
        nlohmann::json vt = nlohmann::json::object();
        const u64 table = R<u64>(ctx);
        for (u32 slot = 0; slot < 0x120 / 8; ++slot) {
            vt[fmt::format("{:#x}", slot * 8)] = fmt::format("{:#x}", R<u64>(table + slot * 8) - NativeDraw::ImageBase() + 0x1000000);
        }
        out["study_device_context_vtable_as_ghidra_addresses"] = vt;
    }
    out["native_resource_set_FUN_01c92f30"] = {{"made_natively", RsStats().native.load()}, {"engine_special_entry", RsStats().engine_special.load()},
                                              {"engine_other_buffer_shape", RsStats().engine_shape.load()}, {"verify_draws_compared", RsStats().compared.load()},
                                              {"verify_draws_differing", RsStats().differing.load()}};
    out["native_group_bind_FUN_01ee4e50"] = {{"made_natively", GbStats().native.load()}, {"engine_other_buffer_shape", GbStats().engine_shape.load()},
                                            {"verify_draws_compared", GbStats().compared.load()}, {"verify_draws_differing", GbStats().differing.load()}};
    out["verify_difference_kinds"] = s.mismatch_kinds;
    out["special_entry_classes"] = s.special_classes;
    out["verify_words_that_moved_by_view_kind_offset"] = s.raced_words;
    out["verify_difference_samples"] = s.samples;
    return out;
}

/// (r3p15) The AO hook around the S15 shadowed dispatch (render thread): `after` false right before it, true right after. No CPU wait (see AoEdge).
void C8AoEdge(u64 async_ctx, bool after) {
    if (!Core::C8::View::On()) {
        return;
    }
    AoEdge& e = AOE();
    const u32 queue = NativeDraw::AsyncContextQueue(async_ctx);
    u64 want = 0;
    {
        std::scoped_lock lock{e.m};
        want = e.kicked;
        if (!after) {
            e.calls.fetch_add(1, std::memory_order_relaxed);
            AoEdgeEvaluate(e);
        }
        if (want == 0 || e.ring[want & 63].ticket != want) {
            if (!after) {
                e.none_pending.fetch_add(1, std::memory_order_relaxed);
            }
            return;
        }
        AoOrderEntry& x = e.ring[want & 63];
        if (!after) {
            x.ao_serial = Core::Vkb::Stream::OrderSerial();
            x.ao_seen = true;
            (x.unit_serial == 0 ? e.unit_not_in_stream_yet : x.ao_serial > x.unit_serial ? e.ao_after_unit_in_stream : e.ao_before_unit_in_stream)
                .fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (!after && AoGpuEdgeOn()) {
        const Core::Vkb::QueueScope scope{queue};
        Core::Vkb::Stream::NoteWait(queue, AoEdgeLabel(want)); // (the AO's held work waits for the graphics signal after the unit's placeholder)
        e.gpu_edges.fetch_add(1, std::memory_order_relaxed);
    }
    AoEdgeMarker(queue, want, after ? 2 : 1);
}

/// (r3p11, G's r3g7 patch: native plan/c8/c8v-verify.md) The S15 shadowed AO dispatch as a downstream consumer of the S1 slot: described from the async
/// context as it holds it right before the engine's dispatch (its shader given explicitly), checked, then the dual run (Verify::ConsumerDownstream) inside
/// the async queue's scope, ahead of the real dispatch in stream order. Render thread (AmbientOcclusion).
void C8AoDownstream(u64 async_ctx, u64 cs, u32 x, u32 y, u64 uav_view, u64 atlas_view, u64 history_srv_view) {
    namespace CP = Core::Vkb::Compute;
    namespace CVf = Core::C8::Verify;
    namespace O = Core::Vkb::Stream::Outcheck;
    static constexpr const char* refused[] = {"ao_refused_not_ready", "ao_refused_no_shader", "ao_refused_variant_missing", "ao_refused_slot_missing",
                                              "ao_refused_flat_unresolved", "ao_refused_unsupported", "ao_refused_hand_over", "ao_refused_object_stale",
                                              "ao_refused_queue_mismatch", "ao_refused_zero_groups"};
    static_assert(std::size(refused) == static_cast<size_t>(CP::NativeWhy::Count));
    if (async_ctx == 0 || cs == 0 || uav_view == 0 || atlas_view == 0) {
        CVf::NoteSkipped("ao_missing_input");
        return;
    }
    const u32 queue = NativeDraw::AsyncContextQueue(async_ctx);
    thread_local CP::DispatchDesc desc;
    (void)C8AsyncDescribeWords(reinterpret_cast<const u8*>(async_ctx), cs, x, y, queue, desc, nullptr, nullptr);
    const Core::Vkb::QueueScope scope{queue}; // (the real dispatch's scope: the puts, R, N and the restores go with the async queue's work)
    CP::NativeWhy why{};
    if (!CP::CanDispatchNative(desc, &why)) {
        CVf::NoteSkipped(static_cast<size_t>(why) < std::size(refused) ? refused[static_cast<size_t>(why)] : "ao_refused_other");
        return;
    }
    // (r3p12) the target: the outcheck saves a single-level 2D view (t1: target_not_2d 58 with the UAV). Both views of the history image are looked at;
    // the UAV unless it is not a single-level 2D view and the SRV of the same image is (TLG_C8_AO_TARGET=srv / uav forces one). Census: spot_view
    // ao_downstream (the last views' Vulkan image type, layers, levels).
    SpotViewState& sv = SVS();
    sv.ao_calls.fetch_add(1, std::memory_order_relaxed);
    const u64 uav_id = R<u64>(uav_view + 0x10), srv_id = history_srv_view != 0 ? R<u64>(history_srv_view + 0x10) : 0;
    Core::Vkb::ViewImage vu, vs;
    const bool uav_known = Core::Vkb::ViewImageFor(uav_id, vu), srv_known = srv_id != 0 && Core::Vkb::ViewImageFor(srv_id, vs);
    const auto two_d = [](const Core::Vkb::ViewImage& v) { return v.type == vk::ImageType::e2D && v.range.levelCount == 1 && v.samples == 1; };
    if (uav_known) {
        sv.ao_uav_type.store(static_cast<u64>(vu.type), std::memory_order_relaxed), sv.ao_uav_layers.store(vu.range.layerCount, std::memory_order_relaxed);
        sv.ao_uav_levels.store(vu.range.levelCount, std::memory_order_relaxed), sv.ao_uav_depth.store(vu.depth, std::memory_order_relaxed);
        sv.ao_uav_not_2d.fetch_add(two_d(vu) ? 0 : 1, std::memory_order_relaxed);
    } else {
        sv.ao_uav_unknown.fetch_add(1, std::memory_order_relaxed);
    }
    if (srv_known) {
        sv.ao_srv_type.store(static_cast<u64>(vs.type), std::memory_order_relaxed), sv.ao_srv_layers.store(vs.range.layerCount, std::memory_order_relaxed);
        sv.ao_srv_levels.store(vs.range.levelCount, std::memory_order_relaxed);
        sv.ao_srv_not_2d.fetch_add(two_d(vs) ? 0 : 1, std::memory_order_relaxed);
    } else {
        sv.ao_srv_unknown.fetch_add(1, std::memory_order_relaxed);
    }
    sv.ao_same_image.fetch_add(uav_known && srv_known && vu.image == vs.image ? 1 : 0, std::memory_order_relaxed);
    static const int force = [] {
        const char* e = std::getenv("TLG_C8_AO_TARGET");
        return e == nullptr ? 0 : std::strcmp(e, "srv") == 0 ? 1 : std::strcmp(e, "uav") == 0 ? 2 : 0;
    }();
    const bool use_srv = force == 1 ? srv_id != 0 : force == 2 ? false : (!(uav_known && two_d(vu)) && srv_known && two_d(vs));
    (use_srv ? sv.ao_target_srv : sv.ao_target_uav).fetch_add(1, std::memory_order_relaxed);
    const O::Target targets[1] = {{.view_id = use_srv ? srv_id : uav_id, .depth = false}};
    CVf::ConsumerDownstream(
        CVf::Consumer::Ao, 0, R<u64>(atlas_view + 0x10), targets,
        [](void* d, bool) {
            const Core::Vkb::Graphics::Site site{.ghidra = 0x01c63c52, .family = static_cast<u8>(Core::C8::Pass::Count)}; // (S15 AO: no C8 family)
            return CP::DispatchNativeEx(*static_cast<CP::DispatchDesc*>(d), site).Issued();
        },
        &desc, /*matrix_control*/ false);
}

} // namespace Core::NativeZPassGen
