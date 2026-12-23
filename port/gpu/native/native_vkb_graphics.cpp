// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later
#include "render_core/empty_gpu.h"
#include "native/frame_passes/igpu.h"

#include "slot_index.h"
#include "binding_trial.h"
#include "native/native_gpu_costs.h"
#include "native/frame_passes/particle_rows.h"
#include "native/native_vkb_aa.h"
#include "native/native_guest.h"
#include "native/native_vkb_dlss_glue.h"
#include "native/native_vkb_postfx.h"
#include "native/native_vkb_shader_dump.h"
#include "native/geometry_live/own.h"
#include "native/geometry_live/capture.h"
#include "native/scene_replay/draw_tap.h"
#include "native/scene_replay/indexed_tap.h"
#include "native/scene_replay/tap.h"
#include "native/native_framewalk.h"
#include "native/native_debug_server.h"
#include "native/native_c_path.h"
#include "native/native_marker.h"
#include "native/native_vkb_graphics.h"
#include "native/lighting_live/check.h"
#include "native/display_stage/target.h"
#include "native/native_vkb_indexed.h"
#include "native/native_vkb_compute.h"
#include "native/native_zpass_gen.h"
#include "native/native_vkb_shader_recipe.h"
#include "native/native_vkb_shader_store.h"

#include "native/shadps4/video_core/renderer_vulkan/vk_common.h"

#include <fstream>
#include <algorithm>
#include <cstdlib>
#include <array>
#include <atomic>
#include <bit>
#include <type_traits>
#include <chrono>
#include <cstring>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <boost/container/small_vector.hpp>
#include <nlohmann/json.hpp>

#include "common/logging/log.h"
#include "common/thread.h"
#include "tlg_settings.h"
#include <deque>
#include <immintrin.h>
#include <map>
#include <filesystem>
#include "common/path_util.h"
#include "native/native_vkb.h"
#include "native/shadps4/core/guest_heap.h"
#include "native/native_desc.h"
#include "native/native_device.h"
#include "native/native_draw.h"
#include "native/native_shader_env.h"
#include "native/native_target_inputs.h"
#include "native/native_vkb_objects.h"
#include "native/native_coord.h"
#include "native/native_vkb_stream.h"
#include "native/shadow_live/depth_choice.h"
#include "native/native_test_delay.h"
#include "native/native_vkb_util.h"
#include "native/shadps4/shader_recompiler/ir/passes/ir_passes.h"
#include "native/shadps4/shader_recompiler/backend/bindings.h"
#include "native/shadps4/shader_recompiler/backend/spirv/emit_spirv.h"
#include "native/shadps4/shader_recompiler/frontend/fetch_shader.h"
#include "native/shadps4/shader_recompiler/info.h"
#include "native/shadps4/shader_recompiler/profile.h"
#include "native/shadps4/shader_recompiler/recompiler.h"
#include "native/shadps4/shader_recompiler/runtime_info.h"
#include "native/shadps4/shader_recompiler/specialization.h"
#include "native/shadps4/video_core/amdgpu/regs_shader.h"
#include "native/shadps4/video_core/renderer_vulkan/vk_fixed_state.h"
#include "native/native_vkb_pipeline.h"
#include "native/native_vkb_pipeline_warm.h"
#include "native/vkb_core/vkb_device.h"
#include "native/vkb_core/liverpool_to_vk.h"
#include "native/shadps4/video_core/renderer_vulkan/vk_instance.h"
#include "native/native_vkb_side_census.h"
#include "native/shadps4/video_core/renderer_vulkan/vk_shader_boundary.h"
#include "native/shadps4/video_core/renderer_vulkan/vk_shader_util.h"
#include "native/vkb_core/sampler.h"
#include "native/native_g0_census.h"
#include "native/native_vkb_indirect.h"
#include "native/native_c8.h"
#include "native/native_c8_graph.h" // r3g5 H1: Reads (guest reads on the native record path)
#include "native/native_vkb_work_census.h"
#include "native/render_core/tally.h"


extern "C" int runtime_memory_read_backing(uintptr_t address, void* data, uint64_t size);

// debug (race hunt 2026-12-01, TLG_VKB_DEAD_VIEW_CHECK=1): the last draw binding of each view seen by FastRow, for the view destructor's check
namespace Core::Vkb {
namespace {
struct BoundNote {
    u64 view, submit;
    u32 stage_slot, pgm;
};
BoundNote g_bound[1u << 16];
u32 BoundIndex(u64 view) {
    return static_cast<u32>((view >> 4) * 0x9e3779b97f4a7c15ull >> 48);
}
} // namespace
void NoteBound(u64 view, u32 stage, u32 slot, u32 pgm) {
    g_bound[BoundIndex(view)] = {view, GraphicsSubmits(), stage << 8 | slot, pgm};
}
bool BoundInfo(u64 view, u64& submit, u32& stage_slot, u32& pgm) {
    const BoundNote n = g_bound[BoundIndex(view)];
    if (n.view != view) {
        return false;
    }
    submit = n.submit, stage_slot = n.stage_slot, pgm = n.pgm;
    return true;
}
} // namespace Core::Vkb

namespace Core::Vkb::Graphics {

namespace {

using Util::Mix;

// r3g5 H1: every engine-object read of this file goes through Rd (and the few raw reads note themselves): counted when the thread is inside the C8 guard
// (View::NoGuestReadScope: the unit's producer, or a tagged job's Prepare / Run), one thread-local test otherwise
// r3g8 port handles: while a native draw with a PortDraw records on this thread (PortScope), Rd serves the words of the objects its resolver copied
// r3g11: the words copied per object kind (what the record path and the canonical record read): views to + 0x84, resources and buffers to + 0x1a4 (their
// rename words + 0x60 .. + 0x6c and the rename sequence + 0x160 included), samplers to + 0x64, the fetch shader to + 0x38, an input layout to its last element
constexpr u32 PortViewBytes = 0x88, PortBufferBytes = 0x1a8, PortSamplerBytes = 0x68, PortFetchBytes = 0x38, PortLayoutMin = 0x438;
thread_local const PortDraw* t_port = nullptr;
std::atomic<u64> c_port_miss{0}; ///< Rd of an object or offset the draw's resolver did not copy (then read from the engine, counted by Reads)
const u8* PortWords(u64 object);
const u8* PortWordsSized(u64 object, u64 need); ///< (the copy holds at least `need` bytes)
template <typename T>
T Rd(u64 base, u64 offset) {
    if (t_port != nullptr) [[unlikely]] {
        if (const u8* w = PortWordsSized(base, offset + sizeof(T)); w != nullptr) {
            T value;
            std::memcpy(&value, w + offset, sizeof(T));
            return value;
        }
        c_port_miss.fetch_add(1, std::memory_order_relaxed);
    }
    Core::C8::Reads::Note(base + offset, Core::C8::Reads::Reader::GraphicsRd);
    return Util::Rd<T>(base, offset);
}
/// r3g8: the object helpers of native_vkb_objects given the port copies (no engine read) while a port draw records; the engine objects otherwise
bool BufferOfObjectP(u64 buffer, u64 offset, u64 size, Core::Vkb::BufferWindow& w) {
    if (t_port != nullptr && buffer != 0 && PortWords(buffer) != nullptr) {
        return Core::Vkb::BufferOfObjectFields(buffer, Rd<u64>(buffer, 0x10), Rd<u64>(buffer, 0x30), Rd<u32>(buffer, 0x180), offset, size, w);
    }
    return Core::Vkb::BufferOfObject(buffer, offset, size, w);
}
bool ViewRangeP(u64 view, bool srv, u64 buffer, u64 bytes, u64& offset, u64& size) {
    if (t_port != nullptr) {
        const u8* wv = view != 0 ? PortWords(view) : nullptr;
        const u8* wb = buffer != 0 ? PortWords(buffer) : nullptr;
        if (wv != nullptr && wb != nullptr) {
            const Core::Vkb::CopyReadScope copies;
            return Core::Vkb::ViewRange(reinterpret_cast<u64>(wv), srv, reinterpret_cast<u64>(wb), bytes, offset, size);
        }
    }
    return Core::Vkb::ViewRange(view, srv, buffer, bytes, offset, size);
}
vk::Sampler SamplerForP(u64 object, bool compare, s32 bias_q, u32 aniso) {
    if (t_port != nullptr && object != 0) {
        if (const u8* w = PortWords(object); w != nullptr) {
            const Core::Vkb::CopyReadScope copies; // (the sampler's id + 0x10 and fields + 0x30 .. + 0x64 from the copy; samplers are memoized by id)
            return Core::Vkb::SamplerFor(reinterpret_cast<u64>(w), compare, bias_q, aniso);
        }
    }
    return Core::Vkb::SamplerFor(object, compare, bias_q, aniso);
}
inline u64 ObjectClass(u64 object) {
    if (object != 0 && IsHeapPointer(object)) { // (Util::ObjectClass dereferences only engine objects)
        Core::C8::Reads::Note(object, Core::C8::Reads::Reader::ObjectClassCall);
    }
    return Util::ObjectClass(object);
}
/// r3g7: inside a C8 unit (UnitValidation open on this thread): the per-stage worker timers below run (Bench draw_* phases)
thread_local u32 t_in_unit = 0;
struct UnitTimer {
    explicit UnitTimer(Core::C8::Bench::Phase p) : phase(p), t0(t_in_unit != 0 ? __rdtsc() : 0) {} // r3g14: TSC (steady_clock is a slow call under Wine)
    ~UnitTimer();
    static u64 NowSteadyNs() {
        return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
    }
    UnitTimer(const UnitTimer&) = delete;
    UnitTimer& operator=(const UnitTimer&) = delete;
    Core::C8::Bench::Phase phase;
    u64 t0;
};
using BP = Core::C8::Bench::Phase;
/// r3g14: TSC sub-counters of PortResolver::Resolve (a steady_clock read costs far more than rdtsc under Wine); converted to ns at report time from one
/// calibration (TSC against steady_clock since the first use)
inline u64 Tsc() {
    return __rdtsc();
}
enum class RT : u8 { VariantKey, VariantMiss, Flat, Probe, Shard, Recheck, Copy, Fresh, Arena, Elements, Overhead, Count };
constexpr const char* RTNames[] = {"variant_key_and_lookup", "variant_miss_checks", "flat_layouts", "unit_table_probe", "process_cache_lookup",
                                   "rename_recheck_reads", "object_copy", "freshness_compare", "port_draw_arena", "elements", "timer_overhead"};
static_assert(std::size(RTNames) == static_cast<size_t>(RT::Count));
std::array<std::atomic<u64>, static_cast<size_t>(RT::Count)> c_rt_ticks{};
std::atomic<u64> c_rt_units{0}, c_rt_draws{0};
thread_local std::array<u64, static_cast<size_t>(RT::Count)> t_rt{}; ///< (this thread's, flushed per unit)
thread_local u64 t_rt_draws = 0;
inline void RtAdd(RT k, u64 ticks) {
    t_rt[static_cast<size_t>(k)] += ticks;
}
double TscNsPerTick() {
    static std::atomic<double> fixed{0.0}; // (fixed once a few seconds of TSC passed: later calls read no clock)
    if (const double f = fixed.load(std::memory_order_relaxed); f != 0.0) {
        return f;
    }
    static const u64 tsc0 = Tsc();
    static const auto wall0 = std::chrono::steady_clock::now();
    const u64 dt = Tsc() - tsc0;
    const double ns = static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - wall0).count());
    const double r = dt > 1000000 ? ns / static_cast<double>(dt) : 0.0;
    if (ns > 3e9 && r != 0.0) {
        fixed.store(r, std::memory_order_relaxed);
    }
    return r;
}
using ReadSite = Core::C8::Reads::SiteScope;
using RS = Core::C8::Reads::Site;
/// r3g5 H1: the native_draw.cpp readers, one note per call that names an object (they read engine objects inside, not instrumented there)
namespace Nd {
inline void N(u64 object) {
    if (object != 0) {
        Core::C8::Reads::Note(object, Core::C8::Reads::Reader::DrawHelperCall);
    }
}
inline u64 FetchObjectOf(u64 ctx, u64 vs) {
    N(ctx);
    return Core::NativeDraw::FetchObjectOf(ctx, vs);
}
inline u64 FetchObjectFor(u64 input_layout, u64 vs) {
    N(input_layout != 0 ? input_layout : vs);
    return Core::NativeDraw::FetchObjectFor(input_layout, vs);
}
template <typename... A>
inline const VkbVulkan::FixedState* FixedStateOf(u64 ctx, A... a) {
    N(ctx);
    return Core::NativeDraw::FixedStateOf(ctx, a...);
}
inline void BuildUserLayout(u64 ctx, u32 stage, u64 shader, u32 inputs_offset, bool tags, Core::NativeDraw::UserLayout& out) {
    N(shader);
    Core::NativeDraw::BuildUserLayout(ctx, stage, shader, inputs_offset, tags, out);
}
inline void BuildUserLayoutFrom(const Core::NativeDraw::SlotReader& reader, u32 stage, u64 shader, u32 inputs_offset, bool tags, Core::NativeDraw::UserLayout& out) {
    N(shader);
    Core::NativeDraw::BuildUserLayoutFrom(reader, stage, shader, inputs_offset, tags, out);
}
inline bool VertexElementOf(u64 ctx, u32 element, Core::NativeDraw::VertexElement& out) {
    N(ctx);
    return Core::NativeDraw::VertexElementOf(ctx, element, out);
}
inline bool VertexElementFrom(u64 layout, u32 element, const Core::NativeDraw::VertexSlot* slots, u32 slot_count, Core::NativeDraw::VertexElement& out) {
    N(layout);
    return Core::NativeDraw::VertexElementFrom(layout, element, slots, slot_count, out);
}
inline std::array<u64, 2> UsedSlotsOf(u64 shader, u32 type) {
    N(shader);
    return Core::NativeDraw::UsedSlotsOf(shader, type);
}
} // namespace Nd
using Util::Source;
using Util::SourceOf;
using VkbShader::HwStage;
using VkbShader::SwStage;

// the device context (Ctx in native_draw.cpp)
constexpr u64 CtxInputLayout = 0x68, CtxRenderTargetCount = 0x4484, CtxRenderTargets = 0x4488, CtxDepthStencilView = 0x44d0, CtxPixelShader = 0x4690,
              CtxVertexShader = 0x4698, CtxTarget7 = 0x130e0;
constexpr u64 SrvTable(u32 stage) {
    return 0x580 + stage * 0x400;
}

/// One stage of a variant: its program, the user data it was specialized with (kept: the info's spans point into it), its module and its slot map
struct Stage {
    u32 index{};                          ///< 0 vertex, 1 pixel (the engine's stage numbers)
    u64 shader{};                         ///< the shader object it was compiled from
    Core::NativeDraw::UserLayout layout;
    Core::NativeDraw::UserLayout live;    ///< the user data of the current draw (the flat user data buffer only)
    std::vector<vk::ImageViewType> image_types;
    std::vector<std::unique_ptr<VideoCore::Vkb::Sampler>> constant_samplers; ///< per sampler: ours from the S# the shader holds as a constant (null: from a slot)
    std::vector<Core::NativeDesc::SamplerDesc> constant_descs; ///< issue 42: per sampler, the constant S#'s description (for a draw's bias / anisotropy)
    std::vector<u32> constant_ids;                             ///< issue 42: per sampler, a session-unique number of the constant S# (0: from a slot), for the per-thread memo
    bool has_flat{};
    std::unique_ptr<VkbShader::Info> info;
    VkbShader::RuntimeInfo runtime{};
    VkbShader::RuntimeInfo runtime_in{};   ///< the runtime info and bindings as handed to the translator (the store's inputs: the pipeline
    VkbShader::Backend::Bindings start_in{}; ///< warm-up names the list entry of this stage by them)
    vk::ShaderModule module{};
    std::vector<Source> buffers, images, samplers;
    u32 row_start{}; ///< R2 (record mode): the stage's first entry in the draw's row
    u32 kept{};      ///< its module's place in ShaderDump (a capture's program library names it)
    std::vector<u32> spirv; ///< with the geometry scene on only (geometry_live/own.h): it makes a pipeline of its own from it
};

struct Variant {
    Stage vs, ps;
    bool has_ps{};
    VkbShader::Gcn::FetchShaderData fetch{};
    bool has_fetch{};
    std::vector<Source> attributes; ///< per fetch attribute: the vertex buffer table element it reads (tag kind 5)
    VkbVulkan::Vkb::GraphicsPipelineKey key{};
    std::array<vk::Format, 8> color_formats{}; ///< the pipeline's attachment formats (our views are made in them)
    vk::Format depth_format{};                 ///< our depth image's format (the pipeline's depth format)
    std::unique_ptr<VkbVulkan::Vkb::GraphicsPipeline> pipeline;
    bool ok{};
    bool record{};     ///< R2: compiled in record mode (resources through the global set and the draw's row)
    bool draw_row{};   ///< G1: the row base from the draw (gl_BaseInstance), for indirect groups
    Variant* row_twin{}; ///< G1: of a record variant: its draw-row twin (null: none)
    bool row_twin_tried{};
    u32 row_dwords{};  ///< R2: the entries of a draw's row
    bool hdr_out{};    ///< the engine's HDR output pass (its pixel shader is render device + 0xff8): the upscale point with HDR on (Aa::RunUpscaleHdr)
    s32 in_library{-1}; ///< its place in a capture's program library (scene_replay/draw_tap.h)
};
void NoteProgram(Variant& v, bool indirect); ///< (a capture only)
void KeepForGeometry(Variant& v, bool indirect); ///< (with the geometry scene on only)
} // namespace
// r3g8 port handles (see PortResolver in the header)
struct PortObject {
    u64 object{}, id{};
    u32 gen{};      ///< r3g10: ObjectPointerGen when copied (the canonical record's generation of a port draw: as at publication)
    u64 rename{};   ///< r3g11: + 0x160 (the engine's rename sequence: moves at every rename of a buffer) when copied
    u64 address{};  ///< r3g11: + 0x60 (a buffer's V# address words) when copied
    std::vector<u8> words; ///< the object's first words (its kind's size)
};
struct PortDraw;
struct PortUnit {
    std::unordered_map<u64, std::shared_ptr<const PortObject>> index; ///< by engine object pointer (shared with the process-wide object cache)
    // r3g10: the resolver's memo (a UnitMemo: freshness, shader bits, fetch gate, variant key, across the unit's descriptions)
    std::shared_ptr<void> memo;
    /// r3g11: the input elements by (variant, layout, vertex table)
    std::map<std::vector<u64>, std::vector<Core::NativeDraw::VertexElement>> elements;
    /// r3g12: the resolver's flat table of the unit's distinct references (object pointer -> its copy; open addressing, grown at half load)
    std::vector<std::pair<u64, const PortObject*>> refs = std::vector<std::pair<u64, const PortObject*>>(1024);
    u32 ref_count{};
    /// r3g12: the variant per description words (no engine read: objects, ids, shader resource slots, fixed state, the structural fields)
    struct VariantEntry {
        std::vector<u64> words;
        const void* variant{};
        u64 key{};
        NativeWhy refused{NativeWhy::Count}; ///< Count: accepted
    };
    std::unordered_map<u64, std::vector<VariantEntry>> variants;
    std::unordered_map<u64, u64> classes; ///< r3g13: a shader resource object's class (ObjectClassMemo: what of it the variant depends on), once per unit
    std::deque<PortDraw> draws; ///< r3g14: the unit's PortDraws (arena: desc.port aliases the unit's own shared_ptr, no allocation per draw)
    std::vector<std::shared_ptr<const void>> keep; ///< r3m3: the reused cross-frame entries this unit's draws point into (their elements, layouts)
    u64 resolved{}, variant_hits{}; ///< (flushed to the process counters when the resolver goes)
};
struct PortDraw {
    const PortUnit* unit{}; ///< r3g14: the unit that owns this draw (desc.port shares the unit's lifetime: the PortDraws live in the unit's arena)
    const void* variant{};                                ///< the plain Variant (never destroyed)
    u64 key{};
    const std::vector<Core::NativeDraw::VertexElement>* elements{}; ///< per fetch attribute, as DecodeFromDesc decodes it (the unit's element cache; null: none)
    /// r3g9: per stage (0 vertex, 1 pixel) with flat user data, its layout built at publication by BuildFlatFromDesc (the shader object and the slot objects
    /// read then); BindStage's flat walk reads it instead of building st.live
    std::array<std::shared_ptr<const Core::NativeDraw::UserLayout>, 2> flat;
};
std::atomic<u64> c_port_flat_resolved{0}, c_port_flat_bound{0}, c_port_cache_hits{0}, c_port_cache_recopied{0}, c_port_elements_hits{0};
namespace {
thread_local const PortObject* t_port_last = nullptr;
const PortObject* PortFind(u64 object) {
    if (t_port == nullptr || object == 0) {
        return nullptr;
    }
    if (const PortObject* last = t_port_last; last != nullptr && last->object == object) {
        return last;
    }
    // r3m3: the unit's flat reference table (every object the unit resolved or reused; their lifetime is held by `index` or by the reused entries)
    const auto& refs = t_port->unit->refs;
    const size_t mask = refs.size() - 1;
    for (size_t at = ((object >> 4) * 0x9e3779b97f4a7c15ull >> 40) & mask;; at = (at + 1) & mask) {
        if (refs[at].first == object) {
            t_port_last = refs[at].second;
            return t_port_last;
        }
        if (refs[at].first == 0) {
            return nullptr;
        }
    }
}
const u8* PortWords(u64 object) {
    const PortObject* o = PortFind(object);
    return o != nullptr ? o->words.data() : nullptr;
}
const u8* PortWordsSized(u64 object, u64 need) {
    const PortObject* o = PortFind(object);
    return o != nullptr && need <= o->words.size() ? o->words.data() : nullptr;
}
/// The port draw of the native draw recording on this thread (restored at scope end)
struct PortScope {
    explicit PortScope(const PortDraw* p) : prev(t_port) {
        t_port = p;
        t_port_last = nullptr;
    }
    ~PortScope() {
        t_port = prev;
        t_port_last = nullptr;
    }
    PortScope(const PortScope&) = delete;
    PortScope& operator=(const PortScope&) = delete;
    const PortDraw* prev;
};
std::atomic<u64> c_port_resolved{0}, c_port_objects{0}, c_port_draws{0}, c_port_variant_gone{0}, c_port_lock_free{0};
std::array<std::atomic<u64>, static_cast<size_t>(NativeWhy::Count)> c_port_refused{};


std::mutex mutex;
std::unordered_map<u64, std::unique_ptr<Variant>> variants;
std::unordered_map<u64, std::unique_ptr<Variant>> record_variants; ///< R2: the record-mode twin of a variant (same key)
std::atomic<u64> c_record_twins_made{0}; ///< C8d (P-A5): record_variants entries made (a native cache entry without a twin is looked up again when it moves)
std::unordered_map<u64, std::unique_ptr<Variant>> row_variants;    ///< G1: the draw-row twin of a record variant (same key)
std::unique_ptr<VkbShader::Pools> pools;
VkbShader::Profile profile{};
VkbShader::Profile record_profile{}; ///< R2: the profile with the constant offset layout (a read-only guest buffer's offset and size in the row)
VkbShader::Profile row_profile{};    ///< GPU-driven shadows G1: record_profile with the row base from the draw (gl_BaseInstance)
std::atomic<u64> c_rec_compiled{0}, c_rec_refused{0}, c_rec_draws{0}, c_rec_fallback{0}, c_rec_row_fail{0};
std::array<std::atomic<u64>, 8> c_rec_refused_by{};
constexpr std::array<const char*, 8> RecRefusedNames{"flat_user_data", "written_buffer", "not_indexed_buffer", "bda_or_fault", "image_without_key", "compile", "pipeline", "other"};
/// R2 / R3 switch: TLG_VKB_RECORD=1 (the global set is made) and the scope; this step: the shadow cascades (Z pass views 1, 2)
thread_local bool t_row_failed = false;
thread_local std::array<u64, 24> t_pipe_words16{}; ///< R7 step D: the key of a cache miss, stored when the slow path found the pipeline
thread_local u64 t_pipe_hash = 0;
thread_local bool t_pipe_pending = false; ///< R3: the record-mode draw could not build its row (it is drawn the plain way)
bool RecordOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_RECORD"); return e == nullptr || e[0] != '0'; }();
    return on;
}
const VkbVulkan::Instance* instance = nullptr;

enum Fail : u32 { FailLayout, FailNoCode, FailTranslation, FailFetch, FailNoDynamicVertexInput, FailPipeline, FailCount };
constexpr std::array<const char*, FailCount> FailNames{"user_data_layout", "no_program", "translation", "fetch_shader", "no_dynamic_vertex_input", "pipeline"};
std::array<std::atomic<u64>, FailCount> c_fail{};
std::atomic<u64> c_draws{0}, c_by_kind[3]{}, c_no_vs{0}, c_special{0}, c_no_fixed{0}, c_found{0}, c_compiled{0}, c_failed{0}, c_compile_ns{0}, c_key_ns{0};
std::atomic<u64> c_depth_only{0}, c_targets_seen{0}, c_unsupported_layout_bits{0};
/// D3 census (note 77, TLG_VKB_TARGET_CENSUS=1, debug only): at each variant compile, every bound target's engine description (the view's format and dimension at
/// + 0x40 / + 0x44, its texture's sample count at + 0x194) against what the PS4 register block in the view gives (format, number type, swap, blend bypass, samples)
bool TargetCensusOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_TARGET_CENSUS"); return e != nullptr && e[0] == '1'; }();
    return on;
}
std::mutex target_census_mutex;
std::map<std::string, u64> target_census;
void TargetCensusNote(std::string line) {
    std::scoped_lock lock{target_census_mutex};
    ++target_census[std::move(line)];
}
std::atomic<u64> c_src[2][3][2]{}; ///< [stage vs/ps][buffers/images/samplers][mapped/unmapped]
std::atomic<u64> c_attr_mapped{0}, c_attr_unmapped{0};
std::atomic<u64> c_recorded{0}, c_record_ns{0}, c_skip_not_compiled{0}, c_skip_buffer{0}, c_skip_image{0}, c_skip_sampler{0}, c_skip_uav{0}, c_skip_special{0}, c_skip_target{0},
    c_skip_depth{0}, c_late_views{0}, c_skip_vertex{0}, c_skip_index{0}, c_skip_indirect{0}, c_skip_no_attachment{0}, c_indirect_recorded{0}, c_new_passes{0}, c_flat_rebuilt{0};
std::atomic<u64> c_base_vertex_vulkan{0}, c_base_vertex_shader{0}, c_base_vertex_other_register{0}; ///< issue 36: direct draws with a first vertex: added by Vulkan /
                                                                                                    ///< left to the shader's own code / fetch shader reads another register (Vulkan, as before)

u64 NowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

bool Ready() {
    if (instance != nullptr) {
        return true;
    }
    if (!Core::Vkb::Device::Ready()) { // merge note 5: the backend's own device, made by its presenter
        return false;
    }
    instance = &Core::Vkb::Device::Instance();
    profile = Core::Vkb::Device::Profile();
    record_profile = profile;
    record_profile.constant_offsets = true;
    row_profile = record_profile;
    row_profile.row_base_from_draw = true;
    Core::Vkb::Indirect::Init(*instance);
    Core::Vkb::ShaderStore::Open(profile); // TLG_VKB_SHADER_PREBUILD (no-op when off)
    pools = std::make_unique<VkbShader::Pools>();
    return true;
}

/// The colour target words of a bound render target view (the 14 words of its block at + 0x54; word 0 zero: not a target)
bool ColorWords(u64 view, std::array<u32, Core::NativeTarget::RawTargetWords::ColorWords>& out) {
    out = {};
    if (view == 0 || Rd<u32>(view + 0x54, 0) == 0) {
        return false;
    }
    for (u32 k = 0; k < 14; ++k) {
        out[k] = Rd<u32>(view + 0x54, k * 4);
    }
    return true;
}

/// The render target views of the draw, slots 0 to 7 (slot 7 is the object at ctx + 0x130e0)
std::array<u64, 8> TargetViews(u64 ctx) {
    std::array<u64, 8> views{};
    const u32 count = Rd<u32>(ctx, CtxRenderTargetCount);
    for (u32 slot = 0; slot < 7; ++slot) {
        views[slot] = slot < count ? Rd<u64>(ctx, CtxRenderTargets + slot * 8) : 0;
    }
    views[7] = Rd<u64>(ctx, CtxTarget7);
    return views;
}

Core::NativeTarget::DepthTarget DepthOf(u64 ctx) {
    std::array<u32, Core::NativeTarget::RawTargetWords::DepthWords> words{};
    if (const u64 dsv = Rd<u64>(ctx, CtxDepthStencilView); dsv != 0) {
        for (u32 k = 0; k < words.size(); ++k) {
            words[k] = Rd<u32>(dsv + 0x58, k * 4);
        }
    }
    return Core::NativeTarget::DepthFromWords(words.data());
}

/// D3 (note 77): the targets described from the engine's own objects (the view's DXGI format at + 0x40, its texture's sample count at + 0x194) instead of the PS4
/// register block the engine keeps in each view (+ 0x54 colour, + 0x58 depth). The values stay in the recompiler's terms (its export conversion needs them).
/// A format missing from the table below falls back to the words (counted).
/// TLG_VKB_TARGET_CHECK=1 (debug): both descriptions at every variant compile, differences counted and the first ones listed.
bool TargetCheckOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_TARGET_CHECK"); return e != nullptr && e[0] == '1'; }();
    return on;
}
std::atomic<u64> c_targets_engine{0}, c_targets_unmapped{0}, c_target_checks{0}, c_target_check_differences{0};
std::mutex target_check_mutex;
std::vector<std::string> target_check_lines;
void TargetCheckNote(std::string line) {
    c_target_check_differences.fetch_add(1, std::memory_order_relaxed);
    std::scoped_lock lock{target_check_mutex};
    if (target_check_lines.size() < 16) {
        target_check_lines.push_back(std::move(line));
    }
}

/// A DXGI render target format in colour buffer terms: format, number type, component swap (note 77 census, heaviest save; the other rows follow the same rules)
struct CbFormat {
    u32 format{}, number_type{};
    Core::NativeTarget::ColorTarget::SwapMode swap{};
};
std::optional<CbFormat> CbFormatOf(u32 dxgi) {
    using Swap = Core::NativeTarget::ColorTarget::SwapMode;
    constexpr u32 Unorm = 0, Snorm = 1, Uint = 4, Sint = 5, Srgb = 6, Float = 7;
    switch (dxgi) {
    case 2: return CbFormat{14, Float};                 // R32G32B32A32_FLOAT
    case 1: case 3: return CbFormat{14, Uint};          // R32G32B32A32_TYPELESS / _UINT
    case 4: return CbFormat{14, Sint};
    case 9: case 10: return CbFormat{12, Float};        // R16G16B16A16_TYPELESS / _FLOAT (seen)
    case 11: return CbFormat{12, Unorm};
    case 12: return CbFormat{12, Uint};
    case 13: return CbFormat{12, Snorm};
    case 14: return CbFormat{12, Sint};
    case 16: return CbFormat{11, Float};                // R32G32_FLOAT
    case 15: case 17: return CbFormat{11, Uint};
    case 18: return CbFormat{11, Sint};
    case 23: case 24: return CbFormat{9, Unorm};        // R10G10B10A2_TYPELESS / _UNORM (seen)
    case 25: return CbFormat{9, Uint};
    case 26: return CbFormat{6, Float};                 // R11G11B10_FLOAT (seen)
    case 27: case 28: return CbFormat{10, Unorm};       // R8G8B8A8_TYPELESS / _UNORM (seen)
    case 29: return CbFormat{10, Srgb};                 // R8G8B8A8_UNORM_SRGB (seen)
    case 30: return CbFormat{10, Uint};
    case 31: return CbFormat{10, Snorm};
    case 32: return CbFormat{10, Sint};
    case 33: case 34: return CbFormat{5, Float};        // R16G16_TYPELESS / _FLOAT (seen)
    case 35: return CbFormat{5, Unorm};
    case 36: return CbFormat{5, Uint};
    case 37: return CbFormat{5, Snorm};
    case 38: return CbFormat{5, Sint};
    case 41: return CbFormat{4, Float};                 // R32_FLOAT
    case 39: case 42: return CbFormat{4, Uint};
    case 43: return CbFormat{4, Sint};
    case 48: case 49: return CbFormat{3, Unorm};        // R8G8_TYPELESS / _UNORM
    case 50: return CbFormat{3, Uint};
    case 51: return CbFormat{3, Snorm};
    case 52: return CbFormat{3, Sint};
    case 53: case 54: return CbFormat{2, Float};        // R16_TYPELESS / _FLOAT
    case 56: return CbFormat{2, Unorm};
    case 57: return CbFormat{2, Uint};
    case 58: return CbFormat{2, Snorm};
    case 59: return CbFormat{2, Sint};
    case 60: case 61: return CbFormat{1, Unorm};        // R8_TYPELESS / _UNORM (seen)
    case 62: return CbFormat{1, Uint};
    case 63: return CbFormat{1, Snorm};
    case 64: return CbFormat{1, Sint};
    case 87: case 88: case 90: return CbFormat{10, Unorm, Swap::Alternate}; // B8G8R8A8 / B8G8R8X8 / _TYPELESS (seen)
    case 91: return CbFormat{10, Srgb, Swap::Alternate};
    // the engine's HDR display buffer (its swap chain textures with HDR on): the view's own register words give format 9 (10:10:10:2), unorm, alternate swap
    // (2026-12-04, garden with TLG_VKB_HDR_TEST=1): the console's A2R10G10B10 display layout (video out 0x88740000)
    case 101: return CbFormat{9, Unorm, Swap::Alternate};
    default: return std::nullopt;
    }
}
u32 TextureSamples(u64 view) {
    const u64 resource = Rd<u64>(view, 0x30);
    return std::max(resource != 0 && IsHeapPointer(resource) ? Rd<u32>(resource, 0x194) : 1u, 1u);
}

/// A bound colour target in the recompiler's terms (false: none bound)
bool ColorOf(u64 view, Core::NativeTarget::ColorTarget& out) {
    out = {};
    if (view == 0) {
        return false;
    }
    if (const auto f = CbFormatOf(Rd<u32>(view, 0x40))) {
        out.base_address = 1; // ColorTarget's "bound" test is base_address && format; the backend never uses the address
        out.info.format = f->format;
        out.info.number_type = f->number_type;
        out.info.comp_swap = f->swap;
        out.attrib.num_samples_log2 = out.attrib.num_fragments_log2 = static_cast<u32>(std::bit_width(TextureSamples(view)) - 1);
        c_targets_engine.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    c_targets_unmapped.fetch_add(1, std::memory_order_relaxed);
    std::array<u32, Core::NativeTarget::RawTargetWords::ColorWords> words;
    if (!ColorWords(view, words)) {
        return false;
    }
    out = Core::NativeTarget::ColorFromWords(words.data());
    return true;
}

/// The depth target in the recompiler's terms
struct DepthDesc {
    Core::NativeTarget::DepthTarget::ZFormat z{Core::NativeTarget::DepthTarget::ZFormat::Invalid};
    Core::NativeTarget::DepthTarget::StencilFormat stencil{Core::NativeTarget::DepthTarget::StencilFormat::Invalid};
    u32 samples{1};
};
DepthDesc DepthWordsDesc(u64 ctx) {
    const Core::NativeTarget::DepthTarget depth = DepthOf(ctx);
    DepthDesc d;
    d.z = depth.DepthValid() ? depth.z_info.format : Core::NativeTarget::DepthTarget::ZFormat::Invalid;
    d.stencil = depth.StencilValid() ? depth.stencil_info.format : Core::NativeTarget::DepthTarget::StencilFormat::Invalid;
    d.samples = depth.NumSamples();
    return d;
}
DepthDesc DepthDescOf(u64 ctx) {
    using Z = Core::NativeTarget::DepthTarget::ZFormat;
    using S = Core::NativeTarget::DepthTarget::StencilFormat;
    const u64 dsv = Rd<u64>(ctx, CtxDepthStencilView);
    if (dsv == 0) {
        return {};
    }
    DepthDesc d;
    switch (Rd<u32>(dsv, 0x40)) {
    case 39: case 40: case 41: d.z = Z::Z32Float; break;                                                          // D32_FLOAT (seen) and its typeless forms
    case 19: case 20: case 21: case 22: case 44: case 45: case 46: case 47: d.z = Z::Z32Float, d.stencil = S::Stencil8; break; // D32S8 / D24S8 (seen; kept as 32 bit float)
    case 53: case 55: case 56: d.z = Z::Z16; break;                                                               // D16_UNORM
    default: c_targets_unmapped.fetch_add(1, std::memory_order_relaxed); return DepthWordsDesc(ctx);
    }
    d.samples = TextureSamples(dsv);
    c_targets_engine.fetch_add(1, std::memory_order_relaxed);
    return d;
}

/// What the variant key takes from a bound target (false: none): the engine's format and sample count, remembered per thread by the view and its unique id (+ 0x10,
/// never reused); with the legacy words, CB_COLOR_INFO and CB_COLOR_ATTRIB (or DB_Z_INFO and DB_STENCIL_INFO for the depth view)
bool TargetKey(u64 view, bool depth, u64& a, u64& b) {
    if (view == 0) {
        return false;
    }
    const u64 block = view + (depth ? 0x58 : 0x54);
    const auto words = [&] {
        if (!depth && Rd<u32>(block, 0) == 0) {
            return false;
        }
        a = Rd<u32>(block, depth ? 0 : 16), b = Rd<u32>(block, depth ? 4 : 20);
        return true;
    };
    struct Entry {
        u64 view{}, id{~0ull}, a{}, b{};
        bool mapped{};
    };
    thread_local std::array<Entry, 256> memo{};
    const u64 id = Rd<u64>(view, 0x10);
    Entry& e = memo[((view >> 4) ^ (view >> 12) ^ id) & 255];
    if (e.view != view || e.id != id) {
        const u32 dxgi = Rd<u32>(view, 0x40);
        e = {view, id, 0x100000000ull | dxgi, TextureSamples(view), depth || CbFormatOf(dxgi).has_value()};
    }
    if (!e.mapped) {
        return words();
    }
    a = e.a, b = e.b;
    return true;
}

/// The variant of the draw: the shader ids, the fetch object, the fixed state (cached per state, so its address names it), the target words that describe formats and samples,
/// and the class of every object in the shader resource slots the two shaders use
/// The user data offsets (SH register offsets, 0: none) where the console's indirect draw puts the base vertex and the base instance for this vertex shader
u32 IndirectSgprs(u64 vs) {
    const u8 locations = Rd<u8>(Rd<u64>(vs, 0x120), 0x27);
    constexpr u32 VertexStageSgprBase = 0x4c;
    const u32 vertex = (locations & 0xf) == 0 ? 0 : (locations & 0xf) + VertexStageSgprBase;
    const u32 instance = (locations >> 4) == 0 ? 0 : (locations >> 4) + VertexStageSgprBase;
    return vertex | instance << 16;
}

/// Issue 36: the first vertex Vulkan adds to a direct draw (vertexOffset of an indexed draw, firstVertex of the others). The engine hands a draw's first vertex (the
/// base vertex of an indexed draw) to the vertex shader in the user data register the shader names (low nibble of byte 0x27 of its block, 0 = none), and the
/// shader adds it itself: in its fetch shader, or in its own code when it reads its vertices from buffers. A fetch shader becomes Vulkan's vertex input, so its add
/// has to come from Vulkan; a shader that adds it in its own code gets 0 here, or every vertex index is moved twice (the cave walls of s02_05 drew as huge
/// spikes, 650 ms of GPU time a frame). A shader that names no register cannot add it: Vulkan does. A fetch shader that reads another register than the one named
/// keeps the old way (Vulkan adds it) and is counted. Where the hardware index offset is 0 this is the normal renderer's rule (GetDrawOffsets), read from the
/// engine's side. TLG_VKB_BASE_VERTEX=0: the old way, Vulkan always adds it.
bool BaseVertexOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_BASE_VERTEX"); return e == nullptr || e[0] != '0'; }();
    return on;
}
/// (C8b: the rule on the bound vertex shader object `vs`; the callers return `first` unchanged when the switch is off or `first` is 0, before reading `vs`)
u32 VulkanFirstVertexOf(u64 vs, const Variant& v, u32 first) {
    const u32 location = vs != 0 ? (Rd<u8>(Rd<u64>(vs, 0x120), 0x27) & 0xfu) : 0u;
    const bool fetch_reads = v.has_fetch && v.fetch.vertex_offset_sgpr != -1;
    if (location == 0 || fetch_reads) {
        (fetch_reads && location != 0 && v.fetch.vertex_offset_sgpr != static_cast<s8>(location) ? c_base_vertex_other_register : c_base_vertex_vulkan)
            .fetch_add(1, std::memory_order_relaxed);
        return first;
    }
    c_base_vertex_shader.fetch_add(1, std::memory_order_relaxed);
    return 0;
}
u32 VulkanFirstVertex(u64 ctx, const Variant& v, u32 first) {
    if (!BaseVertexOn() || first == 0) {
        return first;
    }
    return VulkanFirstVertexOf(Rd<u64>(ctx, CtxVertexShader), v, first);
}

/// A3 (note 47; TLG_VKB_FAST_KEY, default on, =0 the full key): the same key value as VariantKeyFull, made cheaper. Only the set bits of the
/// shader-resource masks are visited; of a target view's words only the three the key uses are read; a bound object's class is remembered per thread by the object
/// and its unique id (+0x10, never reused), since a view's format, kind and resource and the resource's description do not change for its life.
/// TLG_VKB_KEY_CHECK=1 computes both keys at every draw and counts the differences (must be 0).
u64 ObjectClassMemo(u64 object) {
    if (object == 0 || !IsHeapPointer(object)) { // note 75: an unused slot in the shader's mask can hold anything (0x100000001 crashed here); never dereferenced
        return ObjectClass(object);
    }
    struct Entry {
        u64 object{}, id{~0ull}, cls{};
    };
    thread_local std::unique_ptr<std::array<Entry, 4096>> table;
    if (!table) {
        table = std::make_unique<std::array<Entry, 4096>>();
    }
    const u64 id = Rd<u64>(object, 0x10);
    Entry& e = (*table)[((object >> 3) ^ (object >> 15) ^ id) & 4095];
    if (e.object == object && e.id == id) {
        return e.cls;
    }
    e = {object, id, ObjectClass(object)};
    return e.cls;
}
u64 VariantKeyFull(u64 ctx, u64 vs, u64 ps, u64 fetch, const VkbVulkan::FixedState* fixed, bool indirect);
/// C8b: VariantKeyFast's computation over a source of the draw's words: `src.InputLayout()`, `src.Views()` (TargetViews' array), `src.Dsv()` and
/// `src.Srv(stage, slot)` (the object in a shader resource slot). The context source reads them lazily, in the order the key always read them.
template <typename Src>
u64 VariantKeyCore(const Src& src, u64 vs, u64 ps, u64 fetch, const VkbVulkan::FixedState* fixed, bool indirect) {
    u64 h = Mix(0x6a, Rd<u64>(vs, 0x10));
    if (indirect) {
        h = Mix(h, 0x1d00000000ull | IndirectSgprs(vs));
    }
    h = Mix(h, ps != 0 ? Rd<u64>(ps, 0x10) : 0);
    h = Mix(h, fetch);
    h = Mix(h, src.InputLayout());
    h = Mix(h, reinterpret_cast<u64>(fixed));
    const std::array<u64, 8> views = src.Views();
    for (u32 slot = 0; slot < 8; ++slot) {
        if (u64 a, b; TargetKey(views[slot], false, a, b)) { // D3: the engine's format and samples
            h = Mix(Mix(Mix(h, slot), a), b);
        }
    }
    if (const u64 dsv = src.Dsv(); dsv != 0) {
        if (u64 a, b; TargetKey(dsv, true, a, b)) {
            h = Mix(Mix(h, a), b);
        }
        h = Mix(h, static_cast<u64>(Core::Vkb::ViewFormat(Rd<u64>(dsv, 0x10))));
    }
    for (u32 stage = 0; stage < 2; ++stage) {
        const u64 shader = stage == 0 ? vs : ps;
        if (shader == 0) {
            continue;
        }
        const u64 masks[2] = {Rd<u64>(shader, 0x30 + 0xc0), Rd<u64>(shader, 0x30 + 0xc8)};
        for (u32 half = 0; half < 2; ++half) {
            for (u64 bits = masks[half]; bits != 0; bits &= bits - 1) {
                const u32 s = half * 64 + static_cast<u32>(std::countr_zero(bits));
                h = Mix(Mix(h, stage << 8 | s), ObjectClassMemo(src.Srv(stage, s)));
            }
        }
    }
    return h;
}
/// The key's words from the device context
struct CtxKeySource {
    u64 ctx;
    u64 InputLayout() const {
        return Rd<u64>(ctx, CtxInputLayout);
    }
    std::array<u64, 8> Views() const {
        return TargetViews(ctx);
    }
    u64 Dsv() const {
        return Rd<u64>(ctx, CtxDepthStencilView);
    }
    u64 Srv(u32 stage, u32 slot) const {
        return Rd<u64>(ctx, SrvTable(stage) + slot * 8);
    }
};
u64 VariantKeyFast(u64 ctx, u64 vs, u64 ps, u64 fetch, const VkbVulkan::FixedState* fixed, bool indirect) {
    return VariantKeyCore(CtxKeySource{ctx}, vs, ps, fetch, fixed, indirect);
}
std::atomic<u64> c_key_checks{0}, c_key_differences{0};
u64 VariantKey(u64 ctx, u64 vs, u64 ps, u64 fetch, const VkbVulkan::FixedState* fixed, bool indirect) {
    static const bool fast = [] { const char* e = std::getenv("TLG_VKB_FAST_KEY"); return e == nullptr || e[0] != '0'; }();
    static const bool check = [] { const char* e = std::getenv("TLG_VKB_KEY_CHECK"); return e != nullptr && e[0] == '1'; }();
    if (check) {
        const u64 a = VariantKeyFast(ctx, vs, ps, fetch, fixed, indirect), b = VariantKeyFull(ctx, vs, ps, fetch, fixed, indirect);
        c_key_checks.fetch_add(1, std::memory_order_relaxed);
        if (a != b) {
            c_key_differences.fetch_add(1, std::memory_order_relaxed);
        }
        return b;
    }
    return fast ? VariantKeyFast(ctx, vs, ps, fetch, fixed, indirect) : VariantKeyFull(ctx, vs, ps, fetch, fixed, indirect);
}
u64 VariantKeyFull(u64 ctx, u64 vs, u64 ps, u64 fetch, const VkbVulkan::FixedState* fixed, bool indirect) {
    u64 h = Mix(0x6a, Rd<u64>(vs, 0x10));
    if (indirect) {
        h = Mix(h, 0x1d00000000ull | IndirectSgprs(vs));
    }
    h = Mix(h, ps != 0 ? Rd<u64>(ps, 0x10) : 0);
    h = Mix(h, fetch);
    h = Mix(h, Rd<u64>(ctx, CtxInputLayout));
    h = Mix(h, reinterpret_cast<u64>(fixed));
    const auto views = TargetViews(ctx);
    for (u32 slot = 0; slot < 8; ++slot) {
        if (u64 a, b; TargetKey(views[slot], false, a, b)) { // D3: the engine's format and samples (legacy: CB_COLOR_INFO, CB_COLOR_ATTRIB)
            h = Mix(Mix(Mix(h, slot), a), b);
        }
    }
    if (const u64 dsv = Rd<u64>(ctx, CtxDepthStencilView); dsv != 0) {
        if (u64 a, b; TargetKey(dsv, true, a, b)) { // legacy: DB_Z_INFO, DB_STENCIL_INFO
            h = Mix(Mix(h, a), b);
        }
        h = Mix(h, static_cast<u64>(Core::Vkb::ViewFormat(Rd<u64>(dsv, 0x10))));
    }
    for (u32 stage = 0; stage < 2; ++stage) {
        const u64 shader = stage == 0 ? vs : ps;
        if (shader == 0) {
            continue;
        }
        const u64 lo = Rd<u64>(shader, 0x30 + 0xc0), hi = Rd<u64>(shader, 0x30 + 0xc8);
        for (u32 s = 0; s < 128; ++s) {
            if ((((s < 64 ? lo : hi) >> (s & 63)) & 1) != 0) {
                h = Mix(Mix(h, stage << 8 | s), ObjectClass(Rd<u64>(ctx, SrvTable(stage) + s * 8)));
            }
        }
    }
    return h;
}

/// issue 135: the reuse list of translated stages. A stage of the same code (hash, length, address), stage and mode is taken again when the shadPS4 stage
/// specialization (runtime info, fetch shader, binding start, the kinds of the bound buffers, images and samplers) matches, plus the formats and number
/// conversions of the buffers and vertex attributes. TLG_VKB_TRANSLATE_REUSE=0 turns it off.
bool TranslationReuseOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_TRANSLATE_REUSE"); return e == nullptr || e[0] != '0'; }();
    return on;
}
std::vector<u32> TranslationExtra(const VkbShader::Info& info) {
    std::vector<u32> extra;
    if (info.sw_stage == VkbShader::SwStage::Vertex) {
        if (VkbShader::Gcn::FetchShaderData fetch{}; VkbShader::Gcn::ParseFetchShader(info, fetch)) {
            for (const auto& attribute : fetch.attributes) {
                const auto sharp = attribute.GetSharp(info);
                extra.push_back(static_cast<u32>(sharp.GetDataFmt()) << 16 | static_cast<u32>(sharp.GetNumberFmt()) << 8 | static_cast<u32>(sharp.GetNumberConversion()));
            }
        }
    }
    for (const auto& b : info.buffers) {
        const auto sharp = b.GetSharp(info);
        extra.push_back(static_cast<u32>(sharp.GetDataFmt()) << 24 | static_cast<u32>(sharp.GetNumberFmt()) << 16 | sharp.GetStride() << 1 | (sharp ? 1u : 0u));
    }
    return extra;
}
struct TranslationEntry {
    VkbShader::Info info;
    VkbShader::StageSpecialization spec;
    std::vector<u32> extra;
    VkbShader::RuntimeInfo runtime_out;
    VkbShader::Backend::Bindings binding_out;
    std::vector<u32> spv;
    explicit TranslationEntry(const VkbShader::RuntimeInfo& runtime) : runtime_out{runtime} {}
};
std::mutex translation_mutex;
std::unordered_map<u64, std::vector<std::unique_ptr<TranslationEntry>>> translations;
constexpr size_t MaxTranslationsPerKey = 16;
bool TranslationReuseFind(u64 key, VkbShader::Info& info, VkbShader::RuntimeInfo& runtime, VkbShader::Backend::Bindings& binding, std::vector<u32>& spv) {
    std::scoped_lock lock{translation_mutex};
    const auto it = translations.find(key);
    if (it == translations.end()) {
        return false;
    }
    for (const auto& e : it->second) {
        VkbShader::Info candidate = e->info; // the translated layout, with this draw's user data
        candidate.user_data = info.user_data;
        candidate.pgm_base = info.pgm_base;
        candidate.indexed = info.indexed;
        candidate.constant_offsets = info.constant_offsets;
        candidate.RefreshFlatBuf();
        if (!e->spec.Matches(candidate, runtime, binding) || TranslationExtra(candidate) != e->extra) {
            continue;
        }
        info = std::move(candidate);
        runtime = e->runtime_out;
        binding = e->binding_out;
        spv = e->spv;
        return true;
    }
    return false;
}
void TranslationReuseAdd(u64 key, VkbShader::Info& info, const VkbShader::RuntimeInfo& runtime_in, const VkbShader::RuntimeInfo& runtime_out,
                         const VkbShader::Backend::Bindings& binding_in, const VkbShader::Backend::Bindings& binding_out, const std::vector<u32>& spv) {
    if (info.translation_failed || info.sw_stage == VkbShader::SwStage::TessellationControl || info.sw_stage == VkbShader::SwStage::TessellationEval) {
        return;
    }
    info.RefreshFlatBuf();
    auto e = std::make_unique<TranslationEntry>(runtime_out);
    e->info = info;
    e->spec = VkbShader::StageSpecialization(info, runtime_in, profile, binding_in);
    e->spec.info = &e->info;
    e->extra = TranslationExtra(info);
    e->binding_out = binding_out;
    e->spv = spv;
    std::scoped_lock lock{translation_mutex};
    auto& list = translations[key];
    if (list.size() < MaxTranslationsPerKey) {
        list.push_back(std::move(e));
    }
}

/// Compiles one stage (mutex held): its user data, program, translation, module and slot map
std::atomic<u32> next_constant_id{1}; ///< issue 42: the session-unique numbers of the shaders' constant S#s (Stage::constant_ids)
bool CompileStage(u64 ctx, u64 shader, u32 stage, u64 code_address, Stage& out, VkbShader::Backend::Bindings& binding, bool record = false, bool draw_row = false) {
    const VkbShader::Profile& stage_profile = draw_row ? row_profile : record ? record_profile : profile; // R2, G1
    const HwStage hw = stage == 0 ? HwStage::Vertex : HwStage::Fragment;
    const SwStage sw = stage == 0 ? SwStage::Vertex : SwStage::Fragment;
    const u32 inputs_offset = stage == 0 ? 0x28 : 0x3c;
    Nd::BuildUserLayout(ctx, stage, shader, inputs_offset, false, out.layout);
    if (out.layout.unsupported_types != 0) {
        c_unsupported_layout_bits.fetch_or(out.layout.unsupported_types, std::memory_order_relaxed);
        c_fail[FailLayout].fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    if (code_address == 0 || !IsGuestAddress(code_address)) {
        c_fail[FailNoCode].fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    Core::C8::Reads::Note(code_address, Core::C8::Reads::Reader::ShaderCodeCall); // r3g5 H1: the program's code (header search, translation)
    const u32* code = reinterpret_cast<const u32*>(code_address);
    const auto& binary = VkbAmdGpu::SearchBinaryInfo(code);
    const VkbShader::ShaderParams params{
        .user_data = std::span<const u32, VkbShader::ShaderParams::NumShaderUserData>{out.layout.sgpr.data(), VkbShader::ShaderParams::NumShaderUserData},
        .code = std::span<const u32>{code, binary.length / sizeof(u32)},
        .hash = binary.shader_hash,
    };
    out.info = std::make_unique<VkbShader::Info>(hw, sw, params);
    out.info->pgm_base = params.Base();
    out.info->indexed = record;          // R2: resources through the global set and the draw's row
    out.info->constant_offsets = record; // (the row layout's two entries behind a read-only guest buffer's slot)
    out.row_start = binding.indexed;
    std::vector<u32> spv;
    // note 41, test only: TLG_VKB_TEST_PS_PROBE=<pixel shader hash>: render target 3 gets the coordinates of the shader's first 2D texture sample (x, y) and the first
    // barycentric weight they use (z), so a G-buffer dump shows what the shader receives
    static const u64 probe = [] { const char* e = std::getenv("TLG_VKB_TEST_PS_PROBE"); return e != nullptr ? std::strtoull(e, nullptr, 16) : 0ull; }();
    // TLG_VKB_SHADER_MEMO / TLG_VKB_SHADER_PREBUILD (shader store): a stage translated before with the same inputs, in this session (or an earlier one, on disk), is taken from the store;
    // issue 135: a stage the store lacks may still be in the reuse list (same code, settings and resource kinds, this session). The debug census and the probe work on the
    // translated program, so with them on every stage is translated
    namespace Store = Core::Vkb::ShaderStore;
    const bool debug_tool = Core::Vkb::FlatCensus::On() || probe != 0;
    const Store::Mode store_mode = debug_tool ? Store::Mode::Off : Store::GetMode();
    if (debug_tool && Store::GetMode() != Store::Mode::Off) {
        Store::NoteBypass();
    }
    const bool reuse = TranslationReuseOn() && !debug_tool;
    const u64 reuse_key = Mix(Mix(Mix(binary.shader_hash, binary.length), params.Base()), static_cast<u64>(stage) << 2 | (record ? 1u : 0u) | (draw_row ? 2u : 0u));
    const VkbShader::RuntimeInfo runtime_in = out.runtime;
    const VkbShader::Backend::Bindings binding_in = binding;
    const Store::Inputs store_in{.params = params, .runtime = runtime_in, .start = binding, .salt = draw_row ? 2u : record ? 1u : 0u}; // R2: a record-mode stage is another translation (G1: so is a draw-row one)
    out.runtime_in = runtime_in;
    out.start_in = binding;
    Store::Translation stored;
    const bool found = store_mode != Store::Mode::Off && Store::Find(store_in, stored);
    const bool reused = !found && reuse && TranslationReuseFind(reuse_key, *out.info, out.runtime, binding, spv);
    if (!reused && (!found || store_mode == Store::Mode::Check)) {
        // TLG_VKB_SHADER_RECIPES: a stage the store lacks also keeps its recipe (the guest memory the translation reads, recorded on this thread)
        Core::Vkb::ShaderRecipe::Recording recording{!found && store_mode != Store::Mode::Off && Store::OnDisk() && Core::Vkb::ShaderRecipe::On()};
        const u64 translate_t0 = NowNs();
        const auto program = VkbShader::TranslateProgram(params.code, *pools, *out.info, out.runtime, stage_profile);
        if (out.info->translation_failed) {
            c_fail[FailTranslation].fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        if (Core::Vkb::FlatCensus::On()) { // note 77 census (debug)
            Core::Vkb::FlatCensus::Note(program, shader ? Rd<u64>(shader, 0x120) : 0, inputs_offset, stage == 0 ? "vs" : "ps", out.info->pgm_hash);
        }
        if (probe != 0 && sw == VkbShader::SwStage::Fragment && out.info->pgm_hash == probe) {
            VkbShader::IR::Inst* coords = nullptr;
            for (VkbShader::IR::Block* block : program.blocks) {
                for (VkbShader::IR::Inst& inst : block->Instructions()) {
                    if (coords == nullptr && inst.GetOpcode() == VkbShader::IR::Opcode::ImageSampleImplicitLod && inst.Arg(1).TryInst() != nullptr &&
                        inst.Arg(1).TryInst()->GetOpcode() == VkbShader::IR::Opcode::CompositeConstructF32x2) {
                        coords = inst.Arg(1).TryInst();
                    }
                }
            }
            u32 patched = 0;
            if (coords != nullptr) {
                const VkbShader::IR::Value u = coords->Arg(0), v = coords->Arg(1);
                VkbShader::IR::Value w = u;
                if (const VkbShader::IR::Inst* fma = u.TryInst(); fma != nullptr && fma->GetOpcode() == VkbShader::IR::Opcode::FPFma32) {
                    w = fma->Arg(1);
                }
                for (VkbShader::IR::Block* block : program.blocks) {
                    for (VkbShader::IR::Inst& inst : block->Instructions()) {
                        if (inst.GetOpcode() == VkbShader::IR::Opcode::SetAttribute && inst.Arg(0).Attribute() == VkbShader::IR::Attribute::RenderTarget3) {
                            const u32 comp = inst.Arg(2).U32();
                            inst.SetArg(1, comp == 0 ? u : comp == 1 ? v : comp == 2 ? w : VkbShader::IR::Value{1.0f});
                            ++patched;
                        }
                    }
                }
            }
            LOG_WARNING(Render_Vulkan, "vkb ps probe {:#x}: coordinates {} found, {} exports patched", probe, coords != nullptr, patched);
        }
        spv = VkbShader::Backend::SPIRV::EmitSPIRV(stage_profile, out.runtime, program, binding);
        if (reuse) {
            TranslationReuseAdd(reuse_key, *out.info, runtime_in, out.runtime, binding_in, binding, spv);
        }
        if (!found) {
            Store::NoteBuild(params.hash, static_cast<u32>(hw));
            if (store_mode != Store::Mode::Off && Store::Keep(store_in, stage_profile, *out.info, out.runtime, binding, spv, {}, NowNs() - translate_t0)) {
                recording.Take(store_in, *out.info, 0);
            }
        }
    }
    if (found && (store_mode != Store::Mode::Check || Store::Same(store_in, stored, *out.info, out.runtime, binding, spv, {}))) {
        out.info = std::move(stored.info);
        out.runtime = stored.runtime;
        binding = stored.end;
        spv = std::move(stored.spv);
    }
    { // debug: TLG_VKB_DUMP_SPV=<hashes, hex, comma separated>: each compiled stage of those shaders -> log/vkb_spv/<vs|ps>_<hash>_<n>.spv, its GCN code (.gcn) and user data (.ud)
        static const std::vector<u64> dump_spv = [] {
            std::vector<u64> list;
            if (const char* e = std::getenv("TLG_VKB_DUMP_SPV")) {
                for (const char* p = e; *p != 0;) {
                    char* end = nullptr;
                    const u64 h = std::strtoull(p, &end, 16);
                    if (end == p) {
                        break;
                    }
                    list.push_back(h);
                    p = (*end == ',' || *end == '+') ? end + 1 : end;
                }
            }
            return list;
        }();
        if (std::ranges::find(dump_spv, static_cast<u64>(out.info->pgm_hash)) != dump_spv.end()) {
            static std::atomic<u32> dumped{0};
            const auto dir = Common::FS::GetUserPath(Common::FS::PathType::LogDir) / "vkb_spv";
            std::error_code ec;
            std::filesystem::create_directories(dir, ec);
            const std::string base = (dir / fmt::format("{}_{:08x}_{}_s{}", stage == 0 ? "vs" : "ps", out.info->pgm_hash, dumped.fetch_add(1), Core::Vkb::GraphicsSubmits())).string();
            if (FILE* f = std::fopen((base + ".spv").c_str(), "wb")) {
                std::fwrite(spv.data(), sizeof(u32), spv.size(), f);
                std::fclose(f);
            }
            if (FILE* f = std::fopen((base + ".gcn").c_str(), "wb")) {
                std::fwrite(params.code.data(), sizeof(u32), params.code.size(), f);
                std::fclose(f);
            }
            if (FILE* f = std::fopen((base + ".ud").c_str(), "wb")) {
                std::fwrite(out.layout.sgpr.data(), sizeof(u32), out.layout.sgpr.size(), f);
                std::fclose(f);
            }
        }
    }
    out.module = VkbVulkan::CompileSPV(spv, instance->GetDevice());
    out.kept = Core::Vkb::ShaderDump::Keep(stage == 0 ? Core::Vkb::ShaderDump::Stage::Vertex : Core::Vkb::ShaderDump::Stage::Pixel, out.info->pgm_hash, spv, params.code); // note 89
    if (Core::GeometryOwn::On()) [[unlikely]] {
        out.spirv = spv;
    }
    // the slot map: the same layout with a tag per slot, flattened by the shader's own table walker
    Core::NativeDraw::UserLayout tagged;
    Nd::BuildUserLayout(ctx, stage, shader, inputs_offset, true, tagged);
    const std::span<const u32> real = out.info->user_data;
    out.info->user_data = std::span<const u32>{tagged.sgpr.data(), tagged.sgpr.size()};
    out.info->RefreshFlatBuf();
    const std::vector<u32> flat = out.info->flattened_ud_buf;
    out.info->user_data = real;
    out.info->RefreshFlatBuf();
    const auto count = [&](u32 kind, const Source& s) {
        c_src[stage][kind][s.cls == Source::Class::Unmapped ? 1 : 0].fetch_add(1, std::memory_order_relaxed);
    };
    for (const auto& b : out.info->buffers) {
        Source s = SourceOf(b.sharp_fetch, flat, b.IsSpecial(), b.post_op == VkbShader::SharpFetchPostOp::OffsetByProgramBase);
        if (s.cls == Source::Class::ProgramConstant) {
            const Core::NativeDesc::BufferDesc d = Core::NativeDesc::BufferDescOf(b.GetSharp(*out.info));
            s.address = d.address;
            s.size = d.size;
        }
        out.buffers.push_back(s);
        count(0, s);
    }
    for (const auto& image : out.info->images) {
        out.images.push_back(SourceOf(image.sharp_fetch, flat, false, false));
        count(1, out.images.back());
        out.image_types.push_back(Core::Vkb::ModuleViewType(image.GetSharp(*out.info).GetHostViewType(image.is_array)));
    }
    for (const auto& b : out.info->buffers) {
        out.has_flat |= b.buffer_type == VkbShader::BufferType::Flatbuf;
    }
    out.index = stage;
    out.shader = shader;
    for (const auto& sampler : out.info->samplers) {
        Source s = SourceOf(sampler.sharp_fetch, flat, false, false);
        std::unique_ptr<VideoCore::Vkb::Sampler> constant;
        Core::NativeDesc::SamplerDesc constant_desc{};
        u32 constant_id = 0;
        using Summary = std::remove_cvref_t<decltype(sampler.sharp_fetch)>::Summary;
        if (s.cls == Source::Class::Unmapped && sampler.sharp_fetch.summary == Summary::MultiLoad && sampler.sharp_fetch.load_mask == 0) {
            // the S# is a constant of the shader's code (no table load): our sampler made from it, once
            const auto sharp = sampler.GetSharp(*out.info);
            constant_desc = VideoCore::Vkb::SamplerDescFromSharp(sharp);
            constant_id = next_constant_id.fetch_add(1, std::memory_order_relaxed);
            constant = std::make_unique<VideoCore::Vkb::Sampler>(*instance, constant_desc, VkbAmdGpu::BorderColorBuffer{}, sampler.is_depth);
            s.cls = Source::Class::ProgramConstant;
        }
        out.samplers.push_back(s);
        out.constant_samplers.push_back(std::move(constant));
        out.constant_descs.push_back(constant_desc);
        out.constant_ids.push_back(constant_id);
        count(2, out.samplers.back());
    }
    return true;
}

/// Compiles the variant of the draw (mutex held)
/// R2: can a record-mode stage's resources all be found through the global set and the row (counted by the reason it cannot)
bool RecordEligible(const Stage& st) {
    u32 why = 0;
    if (!RecordEligibleStage(*st.info, &why)) {
        c_rec_refused_by[why].fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    return true;
}

/// The engine's HDR output pixel shader: the object RenderScene's HDR tail binds (render device 0x0689eed8 -> + 0xff8; engine.db 01c593d0 L11504-11698).
/// Its shader objects are made once at start, so the object identifies the pass (its code hash is not needed)
u64 HdrOutputPs() {
    const u64 rd = Core::NativeGuest::R<u64>(Core::NativeGuest::Global(0x0689eed8));
    return rd != 0 ? Core::NativeGuest::R<u64>(rd + 0xff8) : 0;
}
void Compile(u64 ctx, u64 vs, u64 ps, u64 fetch_object, const VkbVulkan::FixedState& fixed, Variant& v, bool indirect, bool record = false, bool draw_row = false) {
    const ReadSite read_site{RS::Variant}; // r3g5 H1
    v.record = record;
    v.draw_row = draw_row;
    v.hdr_out = ps != 0 && ps == HdrOutputPs();
    const u64 t0 = NowNs();
    const u64 vs_gnm = Rd<u64>(vs, 0x120);
    const u64 ps_gnm = ps != 0 ? Rd<u64>(ps, 0x120) : 0;
    Core::NativeShaderEnv::DrawEnv env;
    {
        const Core::NativeShaderEnv::Scope scope{vs_gnm, ps_gnm, fetch_object};
        (void)Core::NativeShaderEnv::Current(env);
    }
    auto& key = v.key;
    // the targets: depth from the depth view's words, colour from each render target view's words (the PS4 description the engine keeps in its views; stated in the notes)
    const DepthDesc depth_desc = DepthDescOf(ctx); // D3 (note 77): from the engine's depth view
    const bool db_enabled = fixed.depth_target || fixed.stencil_target;
    if (TargetCheckOn() && Rd<u64>(ctx, CtxDepthStencilView) != 0) {
        const DepthDesc w = DepthWordsDesc(ctx);
        c_target_checks.fetch_add(1, std::memory_order_relaxed);
        if (w.z != depth_desc.z || w.stencil != depth_desc.stencil || w.samples != depth_desc.samples) {
            TargetCheckNote(fmt::format("depth dxgi {}: words z {} stencil {} samples {}, engine z {} stencil {} samples {}", Rd<u32>(Rd<u64>(ctx, CtxDepthStencilView), 0x40),
                                        static_cast<u32>(w.z), static_cast<u32>(w.stencil), w.samples, static_cast<u32>(depth_desc.z), static_cast<u32>(depth_desc.stencil),
                                        depth_desc.samples));
        }
    }
    const Core::NativeTarget::DepthTarget depth = TargetCensusOn() ? DepthOf(ctx) : Core::NativeTarget::DepthTarget{}; // the census prints the words
    if (const u64 dsv = Rd<u64>(ctx, CtxDepthStencilView); dsv != 0 && TargetCensusOn()) {
        const u64 resource = Rd<u64>(dsv, 0x30);
        TargetCensusNote(fmt::format("depth dxgi {} dim {} flags {} tex_samples {} tex_format {} -> z {} stencil {} samples {} | zvalid {} svalid {} db_enabled {}", Rd<u32>(dsv, 0x40),
                                     Rd<u32>(dsv, 0x44), Rd<u32>(dsv, 0x48), resource != 0 ? Rd<u32>(resource, 0x194) : 0, resource != 0 ? Rd<u32>(resource, 0x190) : 0,
                                     static_cast<u32>(depth.z_info.format), static_cast<u32>(depth.stencil_info.format), depth.NumSamples(), depth.DepthValid() ? 1 : 0,
                                     depth.StencilValid() ? 1 : 0, db_enabled ? 1 : 0));
    }
    key.z_format = depth_desc.z;
    key.stencil_format = depth_desc.stencil;
    if (const u64 dsv = Rd<u64>(ctx, CtxDepthStencilView); dsv != 0) {
        v.depth_format = Core::Vkb::ViewFormat(Rd<u64>(dsv, 0x10));
    }
    if (v.depth_format != vk::Format::eD32SfloatS8Uint) {
        key.stencil_format = Core::NativeTarget::DepthTarget::StencilFormat::Invalid; // our depth image has no stencil
    }
    if (v.depth_format == vk::Format::eUndefined) {
        key.z_format = Core::NativeTarget::DepthTarget::ZFormat::Invalid;
    }
    key.depth_clamp_enable = fixed.depth_clamp;
    key.depth_clip_enable = fixed.depth_clip;
    key.negative_one_to_one = fixed.negative_one_to_one;
    key.provoking_first = fixed.provoking_first;
    key.prim_type = fixed.primitive_type;
    key.polygon_mode = fixed.polygon_mode;
    key.logic_op = fixed.logic_op;
    key.logic_op_enable = fixed.logic_op_enabled;
    key.depth_samples = db_enabled && (depth_desc.z != Core::NativeTarget::DepthTarget::ZFormat::Invalid ||
                                       depth_desc.stencil != Core::NativeTarget::DepthTarget::StencilFormat::Invalid) ? depth_desc.samples : 1;
    key.num_samples = key.depth_samples;
    key.alpha_not_exported = fixed.alpha_not_exported;
    const auto views = TargetViews(ctx);
    std::array<Core::NativeTarget::ColorTarget, 8> colors{};
    std::array<u32, Core::NativeTarget::RawTargetWords::ColorWords> words;
    for (u32 cb = 0; cb < 8 && fixed.color_enabled; ++cb) {
        if (!ColorOf(views[cb], colors[cb])) { // D3 (note 77): from the engine's view
            continue;
        }
        c_targets_seen.fetch_add(1, std::memory_order_relaxed);
        if (TargetCheckOn()) {
            c_target_checks.fetch_add(1, std::memory_order_relaxed);
            const auto& e = colors[cb];
            const auto w = ColorWords(views[cb], words) ? Core::NativeTarget::ColorFromWords(words.data()) : Core::NativeTarget::ColorTarget{};
            if (static_cast<bool>(w) != static_cast<bool>(e) || w.GetDataFmt() != e.GetDataFmt() || w.GetNumberFmt() != e.GetNumberFmt() ||
                w.GetNumberConversion() != e.GetNumberConversion() || w.info.comp_swap != e.info.comp_swap || w.info.blend_bypass != e.info.blend_bypass ||
                w.NumSamples() != e.NumSamples()) {
                TargetCheckNote(fmt::format("color dxgi {}: words fmt {} num {} swap {} bypass {} samples {} valid {}, engine fmt {} num {} swap {} samples {}",
                                            Rd<u32>(views[cb], 0x40), w.info.format, w.info.number_type, static_cast<u32>(w.info.comp_swap), w.info.blend_bypass, w.NumSamples(),
                                            static_cast<bool>(w) ? 1 : 0, e.info.format, e.info.number_type, static_cast<u32>(e.info.comp_swap), e.NumSamples()));
            }
        }
        if (TargetCensusOn() && ColorWords(views[cb], words)) {
            const u64 resource = Rd<u64>(views[cb], 0x30);
            const auto c = Core::NativeTarget::ColorFromWords(words.data());
            TargetCensusNote(fmt::format("color dxgi {} dim {} tex_samples {} -> fmt {} num {} swap {} bypass {} frag_log2 {} samp_log2 {} | data {} numfmt {} conv {} valid {}",
                                         Rd<u32>(views[cb], 0x40), Rd<u32>(views[cb], 0x44), resource != 0 ? Rd<u32>(resource, 0x194) : 0, c.info.format, c.info.number_type,
                                         static_cast<u32>(c.info.comp_swap), c.info.blend_bypass, c.attrib.num_fragments_log2, c.attrib.num_samples_log2,
                                         static_cast<u32>(c.GetDataFmt()), static_cast<u32>(c.GetNumberFmt()), static_cast<u32>(c.GetNumberConversion()), c ? 1 : 0));
        }
        if (!colors[cb] || fixed.target_write_mask[cb] == 0) {
            continue;
        }
        auto& color_buffer = key.color_buffers[cb];
        color_buffer.data_format = colors[cb].GetDataFmt();
        color_buffer.num_format = colors[cb].GetNumberFmt();
        color_buffer.num_conversion = colors[cb].GetNumberConversion();
        if (env.has_pixel) {
            VkbVulkan::ShaderBoundary::SetExportFormat(color_buffer, env.pixel.fragment.color_export_format[cb]);
        } else {
            VkbVulkan::ShaderBoundary::SetNoExport(color_buffer);
        }
        color_buffer.swizzle = colors[cb].Swizzle();
        const auto& bc = fixed.blend[cb];
        color_buffer.blend_self_scale = bc.enable && !colors[cb].info.blend_bypass && (bc.color_op == vk::BlendOp::eMin || bc.color_op == vk::BlendOp::eMax) &&
                                        bc.src_color == vk::BlendFactor::eSrcColor && bc.dst_color == vk::BlendFactor::eDstColor;
    }
    u32 samples = key.num_samples;
    for (u32 cb = 0; cb < 8; ++cb) {
        if (colors[cb]) {
            samples = std::max(samples, colors[cb].NumSamples());
        }
    }
    // the pixel stage first, then the vertex stage, with one binding counter (the pipeline layout walks the stages in that order)
    VkbShader::Backend::Bindings binding{};
    v.has_ps = env.has_pixel && ps != 0;
    if (v.has_ps) {
        auto& rt = v.ps.runtime;
        rt.Initialize(HwStage::Fragment, SwStage::Fragment);
        rt.hw.fs.dual_source_blending = fixed.DualSourceBlending();
        for (u32 i = 0; i < VkbShader::MaxColorBuffers; ++i) {
            rt.hw.fs.color_buffers[i] = key.color_buffers[i];
        }
        rt.hw.fs.clip_distance_emulation =
            ((env.has_vertex && VkbVulkan::ShaderBoundary::GuestClipDistances(env.vertex)) || fixed.user_clip_plane_mask != 0) && profile.needs_clip_distance_emulation;
        VkbVulkan::ShaderBoundary::ApplyShaderEnv(rt, env, HwStage::Fragment, samples);
        if (!CompileStage(ctx, ps, 1, env.pixel.program.address, v.ps, binding, record, draw_row)) {
            c_failed.fetch_add(1, std::memory_order_relaxed);
            return;
        }
    } else {
        c_depth_only.fetch_add(1, std::memory_order_relaxed);
    }
    key.mrt_mask = v.has_ps ? v.ps.info->mrt_mask : 0u;
    key.num_color_attachments = std::bit_width(key.mrt_mask);
    {
        auto& rt = v.vs.runtime;
        rt.Initialize(HwStage::Vertex, SwStage::Vertex);
        rt.hw.vs.user_clip_plane_mask = fixed.user_clip_plane_mask;
        rt.hw.vs.emulate_depth_negative_one_to_one = !instance->IsDepthClipControlSupported() && fixed.negative_one_to_one;
        rt.hw.vs.clip_disable = fixed.clip_disabled;
        rt.sw.vs.tess_emulated_primitive =
            fixed.primitive_type == Core::NativePrimitive::Kind::RectList || fixed.primitive_type == Core::NativePrimitive::Kind::QuadList;
        VkbVulkan::ShaderBoundary::ApplyShaderEnv(rt, env, HwStage::Vertex, samples);
        if (indirect) {
            // V5a: the indirect draw's base vertex and instance come from its arguments (gl_BaseVertex / gl_BaseInstance where the console's user data had them)
            const u32 sgprs = IndirectSgprs(vs);
            rt.sw.vs.vertex_sgpr_offset = static_cast<u16>(sgprs & 0xffff);
            rt.sw.vs.instance_sgpr_offset = static_cast<u16>(sgprs >> 16);
            rt.sw.vs.is_indirect = true;
        }
        if (!CompileStage(ctx, vs, 0, env.vertex.program.address, v.vs, binding, record, draw_row)) {
            c_failed.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        if (draw_row) { // G1: the row base varying sits at location RowBaseLocation (29): no stage output may reach it (with the clip distance one ahead)
            for (u32 i = VkbShader::RowBaseLocation - 1; i < VkbShader::IR::NumParams; ++i) {
                if (v.vs.info->stores.GetAny(static_cast<VkbShader::IR::Attribute>(static_cast<u32>(VkbShader::IR::Attribute::Param0) + i))) {
                    c_failed.fetch_add(1, std::memory_order_relaxed);
                    return;
                }
            }
        }
    }
    // the vertex attributes: which element of the vertex buffer table each reads (the tagged walk of the fetch shader's table)
    if (v.vs.info->has_fetch_shader) {
        if (!VkbShader::Gcn::ParseFetchShader(*v.vs.info, v.fetch)) {
            c_fail[FailFetch].fetch_add(1, std::memory_order_relaxed);
            c_failed.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        v.has_fetch = true;
        Core::NativeDraw::UserLayout tagged;
        Nd::BuildUserLayout(ctx, 0, vs, 0x28, true, tagged);
        for (const auto& attribute : v.fetch.attributes) {
            Source s;
            const u32 pointer_lo = attribute.sgpr_base < 16 ? tagged.sgpr[attribute.sgpr_base] : 0;
            const u32 pointer_hi = attribute.sgpr_base + 1 < 16 ? tagged.sgpr[attribute.sgpr_base + 1] : 0;
            const u64 table = static_cast<u64>(pointer_hi) << 32 | pointer_lo;
            u32 kind = 0, slot = 0;
            if (table != 0 && Core::NativeDraw::UserLayout::TagOf(*reinterpret_cast<const u32*>(table + attribute.dword_offset * 4ull), kind, slot) && kind == 5) {
                s.cls = Source::Class::Slot;
                s.kind = 5;
                s.slot = static_cast<u16>(slot);
                c_attr_mapped.fetch_add(1, std::memory_order_relaxed);
            } else {
                c_attr_unmapped.fetch_add(1, std::memory_order_relaxed);
            }
            v.attributes.push_back(s);
        }
    }
    if (!instance->IsVertexInputDynamicState()) {
        c_fail[FailNoDynamicVertexInput].fetch_add(1, std::memory_order_relaxed);
        c_failed.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    // the second pass of the key: targets the pixel shader does not write are dropped; blend, write masks, samples
    u8 color_samples = 0;
    for (u32 cb = 0; cb < key.num_color_attachments && fixed.color_enabled; ++cb) {
        const u32 target_mask = fixed.target_write_mask[cb];
        if (!colors[cb] || target_mask == 0) {
            continue;
        }
        if ((key.mrt_mask & (1u << cb)) == 0) {
            std::memset(&key.color_buffers[cb], 0, sizeof(VkbShader::PsColorBuffer));
            continue;
        }
        if (fixed.blend[cb].enable && !colors[cb].info.blend_bypass) {
            key.blend[cb] = fixed.blend[cb];
        }
        key.write_masks[cb] = vk::ColorComponentFlags{key.color_buffers[cb].swizzle.ApplyMask(target_mask)};
        color_samples = static_cast<u8>(colors[cb].NumSamples());
        key.color_samples[cb] = color_samples;
        key.num_samples = std::max<u8>(key.num_samples, color_samples);
    }
    key.stage_hashes[static_cast<u32>(SwStage::Vertex)] = v.vs.info->pgm_hash;
    key.stage_hashes[static_cast<u32>(SwStage::Fragment)] = v.has_ps ? v.ps.info->pgm_hash : 0;
    // our pipeline
    std::array<const VkbShader::Info*, VkbVulkan::Vkb::MaxShaderStages> infos{};
    std::array<VkbShader::RuntimeInfo, VkbVulkan::Vkb::MaxShaderStages> runtimes{};
    std::array<vk::ShaderModule, VkbVulkan::Vkb::MaxShaderStages> modules{};
    infos[static_cast<u32>(SwStage::Vertex)] = v.vs.info.get();
    runtimes[static_cast<u32>(SwStage::Vertex)] = v.vs.runtime;
    modules[static_cast<u32>(SwStage::Vertex)] = v.vs.module;
    if (v.has_ps) {
        infos[static_cast<u32>(SwStage::Fragment)] = v.ps.info.get();
        runtimes[static_cast<u32>(SwStage::Fragment)] = v.ps.runtime;
        modules[static_cast<u32>(SwStage::Fragment)] = v.ps.module;
    }
    VkbVulkan::Vkb::GraphicsPipeline::SerializationSupport sdata{};
    for (u32 i = 0; i < key.num_color_attachments; ++i) {
        v.color_formats[i] = instance->GetSupportedFormat(VkbVulkan::Vkb::LiverpoolToVK::SurfaceFormat(key.color_buffers[i].data_format, key.color_buffers[i].num_format),
                                                          vk::FormatFeatureFlagBits2::eColorAttachment);
    }
    if (record) { // R2: every resource of both stages through the global set, or no record twin
        if (!v.attributes.empty()) {
            c_rec_refused_by[7].fetch_add(1, std::memory_order_relaxed);
        }
        if (!v.attributes.empty() || !RecordEligible(v.vs) || (v.has_ps && !RecordEligible(v.ps))) {
            c_rec_refused.fetch_add(1, std::memory_order_relaxed);
            c_failed.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        v.row_dwords = binding.indexed;
    }
    if (!record) { // (a record-mode twin has the same key: the check counts each key once)
        Core::Vkb::PipelineWarm::Check(key, static_cast<u32>(v.depth_format), {&v.vs.runtime_in, &v.vs.start_in},
                                       v.has_ps ? Core::Vkb::PipelineWarm::StageInputs{&v.ps.runtime_in, &v.ps.start_in} : Core::Vkb::PipelineWarm::StageInputs{}); // is this pipeline among the list's converted keys
    }
    const u64 make_t0 = Core::Vkb::ShaderStore::BuildStatsOn() ? NowNs() : 0; // TLG_SHADER_BUILD_STATS: the driver's make
    v.pipeline = std::make_unique<VkbVulkan::Vkb::GraphicsPipeline>(*instance, Core::Vkb::Device::Scheduler(), Core::Vkb::Device::DescHeap(), draw_row ? row_profile : record ? record_profile : profile, key, vk::PipelineCache{Core::Vkb::PipelineWarm::Cache()},
                                                             std::span<const VkbShader::Info*, VkbVulkan::Vkb::MaxShaderStages>{infos},
                                                             std::span<const VkbShader::RuntimeInfo, VkbVulkan::Vkb::MaxShaderStages>{runtimes}, v.has_fetch ? &v.fetch : nullptr,
                                                             std::span<const vk::ShaderModule>{modules}, sdata, false, v.depth_format,
                                                             record ? Core::Vkb::Indexed::Layout() : vk::DescriptorSetLayout{});
    if (make_t0 != 0) {
        Core::Vkb::ShaderStore::NotePipeline(record, static_cast<u32>((NowNs() - make_t0) / 1000));
    }
    if (!v.pipeline->Handle()) {
        c_fail[FailPipeline].fetch_add(1, std::memory_order_relaxed);
        c_failed.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    v.ok = true;
    if (Core::LightingOwn::GraphOn() && v.vs.info) {
        // The same strip vertex program has different bindings when paired
        // with pixel program 85df4ad2. Select the complete S11 pair.
        const auto vs=static_cast<u32>(v.vs.info->pgm_hash);
        const auto ps=v.has_ps && v.ps.info ? static_cast<u32>(v.ps.info->pgm_hash) : 0;
        if (v.has_ps==bool(ps))
            Core::LightingOwn::MaskPairSeen(vs,ps,v.vs.spirv,v.ps.spirv);
    }
    if (!record && Core::SceneCapture::On()) [[unlikely]] {
        NoteProgram(v, indirect);
    }
    if (!record && Core::GeometryOwn::On()) [[unlikely]] {
        KeepForGeometry(v, indirect);
    }
    c_compiled.fetch_add(1, std::memory_order_relaxed);
    if (record) {
        c_rec_compiled.fetch_add(1, std::memory_order_relaxed);
        if (Core::SceneCapture::IndexedTap::Path()) [[unlikely]] Core::SceneCapture::IndexedTap::Describe(v);
    }
    Core::Vkb::FrameNote(fmt::format("new graphics variant: vs {:#x} ps {:#x} colors {} depth {}", v.vs.info ? v.vs.info->pgm_hash : 0ull,
                                     v.has_ps && v.ps.info ? v.ps.info->pgm_hash : 0ull, key.num_color_attachments, v.depth_format != vk::Format::eUndefined ? 1 : 0)); // note 44
    c_compile_ns.fetch_add(NowNs() - t0, std::memory_order_relaxed);
}

/// The engine object in slot `slot` of graphics stage `stage`'s table of `kind` (1 resource, 2 sampler, 3 constant buffer)
u64 SlotObject(u64 ctx, u32 stage, u32 kind, u32 slot) {
    u64 table = 0, limit = 0;
    switch (kind) {
    case 1: table = 0x580 + stage * 0x400, limit = 128; break;
    case 2: table = 0x1d80 + stage * 0x80, limit = 16; break;
    case 3: table = 0x280 + stage * 0x80, limit = 16; break;
    default: return 0;
    }
    if (slot >= limit) {
        return 0;
    }
    const u64 object = Rd<u64>(ctx, table + slot * 8);
    return object != 0 && IsHeapPointer(object) && (object & 7) == 0 ? object : 0;
}

/// What one stage binds: descriptor writes (in the pipeline layout's order) are appended; buffer offsets go into the push data
struct Bound {
    boost::container::small_vector<vk::DescriptorBufferInfo, 32> buffers;
    boost::container::small_vector<vk::DescriptorImageInfo, 32> images;
    boost::container::small_vector<vk::DescriptorImageInfo, 16> samplers;
    boost::container::small_vector<u8, 32> stageable; ///< V4h: per buffer, read only in place
    boost::container::small_vector<std::pair<u64, u64>, 32> guest; ///< note 41, debug dumps: per buffer, the guest range it stands for (0: none)
};

/// A4 (note 48): a draw's record for the recording thread, taken from the job pool and filled in place by Record (before: locals moved into a lambda, the lambda
/// moved into a heap job, and a copy of the whole fixed state in it)
using Ranges = boost::container::small_vector<std::pair<u32, u32>, 6>;
/// R2b (note 64): a buffer the capture leaves to the recording thread: the engine object's fields copied at the draw (the object is never read again: it may be gone
/// when the job runs), or (object 0) a range by address in `offset`. Frame ring windows are never late (they are arithmetic on the capture's placement).
struct LateBuffer {
    enum What : u8 { Stage, Vertex, Index, Args };
    u64 object{}, id{}, memory{}, bytes{}, offset{}, size{};
    u16 slot{};      ///< Stage: index into Bound::buffers; Vertex: the binding
    u8 push_index{}; ///< Stage: its push data buffer offset
    What what{};
    bool written{};
};
using LateList = boost::container::small_vector<LateBuffer, 16>;
/// R2b part 2b (note 74, TLG_VKB_LATE_IMAGES=1, off by default): the capture keeps only the engine view ids of the draw's shader images and targets; our views,
/// attachments and the pass size are found by the resolver (stream order: deletions reach our tables in order, R2a; images keep one layout, part 2a)
struct LateImage {
    u64 view_id{};
    vk::ImageViewType type{};
    u16 slot{}; ///< index into Bound::images
    bool written{};
};
struct LateTarget {
    u64 view_id{};
    vk::Format format{};
    u8 cb{}; ///< colour target; 0xff: the depth target
};
using LateImages = boost::container::small_vector<LateImage, 16>;
using LateTargets = boost::container::small_vector<LateTarget, 9>;
bool ResolveOnRecorder();
bool LateImagesOn();
/// COORD-1212-bazzite C5g: the logical recording workload of a draw's pass: depth only (shadow maps, depth pre-passes) = shadow; depth and three or more colour
/// targets (the G-buffer's) = G-buffer; anything else = other
u8 PassKindOf(const Stream::Pass& pass) {
    if (pass.color_count == 0 && pass.depth) {
        return 0;
    }
    if (pass.color_count >= 3 && pass.depth) {
        return 1;
    }
    return 3;
}
struct DrawJob final : Stream::Job {
    LateList late; ///< R2b: resolved first in Run, on the recording thread (R4a: in Prepare, on the resolver)
    LateImages late_images;   ///< R2b part 2b
    LateTargets late_targets; ///< R2b part 2b
    bool want_stencil{};      ///< R2b part 2b: the variant has a stencil format (the depth attachment's stencil is used)
    bool AnyLate() const {
        return !late.empty() || !late_images.empty() || !late_targets.empty();
    }
    bool ResolveLate();
    bool prepared{}, prepared_ok{};
    void Prepare() override {
        prepared = true;
        prepared_ok = !AnyLate() || ResolveLate();
    }
    std::vector<std::pair<u64, std::string>> dump_views;
    bool dump_buffers{};
    std::string dump_prefix; ///< note 90: debugger mode's slow-pass dump goes to vkb_image_dump/<prefix>
    u64 debug_id{};          ///< note 91: debugger mode: the draw's id (per-draw GPU time, capture row); 0 otherwise
    u64 vs_hash{};
    bool capture{};          ///< note 91: the draw belongs to the frame capture
    bool jittered{};         ///< F1c: the scene geometry's sub-pixel offset applies (viewport)
    std::array<float, 2> jitter{};
    boost::container::small_vector<Stream::Use, 64> uses;
    boost::container::small_vector<Stream::Use, 9> attachment_uses;
    Stream::Pass pass{};
    Bound b;
    Ranges ranges;
    boost::container::small_vector<vk::DescriptorType, 32> image_types;
    vk::Format depth_format{};   ///< G2 verify: the pipeline's depth format
    vk::Pipeline pipeline_row{}; ///< G1: the draw-row twin's pipeline
    vk::Pipeline pipeline{};
    vk::PipelineLayout layout{};
    bool push_descriptors{};
    vk::DescriptorSetLayout set_layout{};
    VkbShader::PushData push{};
    const VkbVulkan::FixedState* fixed_state{};
    std::array<vk::ColorComponentFlags, VkbAmdGpu::NUM_COLOR_BUFFERS> masks{};
    boost::container::small_vector<vk::VertexInputBindingDescription2EXT, 16> input_bindings;
    boost::container::small_vector<vk::VertexInputAttributeDescription2EXT, 16> input_attributes;
    boost::container::small_vector<vk::Buffer, 16> vertex_buffers;
    boost::container::small_vector<vk::DeviceSize, 16> vertex_offsets;
    boost::container::small_vector<u64, 16> vertex_sizes;
    vk::Buffer index_buffer{};
    u64 index_offset{};
    vk::IndexType index_type{vk::IndexType::eUint16};
    u64 index_size{};
    vk::Buffer args_buffer{};
    u64 args_offset{};
    u32 kind{};
    u64 a1{}, a2{}, a3{};
    u32 first_vertex{}; ///< issue 36: what Vulkan adds to the vertex index (VulkanFirstVertex)
    u32 instances{};
    u64 ps_hash{};
    u32 color_format0{};
    bool record{};    ///< R3: a record-mode draw: its resources are in its row (push row base), the global set is bound
    bool hdr_out{};   ///< the engine's HDR output pass with an upscale session: `image_map` holds its images (Aa::RunUpscaleHdr)
    std::vector<std::pair<u32, VkImage>> image_map; ///< index into b.images -> the image it views (the HDR output pass only; empty otherwise)
    void Run(vk::CommandBuffer cmd) override;
    bool Publish(Stream::UseSink& sink) const override;
    u8 PassKind() const override {
        return PassKindOf(pass);
    }
    u16 PassShape() const override {
        return static_cast<u16>(pass.color_count << 1 | (pass.depth ? 1 : 0));
    }
    static void* operator new(size_t) {
        return Stream::JobBlocks<sizeof(DrawJob)>::Get();
    }
    static void operator delete(void* p) {
        Stream::JobBlocks<sizeof(DrawJob)>::Put(p);
    }
    u64 view_epoch{~0ull}; ///< C8b: ViewEpoch() when the targets were looked up (the target memo's epoch; ~0: the memo was off)
    u64 ring_generation{}; ///< C8b: HostRingGeneration() after its owned constants were copied (0: none)
};

/// C8b (native plan/c8/c8b-vkb-typed-entry.md): the draw's state, decoded from the device context (a captured draw) or from a DrawDesc (a native one), before
/// anything is resolved. Submit reads only this; the context pointer is kept for the debug tools and the context-only paths (record-mode rows, flat user data,
/// the AA jitter's reads), which a native draw never takes.
struct StageObjects {
    boost::container::small_vector<u64, 16> buffers, images, samplers; ///< per Source of the stage: the engine object in its slot (0: none, not a slot)
    boost::container::small_vector<std::span<const u8>, 16> owned;     ///< per buffer Source: owned constant bytes (empty: none; always empty when captured)
    boost::container::small_vector<u64, 16> owned_hash;                ///< r3g7: per buffer Source: a shared block's precomputed hash (0: hash at the bind)
    void Clear() {
        buffers.clear(), images.clear(), samplers.clear(), owned.clear(), owned_hash.clear();
    }
};
struct Decoded {
    u64 ctx{}; ///< the device context of a captured draw; 0: a native draw
    u32 kind{};
    u64 a1{}, a2{}, a3{};
    u32 instances{1};
    u64 vs{}, ps{};
    u32 rtv_count{};
    std::array<u64, 8> rtv{}; ///< TargetViews' array (slot 7: the target-7 object)
    u64 rtv0{};               ///< the render target word of slot 0 as the context holds it (also when the count is 0: the batch join and the draw table use it)
    u64 dsv{}, rtv_hash{};
    u32 engine_cbs{};         ///< native only: constant buffers bound from the engine's renamed memory (L2)
    u64 index_view{};
    u32 index_format{}, index_type{}; ///< ctx + 0x60 / + 0x64 (kinds 0 and 2)
    bool stages{};                    ///< the stage objects below were decoded (not for a record-mode variant, which reads its rows from the context)
    StageObjects stage[2];            ///< 0 vertex, 1 pixel
    boost::container::small_vector<std::pair<bool, Core::NativeDraw::VertexElement>, 8> vertex; ///< per fetch attribute: found, the element
    boost::container::small_vector<std::pair<u32, u64>, 16> srv; ///< native only: the pixel stage's shader resource slots named (slot, object), for the AA jitter
    const DrawDesc* native{};                                  ///< native only: the description
    /// The scalar fields to their defaults; the vectors emptied (their capacity kept)
    void Reset() {
        ctx = 0, kind = 0, a1 = a2 = a3 = 0, instances = 1, vs = ps = 0, rtv_count = 0, rtv = {}, rtv0 = 0, dsv = rtv_hash = 0, engine_cbs = 0, index_view = 0;
        index_format = index_type = 0;
        stages = false;
        stage[0].Clear(), stage[1].Clear();
        vertex.clear(), srv.clear();
        native = nullptr;
    }
};
thread_local Decoded t_decoded; ///< (capacity reused; one draw at a time per thread)
thread_local Core::C8::PassRecord* t_reference_sink = nullptr; ///< C8c verify: the captured draws' records go here (SetReferenceSink)
std::atomic<u64> c_native_stageable{0};
std::atomic<u64> c_native_draws{0}, c_native_engine_constants{0}, c_native_owned_bytes{0}, c_native_submit_failed{0},
    c_native_reference_records{0};
std::array<std::atomic<u64>, static_cast<size_t>(NativeWhy::Count)> c_native_refused{};
constexpr std::array<const char*, static_cast<size_t>(NativeWhy::Count)> NativeWhyNames{
    "not_ready", "kind", "no_fixed", "variant_missing", "flat_stage", "record_stage", "attributes", "slot_missing", "unsupported", "hand_over", "object_stale", "fetch_missing",
    "flat_slot_missing", "flat_input"};
Stream::Slice RowSlice(u64 size);
/// C8d (P-A5): `site` 0 a lean row (FastRowT<true>), 1 a plain-path binding (BindStage); the written / reused counters are split by it
Stream::Slice OwnedSlice(std::span<const u8> bytes, u32 site, u64 known_hash = 0);
bool NativeOwnedOnceOn();
render::Tally c_owned_copied{0}, c_owned_bytes_copied{0}; ///< W2: owned blocks the plain path copied per draw (no dedupe), and their bytes
bool BuildFlatFromDesc(const DrawDesc& in, const Stage& st, Core::NativeDraw::UserLayout& out);
bool NativeRow(const Decoded& d, const Stage& st, u32* row, boost::container::small_vector<Stream::Use, 64>& uses, u64 serial);
/// C8d (P-A5): a serial no batch has (FastRow pushes every hazard under it): the row of a native draw that opens a batch through Submit (per thread, as the tables)
inline u64 NativeRowSerial() {
    thread_local u64 serial = 1ull << 63;
    return ++serial;
}
/// C8c: why Submit (or a BindStage it called) dropped a draw: written at each failing exit (failure paths only), read by DrawNative for native.submit_failed_by.
/// Every exit keeps its own skip counter as before.
enum class SubmitWhy : u8 {
    None, SkipPs, LateDepth, LateNoAttachment, Target, Depth, NoAttachment, RecordRow, BindUav, BindFlatNative, BindSpecial, BindProgramConstant, BindCbMissing,
    BindCbWindow, BindBufferView, BindImageLate, BindImage, BindSampler, Vertex, IndexAlign, Index, Indirect,
    Injected, ///< C8 rev. 3: the TLG_C8_INJECT_DROP test hook (DrawNativeEx; nothing was resolved or enqueued)
    Count
};
constexpr const char* SubmitWhyNames[] = {"none", "skip_ps", "late_depth", "late_no_attachment", "target", "depth", "no_attachment", "record_row", "bind_uav",
                                          "bind_flat_native", "bind_special", "bind_program_constant", "bind_cb_missing", "bind_cb_window", "bind_buffer_view",
                                          "bind_image_late", "bind_image", "bind_sampler", "vertex", "index_align", "index", "indirect", "injected"};
static_assert(std::size(SubmitWhyNames) == static_cast<size_t>(SubmitWhy::Count));
thread_local SubmitWhy t_submit_why = SubmitWhy::None;
/// C8d stage 0 census (SetCensusTag): per tag, the captured draws and the variants they use (graphics report native.census)
enum class CensusKey : u8 { Draws, Indexed, Auto, Indirect, Lean, NotCompiled, FlatStage, Attributes, AttributesNoLayout, NoPs, RecordStage, LayoutNoFetch, Count };
constexpr const char* CensusNames[] = {"draws", "indexed", "auto", "indirect", "lean", "not_compiled", "flat_stage", "attributes", "attributes_no_layout", "no_ps",
                                       "record_stage", "layout_no_fetch"};
static_assert(std::size(CensusNames) == static_cast<size_t>(CensusKey::Count));
thread_local u32 t_census_tag = 0;
std::array<std::array<std::atomic<u64>, static_cast<size_t>(CensusKey::Count)>, 16> c_census{};
std::array<std::unordered_set<u64>, 16> census_variants; ///< distinct variant keys per tag (graphics mutex; bounded at 65,536 each)
void CensusCount(CensusKey key) {
    c_census[t_census_tag & 15][static_cast<size_t>(key)].fetch_add(1, std::memory_order_relaxed);
}
bool SubmitFail(SubmitWhy why) {
    t_submit_why = why;
    return false;
}

/// Binds one stage (stream recording held, outside a pass: images may be moved to the general layout). False: the draw cannot run (counted).
/// R5 TLG_VKB_DRAW_DUMP: one line into log/vkb_draw_dump.txt (its own file: the game log drops lines when it is busy)
std::mutex g_live_dump_mutex;
std::string g_live_dump_label; ///< debug: the label of the armed live image dump (TLG_VKB_DRAW_CENSUS_TRIGGER "... ps=<hash>")
std::atomic<u64> g_live_dump_ps{0};
std::atomic<u64> g_live_dump_vs{0}; ///< debug: "<label> vs=<hash>": the first draw of that vertex shader is dumped (as ps= does)
void DrawDumpLine(const std::string& line) {
    static std::mutex m;
    std::scoped_lock lock{m};
    if (FILE* f = std::fopen((Common::FS::GetUserPath(Common::FS::PathType::LogDir) / "vkb_draw_dump.txt").string().c_str(), "a")) {
        std::fprintf(f, "%s\n", line.c_str());
        std::fclose(f);
    }
}

std::atomic<u64> c_cb_at_draw{0};
std::atomic<u64> c_dc_flat_n{0}, c_dc_flat_same{0}, c_dc_flat_dwords{0}; ///< X0 census
thread_local bool t_depth_pass = false;
bool DepthCensusOn();
thread_local u64 t_dc_copies = 0; ///< note 109 census: constant buffer copies at the draw on this thread
/// O1 census (debug, TLG_VKB_CB_CENSUS=1): a constant buffer copied at the draw (R7) whose bytes equal what was copied for the same address earlier in the same
/// graphics submission (a copy a once-per-Map scheme would save)
bool CbCensusOn() { static const bool on = [] { const char* e = std::getenv("TLG_VKB_CB_CENSUS"); return e != nullptr && e[0] == '1'; }(); return on; }
std::atomic<u64> c_cbc_copies{0}, c_cbc_bytes{0}, c_cbc_same{0}, c_cbc_same_bytes{0}, c_cbc_same_address_changed{0};
thread_local std::unordered_map<u64, u64> t_cbc_seen; ///< address | size << 48 -> hash of the bytes copied last
thread_local u64 t_cbc_epoch = 0;

/// note 41: descriptor sets for the pipelines whose bindings exceed the push descriptor limit (32 on this GPU; the boy's G-buffer pipeline has 35). Pools are reused once
/// the stream's timeline passes the last submission that used them. Recording thread only.
std::atomic<u64> c_big_sets{0}, c_big_pools{0};
/// COORD-1212-bazzite C6a (lifetime): a pool is reset only once every recording that took a set from it is done. A recording thread does not record in value
/// order (a held lane interleaves segments whose values come at their releases, in any order; a pool thread takes tasks by pass kind), so the value of the
/// recording that filled the pool does not cover the sets taken before it: each pool keeps the value or ticket of every recording it served.
vk::DescriptorSet BigDescriptorSet(vk::DescriptorSetLayout set_layout) {
    struct Pool {
        vk::DescriptorPool pool;
        std::vector<u64> users; ///< values or tickets (C3: a ticket until its release) of the recordings that took sets from it
    };
    thread_local std::deque<Pool> used; // R4a: per recording thread
    thread_local vk::DescriptorPool current{};
    thread_local std::vector<u64> current_users;
    const auto device = instance->GetDevice();
    const auto done = [](const Pool& p) {
        const u64 completed = Stream::CompletedValue();
        return std::all_of(p.users.begin(), p.users.end(), [&](u64 v) { const u64 real = Stream::ResolveValue(v); return real != ~0ull && completed >= real; });
    };
    const auto fresh = [&]() -> vk::DescriptorPool {
        for (auto it = used.begin(); it != used.end() && it - used.begin() < 4; ++it) { // (the oldest few: a pool of a held segment may wait on its release)
            if (done(*it)) {
                const vk::DescriptorPool pool = it->pool;
                used.erase(it);
                (void)device.resetDescriptorPool(pool);
                return pool;
            }
        }
        static constexpr std::array<vk::DescriptorPoolSize, 5> sizes{{{vk::DescriptorType::eStorageBuffer, 8192}, {vk::DescriptorType::eSampledImage, 8192},
                                                                       {vk::DescriptorType::eStorageImage, 2048}, {vk::DescriptorType::eSampler, 2048},
                                                                       {vk::DescriptorType::eUniformBuffer, 1024}}};
        const auto [result, pool] = device.createDescriptorPool({.maxSets = 256, .poolSizeCount = static_cast<u32>(sizes.size()), .pPoolSizes = sizes.data()});
        c_big_pools.fetch_add(1, std::memory_order_relaxed);
        return result == vk::Result::eSuccess ? pool : vk::DescriptorPool{};
    };
    for (int attempt = 0; attempt < 2; ++attempt) {
        if (!current) {
            current = fresh();
            if (!current) {
                return {};
            }
        }
        vk::DescriptorSet set{};
        const vk::DescriptorSetAllocateInfo info{.descriptorPool = current, .descriptorSetCount = 1, .pSetLayouts = &set_layout};
        if (device.allocateDescriptorSets(&info, &set) == vk::Result::eSuccess) {
            c_big_sets.fetch_add(1, std::memory_order_relaxed);
            if (const u64 user = Stream::RecordingValueOrTicket(); std::find(current_users.begin(), current_users.end(), user) == current_users.end()) {
                current_users.push_back(user);
            }
            return set;
        }
        used.push_back({current, std::move(current_users)}); // full: reset once all its users are done
        current_users.clear();
        current = fresh();
    }
    return {};
}
std::atomic<u64> c_state_sent{0}, c_state_skipped{0}, c_state_pipelines{0}, c_state_vertex_inputs{0}; ///< note 60: the redundant-state filter
/// note 52 census (TLG_VKB_STAGE_CENSUS=1): does a stage resolve to exactly what it resolved at the previous draw (same shader, same buffer windows, views, samplers)?
bool StageCensusOn() { static const bool on = [] { const char* e = std::getenv("TLG_VKB_STAGE_CENSUS"); return e != nullptr && e[0] == '1'; }(); return on; }
std::atomic<u64> c_stage_same[2]{}, c_stage_changed[2]{}, c_stage_buffers_same[2]{}, c_stage_images_same[2]{}, c_stage_samplers_same[2]{};
thread_local u64 t_stage_hash[3]{}, t_stage_prev[2][3]{};
inline void StageMix(u32 part, u64 v) {
    t_stage_hash[part] = (t_stage_hash[part] ^ v) * 0x100000001b3ull;
}
/// Issue 42: a shader's constant S# with a draw's bias / anisotropy (`look` not plain): made once per description and look, kept for the session as the
/// slot samplers (Core::Vkb::SamplerFor); the plain one stays the stage's own. `look` is already the sampler's own (Aa::ForSampler: no bias on a depth read).
/// A per-thread memo keyed by the constant's session-unique number answers the repeat draws; the shared table (one mutex) only a thread's first use.
std::mutex constant_look_mutex;
std::unordered_map<std::string, std::unique_ptr<VideoCore::Vkb::Sampler>> constant_look_samplers; ///< key: the description's bytes, bias, anisotropy, depth
thread_local std::unordered_map<u64, vk::Sampler> t_constant_look; ///< key: constant number, bias, forced level, depth; samplers are never destroyed, numbers never reused
vk::Sampler ConstantSamplerFor(const Stage& st, u32 i, bool is_depth, Core::Vkb::Aa::SamplerLook look) {
    const Core::NativeDesc::SamplerDesc& desc = st.constant_descs[i];
    const u32 aniso = VideoCore::Vkb::ForcedAnisotropy(desc, look.aniso, is_depth); // the one rule (Core::NativeDesc::ForcedAnisotropy)
    if (look.bias_q == 0 && aniso == 0) {
        return st.constant_samplers[i]->Handle();
    }
    const u64 memo_key = static_cast<u64>(st.constant_ids[i]) << 32 | static_cast<u64>(static_cast<u16>(look.bias_q)) << 16 | static_cast<u64>(aniso & 0x7fffu) << 1 |
                         (is_depth ? 1u : 0u);
    if (const auto it = t_constant_look.find(memo_key); it != t_constant_look.end()) {
        return it->second;
    }
    static_assert(sizeof(Core::NativeDesc::SamplerDesc) == 16 * sizeof(u32), "its bytes are the key below: no padding bytes (native_desc.h)");
    std::string key(reinterpret_cast<const char*>(&desc), sizeof(desc));
    const std::array<s32, 3> extra{look.bias_q, static_cast<s32>(aniso), is_depth ? 1 : 0};
    key.append(reinterpret_cast<const char*>(extra.data()), sizeof(extra));
    vk::Sampler handle;
    {
        std::scoped_lock lock{constant_look_mutex};
        auto& made = constant_look_samplers[key];
        if (!made) {
            made = std::make_unique<VideoCore::Vkb::Sampler>(*instance, desc, VkbAmdGpu::BorderColorBuffer{}, is_depth, static_cast<float>(look.bias_q) * 0.25f, aniso);
        }
        handle = made->Handle();
    }
    t_constant_look.emplace(memo_key, handle);
    return handle;
}

/// Set by Record around the HDR output pass's BindStage calls: each image bound goes into the job's map (index into Bound::images, its image)
thread_local std::vector<std::pair<u32, VkImage>>* t_image_map = nullptr;
bool BindStage(const Decoded& d, Stage& st, vk::CommandBuffer cmd, VkbShader::PushData& push, u32& buffer_index, Bound& b, Ranges& ranges,
               boost::container::small_vector<Stream::Use, 64>& uses, LateList* late_list, LateImages* late_images = nullptr, Core::Vkb::Aa::SamplerLook look = {}) {
    const ReadSite read_site{RS::Bind}; // r3g5 H1
    const UnitTimer bind_timer{BP::DrawBind}; // r3g7
    const Core::Vkb::ReaderTagScope reader_tag{st.info ? (st.info->pgm_hash & ~(1ull << 63)) | u64{st.index & 1} << 63 : 0, st.shader}; // r3g6/r3g7 atlas reader census
    const StageObjects& so = d.stage[st.index & 1]; // C8b: the slot objects, decoded before (SlotObject at the capture, or the DrawDesc's slots)
    if (StageCensusOn()) {
        for (u32 k = 0; k < 3; ++k) {
            t_stage_hash[k] = 0xcbf29ce484222325ull ^ reinterpret_cast<u64>(st.info.get());
        }
    }
    const u64 alignment = instance->StorageMinAlignment();
    const auto& info = *st.info;
    const u32 first_buffer = static_cast<u32>(b.buffers.size());
    // R5 TLG_VKB_DRAW_DUMP=<pixel or vertex shader hash, hex>: its 100th, 400th and 1,000th bind write what it samples to log/vkb_draw_dump.txt
    static const u64 dump_hash = [] { const char* e = std::getenv("TLG_VKB_DRAW_DUMP"); return e != nullptr ? std::strtoull(e, nullptr, 16) : 0ull; }();
    static std::atomic<u32> dump_uses{0};
    const bool dumping = dump_hash != 0 && st.info != nullptr && (st.info->pgm_hash == dump_hash || (st.info->pgm_hash & 0xffffffffull) == dump_hash) &&
                         [] {
                             static const u32 every = [] { const char* e = std::getenv("TLG_VKB_DRAW_DUMP_EVERY"); return e != nullptr ? static_cast<u32>(std::strtoul(e, nullptr, 10)) : 0u; }();
                             const u32 n = dump_uses.fetch_add(1, std::memory_order_relaxed);
                             return n == 100 || n == 400 || n == 1000 || (every != 0 && n % every == 0);
                         }();
    std::string dump_text;
    LateList* const late = dumping ? nullptr : late_list; // R2b: a dumped draw resolves here (its text needs the windows)
    LateImages* const late_img = dumping ? nullptr : late_images; // R2b part 2b
    for (u32 i = 0; i < st.buffers.size(); ++i) {
        const Source& src = st.buffers[i];
        const auto& desc = info.buffers[i];
        // R7 (note 56): a constant buffer the engine renamed outside the frame ring gets its bytes copied now, at the draw (a D3D11 driver's per-draw version)
        const auto copy_at_draw = [&](u64 address, u64 size) {
            Core::TestDelay::TwinRead(0, address, size); // stage 2 census: R7 copy at the draw
            const Stream::Slice slice = Stream::HostRing(size, alignment);
            std::memcpy(slice.data, reinterpret_cast<const void*>(address), size);
            push.buf_offsets[buffer_index] = 0;
            b.buffers.push_back({slice.buffer, slice.offset, size});
            b.guest.resize(b.buffers.size());
            b.guest.back() = {address, size};
            b.stageable.resize(b.buffers.size());
            b.stageable.back() = 0;
            ++t_dc_copies;
            if (CbCensusOn()) {
                if (const u64 epoch = Core::Vkb::GraphicsSubmits(); epoch != t_cbc_epoch) {
                    t_cbc_epoch = epoch, t_cbc_seen.clear();
                }
                u64 h = 0xcbf29ce484222325ull;
                for (u64 k = 0; k + 8 <= size; k += 8) {
                    h = (h ^ Rd<u64>(address, k)) * 0x100000001b3ull;
                }
                c_cbc_copies.fetch_add(1, std::memory_order_relaxed), c_cbc_bytes.fetch_add(size, std::memory_order_relaxed);
                const auto [it, fresh] = t_cbc_seen.try_emplace(address | size << 48, h);
                if (!fresh) {
                    if (it->second == h) {
                        c_cbc_same.fetch_add(1, std::memory_order_relaxed), c_cbc_same_bytes.fetch_add(size, std::memory_order_relaxed);
                    } else {
                        c_cbc_same_address_changed.fetch_add(1, std::memory_order_relaxed), it->second = h;
                    }
                }
            }
            if (StageCensusOn()) {
                StageMix(0, address), StageMix(0, size);
            }
            return true;
        };
        const auto bind_window = [&](u64 address, u64 size, const Core::Vkb::BufferWindow& w) {
            if (dumping) { // note 41
                dump_text += fmt::format("\n  buffer {} class {} kind {} slot {} type {}{}: guest {:#x} {} B, ours offset {} {}", i, static_cast<u32>(src.cls), src.kind, src.slot,
                                         static_cast<u32>(desc.buffer_type), desc.is_written ? " written" : "", address, size, w.offset, w.device ? "device" : "host");
                if (src.kind == 3 && size <= 1024) { // its bytes now (floats)
                    dump_text += "\n   ";
                    for (u64 k = 0; k + 4 <= size; k += 4) {
                        dump_text += fmt::format(" {:.4g}", *reinterpret_cast<const float*>(address + k));
                    }
                }
            }
            // note 41 (test, TLG_VKB_CB_AT_DRAW=1): a constant buffer read in place gets its bytes now, at the engine's draw call (D3D's meaning); the game writes some
            // of them (the scene slot matrices) straight into ring memory it reuses, so a copy made later, at the submission, can hold another draw's data
            static const bool cb_at_draw = [] { const char* e = std::getenv("TLG_VKB_CB_AT_DRAW"); return e != nullptr && e[0] == '1'; }();
            if (cb_at_draw && src.cls == Source::Class::Slot && src.kind == 3 && !w.device && !desc.is_written && size <= 65536) {
                const Stream::Slice slice = Stream::HostRing(size, alignment);
                std::memcpy(slice.data, reinterpret_cast<const void*>(address), size);
                push.buf_offsets[buffer_index] = 0;
                b.buffers.push_back({slice.buffer, slice.offset, size});
                b.guest.resize(b.buffers.size());
                b.guest.back() = {address, size};
                b.stageable.resize(b.buffers.size());
                b.stageable.back() = 0;
                c_cb_at_draw.fetch_add(1, std::memory_order_relaxed);
                return true;
            }
            (void)copy_at_draw;
            if (StageCensusOn()) {
                StageMix(0, address), StageMix(0, size), StageMix(0, reinterpret_cast<u64>(static_cast<VkBuffer>(w.buffer))), StageMix(0, w.offset);
            }
            const u64 aligned = w.offset & ~(alignment - 1);
            push.buf_offsets[buffer_index] = static_cast<u8>(w.offset - aligned);
            b.buffers.push_back({w.buffer, aligned, size + (w.offset - aligned)});
            b.guest.resize(b.buffers.size());
            b.guest.back() = {address, size};
            b.stageable.resize(b.buffers.size());
            b.stageable.back() = !w.device && !desc.is_written ? 1 : 0;
            if (b.stageable.back() != 0 && d.ctx == 0) {
                c_native_stageable.fetch_add(1, std::memory_order_relaxed); // L4: a native draw's binding staged from guest memory at recording time
            }
            uses.push_back(Stream::BufferUse(w.buffer, w.offset, size, desc.is_written));
            if (desc.is_written) {
                Core::Vkb::NoteDrawWrites(address, size);
            }
            Core::Vkb::NoteBind(1, w, size, desc.is_written);
            return true;
        };
        // R2b (note 64): the window found later, by the recording thread; a placeholder binding now (filled in DrawJob::ResolveLate)
        const auto defer = [&](u64 object, u64 id, u64 memory, u64 bytes, u64 offset, u64 size) {
            late->push_back({.object = object, .id = id, .memory = memory, .bytes = bytes, .offset = offset, .size = size, .slot = static_cast<u16>(b.buffers.size()),
                             .push_index = static_cast<u8>(buffer_index), .what = LateBuffer::Stage, .written = desc.is_written});
            push.buf_offsets[buffer_index] = 0;
            b.buffers.push_back({});
            b.guest.resize(b.buffers.size());
            b.guest.back() = {object != 0 ? memory + offset : offset, size};
            b.stageable.resize(b.buffers.size());
            b.stageable.back() = 0;
            return true;
        };
        const auto bind_range = [&](u64 address, u64 size) {
            if (late != nullptr) {
                return defer(0, 0, 0, 0, address, size);
            }
            Core::Vkb::BufferWindow w;
            return Core::Vkb::FindBuffer(address, size, w) && bind_window(address, size, w);
        };
        bool ok = false;
        if (const std::span<const u8> owned = i < so.owned.size() ? so.owned[i] : std::span<const u8>{}; !owned.empty()) {
            // C8b: a native draw's own constant bytes: copied now into this thread's host ring chunk (pinned by the job enqueued next, D24); no guest read, no use
            const u64 size = static_cast<u64>(owned.size());
            Stream::Slice slice{};
            const u64 known = i < so.owned_hash.size() ? so.owned_hash[i] : 0;
            if (NativeLeanOn() || NativeOwnedOnceOn() || known != 0) { // C8d (P-A5): one ring copy per distinct block (W2: also with TLG_C8_NATIVE_OWNED_ONCE=1
                slice = OwnedSlice(owned, 1, known);                    // alone; r3g7: always for a shared block)
            } else {
                slice = RowSlice(size);
                std::memcpy(slice.data, owned.data(), owned.size());
                c_owned_copied.fetch_add(1, std::memory_order_relaxed);
                c_owned_bytes_copied.fetch_add(size, std::memory_order_relaxed);
            }
            push.buf_offsets[buffer_index] = 0;
            b.buffers.push_back({slice.buffer, slice.offset, size});
            b.guest.resize(b.buffers.size());
            b.guest.back() = {0, size};
            b.stageable.resize(b.buffers.size());
            b.stageable.back() = 0;
            c_native_owned_bytes.fetch_add(size, std::memory_order_relaxed);
            ok = true;
        } else if (src.cls == Source::Class::Slot && src.kind != 4) {
            // R7 (note 56): by the engine object in the slot. A constant buffer's current data is where the engine renamed it (its buffer address word, the engine's own
            // pointer to the data; every constant buffer is renamed); a buffer view is its buffer from offset 0, the whole buffer (note 56 census: always so)
            const u64 object = i < so.buffers.size() ? so.buffers[i] : 0;
            if (object != 0 && src.kind == 3) {
                const u64 address = static_cast<u64>(Rd<u32>(object, 0x60)) | static_cast<u64>(Rd<u32>(object, 0x64) & 0xffu) << 32;
                const u64 size = Rd<u32>(object, 0x180);
                if (size > 65536 && Core::Vkb::ContractCensusOn()) { // api-contract.md C17 (debug): a constant buffer above the usual 64 KB uniform range
                    Core::Vkb::ContractNote("C17 constant buffer above 64 KB");
                }
                Core::Vkb::BufferWindow w;
                if (address != 0 && size != 0) {
                    if (Core::Vkb::ConstantInRing(address, size, w)) {
                        ok = bind_window(address, size, w);
                    } else if (Core::Vkb::CbInPlaceOn() && !desc.is_written && Core::Vkb::PoolConstantBuffer(object) &&
                               (w = Core::Vkb::SourceWindow(address, size)).buffer) { // note 98: a pool constant buffer, read in place (no copy)
                        Core::Vkb::NotePoolInPlace();
                        ok = bind_window(address, size, w);
                    } else if (!desc.is_written && size <= 65536 && !Core::Vkb::R7NoCopy()) {
                        Core::Vkb::NoteConstantCopied();
                        ok = copy_at_draw(address, size);
                    } else {
                        ok = bind_range(address, size);
                    }
                }
            } else if (object != 0 && src.kind == 1 && (Rd<u32>(object, 0x44) == 1 || Rd<u32>(object, 0x44) == 0xb)) {
                const u64 buffer = Rd<u64>(object, 0x30);
                const u64 bytes = buffer != 0 ? Rd<u32>(buffer, 0x180) : 0;
                u64 offset = 0, size = bytes; // api-contract.md V4 / review A6: the view's own range of its buffer
                ViewRangeP(object, true, buffer, bytes, offset, size);
                Core::Vkb::BufferWindow w;
                if (late != nullptr && bytes != 0) { // R2b: the frame ring now (arithmetic), any other buffer by the recording thread
                    const u64 memory = Rd<u64>(buffer, 0x30);
                    ok = Core::Vkb::BufferInRing(memory + offset, size, w) ? bind_window(memory + offset, size, w)
                                                                          : defer(buffer, Rd<u64>(buffer, 0x10), memory, bytes, offset, size);
                } else {
                    ok = bytes != 0 && BufferOfObjectP(buffer, offset, size, w) && bind_window(Rd<u64>(buffer, 0x30) + offset, size, w);
                }
            }
        } else if (src.cls == Source::Class::Slot) {
            c_skip_uav.fetch_add(1, std::memory_order_relaxed); // an unordered access view in a graphics stage: not bound yet
            return SubmitFail(SubmitWhy::BindUav);
        } else if (src.cls == Source::Class::ProgramConstant) {
            ok = src.size != 0 && bind_range(src.address, src.size);
        } else if (src.cls == Source::Class::Special) {
            if (desc.buffer_type == VkbShader::BufferType::Flatbuf) {
                // RESIDUAL (as for compute): the flat user data is rebuilt from the engine objects per draw (C8i: a native draw's from its description, by the
                // same builder; the graphics mutex is held, as for st.live of a captured draw)
                const Core::NativeDraw::UserLayout* port_flat =
                    t_port != nullptr && d.native != nullptr && t_port == d.native->port.get() ? t_port->flat[st.index & 1].get() : nullptr;
                if (d.ctx != 0) {
                    Nd::BuildUserLayout(d.ctx, st.index, st.shader, st.index == 0 ? 0x28 : 0x3c, false, st.live);
                } else if (port_flat != nullptr) { // r3g9: built at publication (no shader or slot object read here)
                    c_port_flat_bound.fetch_add(1, std::memory_order_relaxed);
                } else if (d.native == nullptr || !BuildFlatFromDesc(*d.native, st, st.live)) {
                    c_skip_special.fetch_add(1, std::memory_order_relaxed);
                    return SubmitFail(SubmitWhy::BindFlatNative);
                }
                if (port_flat != nullptr) { // (the walker reads the publication's tables now; the span is put back on st.live after: nothing keeps pointing at them)
                    st.info->user_data = std::span<const u32>{port_flat->sgpr.data(), port_flat->sgpr.size()};
                    st.info->RefreshFlatBuf();
                    st.info->user_data = std::span<const u32>{st.live.sgpr.data(), st.live.sgpr.size()};
                } else {
                    st.info->user_data = std::span<const u32>{st.live.sgpr.data(), st.live.sgpr.size()};
                    st.info->RefreshFlatBuf();
                }
                if (t_depth_pass && DepthCensusOn()) { // X0 census: the flat user data of the cascades' stages (size, same as the stage's previous draw)
                    u64 h = 0xcbf29ce484222325ull;
                    for (const u32 w : st.info->flattened_ud_buf) {
                        h = (h ^ w) * 0x100000001b3ull;
                    }
                    thread_local u64 prev[2]{};
                    const u32 si = st.index & 1;
                    c_dc_flat_n.fetch_add(1, std::memory_order_relaxed);
                    c_dc_flat_same.fetch_add(prev[si] == h ? 1 : 0, std::memory_order_relaxed);
                    c_dc_flat_dwords.fetch_add(st.info->flattened_ud_buf.size(), std::memory_order_relaxed);
                    prev[si] = h;
                    static std::atomic<u32> shown{0};
                    if (shown.fetch_add(1, std::memory_order_relaxed) < 6) {
                        std::string t = fmt::format("X0 flat user data: stage {} shader {:#x} {} dwords:", st.index, st.info->pgm_hash, st.info->flattened_ud_buf.size());
                        for (const u32 w : st.info->flattened_ud_buf) {
                            t += fmt::format(" {:08x}", w);
                        }
                        LOG_WARNING(Render_Vulkan, "{}", t);
                    }
                }
                const u64 bytes = std::max<u64>(st.info->flattened_ud_buf.size() * sizeof(u32), 16);
                const Stream::Slice slice = Stream::HostRing(bytes, alignment);
                std::memset(slice.data, 0, bytes);
                std::memcpy(slice.data, st.info->flattened_ud_buf.data(), st.info->flattened_ud_buf.size() * sizeof(u32));
                b.buffers.push_back({slice.buffer, slice.offset, bytes});
                c_flat_rebuilt.fetch_add(1, std::memory_order_relaxed);
                ok = true;
            } else if (desc.buffer_type == VkbShader::BufferType::ClipPlanes || desc.buffer_type == VkbShader::BufferType::GdsBuffer) {
                b.buffers.push_back({desc.buffer_type == VkbShader::BufferType::GdsBuffer ? Stream::GdsBuffer() : Stream::NullBuffer(), 0, VK_WHOLE_SIZE});
                if (desc.buffer_type == VkbShader::BufferType::GdsBuffer) { // C6a (D16): the GDS used (declared and barriered); the null buffer is a dummy
                    uses.push_back(Stream::BufferUse(Stream::GdsBuffer(), 0, VK_WHOLE_SIZE, desc.is_written));
                }
                ok = true;
            } else {
                c_skip_special.fetch_add(1, std::memory_order_relaxed);
                return SubmitFail(SubmitWhy::BindSpecial);
            }
        }
        if (!ok) {
            c_skip_buffer.fetch_add(1, std::memory_order_relaxed);
            return SubmitFail(src.cls == Source::Class::ProgramConstant ? SubmitWhy::BindProgramConstant : src.kind == 3 ? (i < so.buffers.size() && so.buffers[i] != 0 ? SubmitWhy::BindCbWindow : SubmitWhy::BindCbMissing) : SubmitWhy::BindBufferView);
        }
        ++buffer_index;
    }
    const u32 first_image = static_cast<u32>(b.images.size());
    for (u32 i = 0; i < st.images.size(); ++i) {
        const Source& src = st.images[i];
        const u64 object = i < so.images.size() ? so.images[i] : 0;
        if (late_img != nullptr) { // R2b part 2b: the view id now, our view by the resolver
            if (object == 0) {
                c_skip_image.fetch_add(1, std::memory_order_relaxed);
                return SubmitFail(SubmitWhy::BindImageLate);
            }
            late_img->push_back({.view_id = Rd<u64>(object, 0x10), .type = st.image_types[i], .slot = static_cast<u16>(b.images.size()), .written = info.images[i].is_written});
            b.images.push_back({{}, {}, vk::ImageLayout::eGeneral});
            continue;
        }
        vk::ImageView view{};
        vk::Image image{};
        if (object == 0 || !Core::Vkb::ViewForCompute(Rd<u64>(object, 0x10), st.image_types[i], cmd, view, &image)) {
            c_skip_image.fetch_add(1, std::memory_order_relaxed);
            return SubmitFail(SubmitWhy::BindImage);
        }
        if (StageCensusOn()) {
            StageMix(1, object), StageMix(1, reinterpret_cast<u64>(static_cast<VkImageView>(view)));
        }
        b.images.push_back({{}, view, vk::ImageLayout::eGeneral});
        if (t_image_map != nullptr) [[unlikely]] {
            t_image_map->push_back({static_cast<u32>(b.images.size() - 1), static_cast<VkImage>(image)});
        }
        uses.push_back(Stream::ImageUse(image, info.images[i].is_written));
        if (dumping) {
            dump_text += fmt::format("\n  image {} slot {} as {}{}: {}", i, src.slot, vk::to_string(st.image_types[i]), info.images[i].is_written ? " written" : "",
                                     Core::Vkb::DescribeView(Rd<u64>(object, 0x10)));
        }
    }
    const u32 first_sampler = static_cast<u32>(b.samplers.size());
    for (u32 i = 0; i < st.samplers.size(); ++i) {
        const u64 object = i < so.samplers.size() ? so.samplers[i] : 0;
        const bool is_depth = i < info.samplers.size() && info.samplers[i].is_depth;
        const Core::Vkb::Aa::SamplerLook own = Core::Vkb::Aa::ForSampler(look, is_depth);
        const vk::Sampler sampler = st.constant_samplers[i] ? ConstantSamplerFor(st, i, is_depth, own)
                                    : object != 0              ? SamplerForP(object, is_depth, own.bias_q, own.aniso)
                                                               : vk::Sampler{};
        if (!sampler) {
            c_skip_sampler.fetch_add(1, std::memory_order_relaxed);
            return SubmitFail(SubmitWhy::BindSampler);
        }
        if (StageCensusOn()) {
            StageMix(2, reinterpret_cast<u64>(static_cast<VkSampler>(sampler)));
        }
        b.samplers.push_back({sampler, {}, vk::ImageLayout::eUndefined});
        if (dumping) {
            dump_text += fmt::format("\n  sampler {} {}", i, st.constant_samplers[i] ? std::string("constant (from the shader)") : Core::Vkb::DescribeSampler(object));
        }
    }
    if (dumping) {
        DrawDumpLine(fmt::format("bind: stage {} hash {:#x}, {} images, {} samplers:{}", st.index, st.info->pgm_hash, st.images.size(), st.samplers.size(), dump_text));
    }
    ranges.push_back({first_buffer, static_cast<u32>(b.buffers.size()) - first_buffer});
    ranges.push_back({first_image, static_cast<u32>(b.images.size()) - first_image});
    ranges.push_back({first_sampler, static_cast<u32>(b.samplers.size()) - first_sampler});
    if (StageCensusOn() && st.index < 2) {
        const u32 s = st.index;
        bool all = true;
        std::atomic<u64>* same[3] = {c_stage_buffers_same, c_stage_images_same, c_stage_samplers_same};
        for (u32 k = 0; k < 3; ++k) {
            const bool eq = t_stage_hash[k] == t_stage_prev[s][k];
            same[k][s].fetch_add(eq ? 1 : 0, std::memory_order_relaxed);
            all = all && eq;
            t_stage_prev[s][k] = t_stage_hash[k];
        }
        (all ? c_stage_same : c_stage_changed)[s].fetch_add(1, std::memory_order_relaxed);
    }
    return true;
}

/// R3c: per-thread chunks of the host ring for rows and copied constants (one ring lock per chunk, not two per draw). A chunk is taken in stream order like any slice;
/// what it holds is used by work enqueued after the chunk was taken.
Stream::Slice RowSlice(u64 size) {
    constexpr u64 Chunk = 256 * 1024;
    thread_local Stream::Slice chunk{};
    thread_local u64 used = Chunk;
    thread_local u64 generation = ~0ull;
    size = (size + 255) & ~u64{255}; // (256: the storage buffer offset alignment of every device)
    if (size > Chunk) {
        return Stream::HostRing(size, 256);
    }
    const auto take = [&] {
        chunk = Stream::HostRing(Chunk, 256); // (pinned by this recording as it is taken)
        used = 0;
        generation = Stream::HostRingGeneration();
    };
    if (used + size > Chunk || generation != Stream::HostRingGeneration()) {
        take();
    }
    // C6a (D24): the slice's section is pinned by the recording that uses it (the chunk was taken by an earlier one, maybe since submitted)
    if (!Stream::PinRing(chunk.offset + used, size, generation)) {
        take(); // (the ring moved on: the new chunk is pinned by this recording as it is taken)
    }
    Stream::Slice out{chunk.buffer, chunk.offset + used, static_cast<u8*>(chunk.data) + used};
    used += size;
    return out;
}

/// C8d (P-A5): a native draw's owned constant block in the host ring, written once per distinct block. A per-thread table by the bytes' hash, with a shadow
/// copy compared in full (the ring is not read back), gives the slice of an earlier identical block while the ring has not moved on since it was written: its
/// sections are pinned again for the current owner, as RowSlice pins a slice of a chunk taken earlier (D24). Otherwise a new slice is copied and remembered.
/// The table is forgotten when the ring generation changes (every slice taken before is out) or the shadow copy passes 1 MiB.
struct OwnedBlock {
    u64 hash{};
    u64 generation{~0ull};
    Stream::Slice slice{};
    u32 size{}, shadow{};
};
struct OwnedBlocks {
    std::array<OwnedBlock, 256> blocks{};
    std::vector<u8> shadow;
    u64 generation{~0ull};
};
thread_local OwnedBlocks* t_owned_blocks = nullptr;
std::atomic<u64> c_owned_hash_known{0}, c_shared_blocks_bound{0}; ///< r3g7: OwnedSlice calls with a precomputed hash; Shared ranges decoded
std::atomic<u64> c_owned_reused{0}, c_owned_written{0}, c_owned_bytes_written{0}, c_owned_bytes_reused{0}, c_owned_ring_differs{0};
/// W2 counters: OwnedSlice's written / reused blocks and bytes by site (0 lean row, 1 plain BindStage); the plain path's per-draw copies (no dedupe)
std::array<std::atomic<u64>, 2> c_owned_site_written{}, c_owned_site_reused{}, c_owned_site_bytes_written{}, c_owned_site_bytes_reused{};
/// W2 (TLG_C8_NATIVE_OWNED_ONCE=1, default off): the plain path's owned constant blocks go through OwnedSlice (written once per distinct block, a ring offset
/// per draw) without the native lean row. TLG_C8_NATIVE_LEAN=1 already does this; the switch decouples it. The bytes bound are the same.
bool NativeOwnedOnceOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_C8_NATIVE_OWNED_ONCE"); return e != nullptr && e[0] == '1'; }();
    return on;
}
/// TLG_C8_NATIVE_LEAN_DEDUPE: 0 off (every block copied, as before P-A5), 1 on (default), 2 on with a check: a reuse first compares the ring slice's bytes with
/// the block (a mapped read) and counts a difference (native.lean.owned_ring_differs; the block is then written again). The bisect for an overwritten slice.
u32 OwnedDedupe() {
    static const u32 mode = [] { const char* e = std::getenv("TLG_C8_NATIVE_LEAN_DEDUPE"); return e == nullptr ? 1u : static_cast<u32>(std::strtoul(e, nullptr, 10)); }();
    return mode;
}
Stream::Slice OwnedSlice(std::span<const u8> bytes, u32 site, u64 known_hash) {
    site &= 1;
    if (OwnedDedupe() == 0) {
        const Stream::Slice slice = RowSlice(bytes.size());
        std::memcpy(slice.data, bytes.data(), bytes.size());
        c_owned_written.fetch_add(1, std::memory_order_relaxed);
        c_owned_bytes_written.fetch_add(bytes.size(), std::memory_order_relaxed);
        c_owned_site_written[site].fetch_add(1, std::memory_order_relaxed);
        c_owned_site_bytes_written[site].fetch_add(bytes.size(), std::memory_order_relaxed);
        return slice;
    }
    if (t_owned_blocks == nullptr) {
        t_owned_blocks = new OwnedBlocks;
    }
    OwnedBlocks& t = *t_owned_blocks;
    const u64 generation = Stream::HostRingGeneration();
    if (t.generation != generation || t.shadow.size() > (1u << 20)) {
        t.blocks.fill(OwnedBlock{});
        t.shadow.clear();
        t.generation = generation;
    }
    const u32 size = static_cast<u32>(bytes.size());
    const u64 h = known_hash != 0 ? known_hash : ConstBlockHash(bytes); // r3g7: a shared block's hash, computed once at MakeConstBlock
    if (known_hash != 0) {
        c_owned_hash_known.fetch_add(1, std::memory_order_relaxed);
    }
    OwnedBlock& e = t.blocks[(h * 0x9e3779b97f4a7c15ull) >> 56];
    bool same = e.hash == h && e.size == size && e.generation == generation && std::memcmp(t.shadow.data() + e.shadow, bytes.data(), size) == 0;
    if (same && OwnedDedupe() == 2 && std::memcmp(e.slice.data, bytes.data(), size) != 0) [[unlikely]] {
        same = false;
        c_owned_ring_differs.fetch_add(1, std::memory_order_relaxed);
        static std::atomic<u32> logged{0};
        if (logged.fetch_add(1, std::memory_order_relaxed) < 8) {
            LOG_WARNING(Render_Vulkan, "native lean dedupe: the ring slice at {:#x} ({} bytes, generation {}) no longer holds its block (ring generation now {})",
                        e.slice.offset, size, e.generation, Stream::HostRingGeneration());
        }
    }
    if (same && Stream::PinRing(e.slice.offset, size, e.generation)) {
        c_owned_reused.fetch_add(1, std::memory_order_relaxed);
        c_owned_bytes_reused.fetch_add(size, std::memory_order_relaxed);
        c_owned_site_reused[site].fetch_add(1, std::memory_order_relaxed);
        c_owned_site_bytes_reused[site].fetch_add(size, std::memory_order_relaxed);
        return e.slice;
    }
    const Stream::Slice slice = RowSlice(size);
    std::memcpy(slice.data, bytes.data(), size);
    c_owned_written.fetch_add(1, std::memory_order_relaxed);
    c_owned_bytes_written.fetch_add(size, std::memory_order_relaxed);
    c_owned_site_written[site].fetch_add(1, std::memory_order_relaxed);
    c_owned_site_bytes_written[site].fetch_add(size, std::memory_order_relaxed);
    if (Stream::HostRingGeneration() == generation) { // (a slice from a chunk taken at another generation is not remembered)
        e = {h, generation, slice, size, static_cast<u32>(t.shadow.size())};
        t.shadow.insert(t.shadow.end(), bytes.begin(), bytes.end());
    } else {
        e = OwnedBlock{};
    }
    return slice;
}

/// R3: a record-mode stage's entries of the draw's row (slots, a read-only guest buffer's byte offset and size, image and sampler slots), in the order the recompiler's
/// indexed mode assigned them (buffers, images, samplers); the hazards into `uses`. False: the draw cannot go this way (it then takes the plain path).
/// R7 step C: the row entries of one batch's resources, made once per batch (its first draw pushed their hazards into the batch); empty when the batch changes
struct RowMemoEntry {
    u64 key{}, serial{};
    u32 a{}, b{}, c{};
};
/// R7 step D: the lean path's per-thread state, one plain block (fixed-size open-addressing tables)
struct PipeSlotLean {
    u64 hash{};
    std::array<u64, 24> words{};
    void* v{};
    const VkbVulkan::FixedState* fixed{};
};
struct LeanBlock {
    std::array<RowMemoEntry, 4096> memo{};
    std::array<PipeSlotLean, 4096> pipes{};
};
thread_local LeanBlock* t_lean = nullptr;
inline LeanBlock& Lean() {
    if (t_lean == nullptr) {
        t_lean = new LeanBlock;
    }
    return *t_lean;
}
thread_local u64 t_row_memo_serial = ~0ull;
inline RowMemoEntry* MemoFind(u64 key, u64 serial) {
    auto& memo = Lean().memo;
    const u32 at = static_cast<u32>((key * 0x9e3779b97f4a7c15ull) >> 52) & 4095;
    for (u32 i = 0; i < 4; ++i) {
        RowMemoEntry& e = memo[(at + i) & 4095];
        if (e.key == key && e.serial == serial) {
            return &e;
        }
    }
    return nullptr;
}
inline void MemoPut(u64 key, u64 serial, u32 a, u32 b, u32 c) {
    auto& memo = Lean().memo;
    const u32 at = static_cast<u32>((key * 0x9e3779b97f4a7c15ull) >> 52) & 4095;
    for (u32 i = 0; i < 4; ++i) {
        RowMemoEntry& e = memo[(at + i) & 4095];
        if (e.serial != serial || e.key == key) {
            e = {key, serial, a, b, c};
            return;
        }
    }
    memo[at] = {key, serial, a, b, c};
}
std::atomic<u64> c_row_memo_hits{0}, c_row_memo_misses{0};
thread_local Core::Vkb::Aa::SamplerLook t_row_look{}; ///< issue 42 (merge): the draw's sampler look, set by the caller of BuildRow / FastRow
bool BuildRow(u64 ctx, const Stage& st, u32* row, boost::container::small_vector<Stream::Use, 64>& uses, u64 memo_serial = 0) {
    using BT = VkbShader::BufferType;
    t_row_memo_serial = memo_serial;
    const auto& info = *st.info;
    const u64 alignment = instance->StorageMinAlignment();
    u32 at = st.row_start;
    for (u32 i = 0; i < st.buffers.size(); ++i) {
        const Source& src = st.buffers[i];
        const auto& desc = info.buffers[i];
        if (desc.buffer_type == BT::GdsBuffer) {
            row[at++] = Core::Vkb::Indexed::BufferSlot(Stream::GdsBuffer());
            // C6a (D16): the GDS is a resource like any other (counters a shader writes order later users): used, so declared and barriered
            uses.push_back(Stream::BufferUse(Stream::GdsBuffer(), 0, VK_WHOLE_SIZE, desc.is_written));
            continue;
        }
        if (desc.buffer_type == BT::ClipPlanes) {
            row[at++] = Core::Vkb::Indexed::BufferSlot(Stream::NullBuffer());
            continue;
        }
        if (desc.buffer_type != BT::Guest) {
            return false;
        }
        Core::Vkb::BufferWindow w;
        u64 address = 0, size = 0;
        bool ok = false;
        u64 memo_key = 0;
        if (memo_serial != 0) { // the identity of what this entry resolves: the slot object and the words the resolution reads
            if (src.cls == Source::Class::Slot) {
                const u64 object = SlotObject(ctx, st.index, src.kind, src.slot);
                const u64 word = object == 0 ? 0 : src.kind == 3 ? Rd<u64>(object, 0x60) ^ (u64{Rd<u32>(object, 0x180)} << 40)
                                                                   : (Rd<u64>(object, 0x30) != 0 ? Rd<u64>(Rd<u64>(object, 0x30), 0x30) : 0) ^ (u64{Rd<u32>(object, 0x44)} << 56);
                memo_key = (object * 0x9e3779b97f4a7c15ull) ^ word ^ (u64{src.kind} << 60) ^ 1;
            } else {
                memo_key = (src.address * 0x9e3779b97f4a7c15ull) ^ src.size ^ (u64{7} << 60);
            }
            if (const RowMemoEntry* e = MemoFind(memo_key, memo_serial)) {
                c_row_memo_hits.fetch_add(1, std::memory_order_relaxed);
                row[at++] = e->a;
                row[at++] = e->b;
                row[at++] = e->c;
                continue;
            }
            c_row_memo_misses.fetch_add(1, std::memory_order_relaxed);
        }
        if (src.cls == Source::Class::Slot && src.kind == 3) {
            const u64 object = SlotObject(ctx, st.index, 3, src.slot);
            if (object != 0) {
                address = static_cast<u64>(Rd<u32>(object, 0x60)) | static_cast<u64>(Rd<u32>(object, 0x64) & 0xffu) << 32;
                size = Rd<u32>(object, 0x180);
                if (address != 0 && size != 0) {
                    if (Core::Vkb::ConstantInRing(address, size, w)) {
                        Core::TestDelay::TwinRead(3, address, size); // stage 2 census: frame-ring constants (read by the GPU in place)
                        ok = true;
                    } else if (Core::Vkb::R7NoCopy()) { // bound / bisect (TLG_VKB_R7_NO_CB_COPY=1): in place, not copied
                        ok = Core::Vkb::FindBuffer(address, size, w);
                    } else if (size <= 65536) { // R7: copied at the draw (a D3D11 driver's per-draw version)
                        Core::TestDelay::TwinRead(1, address, size); // stage 2 census: BuildRow copy
                        const Stream::Slice slice = RowSlice(size);
                        std::memcpy(slice.data, reinterpret_cast<const void*>(address), size);
                        w.buffer = slice.buffer, w.offset = slice.offset, w.device = false;
                        ok = true;
                        Core::Vkb::NoteConstantCopied();
                    }
                }
            }
        } else if (src.cls == Source::Class::Slot && src.kind == 1) {
            const u64 object = SlotObject(ctx, st.index, 1, src.slot);
            if (object != 0 && (Rd<u32>(object, 0x44) == 1 || Rd<u32>(object, 0x44) == 0xb)) {
                const u64 buffer = Rd<u64>(object, 0x30);
                const u64 bytes = buffer != 0 ? Rd<u32>(buffer, 0x180) : 0;
                u64 offset = 0;
                size = bytes;
                ViewRangeP(object, true, buffer, bytes, offset, size);
                const u64 memory = buffer != 0 ? Rd<u64>(buffer, 0x30) : 0;
                address = memory + offset;
                ok = bytes != 0 && (Core::Vkb::BufferInRing(address, size, w) || (BufferOfObjectP(buffer, offset, size, w) && w.device));
                if (ok) {
                    Core::TestDelay::TwinRead(w.device ? 6 : 5, address, size); // stage 2 census: buffer view (ring / device copy of guest memory)
                }
            }
        } else if (src.cls == Source::Class::ProgramConstant && src.size != 0) {
            address = src.address, size = src.size;
            ok = Core::Vkb::FindBuffer(address, size, w) && w.device;
        }
        if (!ok || !w.buffer || (w.offset & 3) != 0) {
            return false;
        }
        row[at++] = Core::Vkb::Indexed::BufferSlot(w.buffer);
        row[at++] = static_cast<u32>(w.offset);
        row[at++] = static_cast<u32>(size);
        if (memo_key != 0) {
            MemoPut(memo_key, memo_serial, row[at - 3], row[at - 2], row[at - 1]);
        }
        uses.push_back(Stream::BufferUse(w.buffer, w.offset, size, false));
        Core::Vkb::NoteBind(1, w, size, false);
    }
    for (u32 i = 0; i < st.images.size(); ++i) {
        const Source& src = st.images[i];
        const u64 object = src.cls == Source::Class::Slot && src.kind == 1 ? SlotObject(ctx, st.index, 1, src.slot) : 0;
        const u64 image_key = memo_serial != 0 && object != 0 ? (object * 0x9e3779b97f4a7c15ull) ^ (u64{static_cast<u32>(st.image_types[i])} << 48) ^ (u64{info.images[i].array_key} << 56) ^ 2 : 0;
        if (image_key != 0) {
            if (const RowMemoEntry* e = MemoFind(image_key, memo_serial)) {
                c_row_memo_hits.fetch_add(1, std::memory_order_relaxed);
                row[at++] = e->a;
                continue;
            }
        }
        vk::ImageView view{};
        vk::Image image{};
        if (object == 0 || !Core::Vkb::ViewForCompute(Rd<u64>(object, 0x10), st.image_types[i], vk::CommandBuffer{}, view, &image)) {
            return false;
        }
        row[at++] = Core::Vkb::Indexed::ImageSlot(info.images[i].array_key, view);
        if (image_key != 0) {
            MemoPut(image_key, memo_serial, row[at - 1], 0, 0);
        }
        uses.push_back(Stream::ImageUse(image, info.images[i].is_written));
    }
    for (u32 i = 0; i < st.samplers.size(); ++i) {
        const Source& src = st.samplers[i];
        const u64 object = src.cls == Source::Class::Slot && src.kind == 2 ? SlotObject(ctx, st.index, 2, src.slot) : 0;
        const bool is_depth = i < info.samplers.size() && info.samplers[i].is_depth;
        const Core::Vkb::Aa::SamplerLook own = Core::Vkb::Aa::ForSampler(t_row_look, is_depth);
        const vk::Sampler sampler = st.constant_samplers[i] ? ConstantSamplerFor(st, i, is_depth, own) : object != 0 ? SamplerForP(object, is_depth, own.bias_q, own.aniso) : vk::Sampler{};
        if (!sampler) {
            return false;
        }
        row[at++] = Core::Vkb::Indexed::SamplerSlot(sampler);
    }
    return true;
}

/// R7 step C: a cached record-mode draw goes straight into the open batch of its pass (the same depth and colour targets): its row (memo per batch), its index buffer,
/// its push constants; no draw job. False: the generic path (first draw of a batch, other targets, AA on, a buffer the lean path does not take).
std::atomic<u64> c_lean{0}, c_lean_refused{0};
std::atomic<u64> c_lean_ns{0}, c_lean_n{0}, c_lean_words_ns{0}, c_lean_row_ns{0}; ///< TLG_VKB_LEAN_TIMES=1
bool LeanAppend(u64 ctx, Variant& v, const VkbVulkan::FixedState& fixed, u32 kind, u64 a1, u64 a2, u64 a3);

/// note 109 census (debug, TLG_VKB_DEPTH_CENSUS=1, inside the shadow cascade passes the Z pass hook marks): does each stage read the same engine objects as at the
/// previous draw (the same shader, the same slot objects, a constant buffer's same rename address and size, a buffer view's same buffer memory, the same image and sampler
/// objects); does the whole draw (variant, fixed state, both stages, vertex elements, index view, targets, instances); its constant buffer copies; and the time of Draw and of
/// its two BindStage calls. What a capture that keeps an unchanged stage's bindings would leave out.
bool DepthCensusOn() { static const bool on = [] { const char* e = std::getenv("TLG_VKB_DEPTH_CENSUS"); return e != nullptr && e[0] == '1'; }(); return on; }
std::atomic<u64> c_dc_draws{0}, c_dc_stage_n[2]{}, c_dc_stage_same[2]{}, c_dc_draw_same{0}, c_dc_copies{0}, c_dc_draw_ns{0}, c_dc_bind_ns{0}, c_dc_variant_same{0};
std::atomic<u64> c_dc_same_but_cb[2]{}; ///< stages equal except a constant buffer's rename address
thread_local u64 t_dc_prev_stage[2]{}, t_dc_prev_stage_nocb[2]{}, t_dc_prev_draw{0};
thread_local const void* t_dc_prev_variant = nullptr;
inline u64 DcMix(u64 h, u64 v) { return (h ^ v) * 0x100000001b3ull + 0x9E3779B97F4A7C15ull; }
std::pair<u64, u64> DcStageKey(u64 ctx, const Stage& st) { // (with the constant buffers' addresses, without)
    u64 h = DcMix(0xcbf29ce484222325ull, reinterpret_cast<u64>(st.info.get())), n = h;
    for (const Source& src : st.buffers) {
        if (src.cls == Source::Class::Slot && src.kind != 4) {
            const u64 object = SlotObject(ctx, st.index, src.kind, src.slot);
            h = DcMix(h, object), n = DcMix(n, object);
            if (object != 0 && src.kind == 3) {
                h = DcMix(DcMix(h, Rd<u64>(object, 0x60)), Rd<u32>(object, 0x180));
            } else if (object != 0 && src.kind == 1) {
                const u64 buffer = Rd<u64>(object, 0x30);
                const u64 memory = buffer != 0 ? Rd<u64>(buffer, 0x30) : 0;
                h = DcMix(DcMix(h, buffer), memory), n = DcMix(DcMix(n, buffer), memory);
            }
        } else {
            h = DcMix(DcMix(h, src.address), src.size), n = DcMix(DcMix(n, src.address), src.size);
        }
    }
    for (const Source& src : st.images) {
        const u64 object = src.cls == Source::Class::Slot && src.kind == 1 ? SlotObject(ctx, st.index, 1, src.slot) : 0;
        h = DcMix(h, object), n = DcMix(n, object);
    }
    for (const Source& src : st.samplers) {
        const u64 object = src.cls == Source::Class::Slot && src.kind == 2 ? SlotObject(ctx, st.index, 2, src.slot) : 0;
        h = DcMix(h, object), n = DcMix(n, object);
    }
    return {h, n};
}
/// X0 shape census (debug, with TLG_VKB_DEPTH_CENSUS): per pipeline variant of the cascades, what its stages read (buffer sources by class / kind, images, samplers,
/// vertex attributes) and how many draws use it: what a record-mode shader must fetch from a draw record.
std::mutex dc_shape_mutex;
std::unordered_map<const void*, std::pair<std::string, u64>> dc_shapes;
std::string DcShape(const Variant& v, const VkbVulkan::FixedState* fixed, u32 kind) {
    const auto stage = [](const Stage& st) {
        std::string t = fmt::format("{:#x} bufs[", st.info ? st.info->pgm_hash : 0ull);
        for (const Source& src : st.buffers) {
            t += src.cls == Source::Class::Slot ? fmt::format(" slot k{} s{}", src.kind, src.slot)
                 : src.cls == Source::Class::ProgramConstant ? fmt::format(" progconst {}B", src.size)
                                                             : std::string(" special");
        }
        t += fmt::format(" ] images {} samplers {}", st.images.size(), st.samplers.size());
        for (u32 i = 0; i < st.samplers.size(); ++i) {
            if (st.constant_samplers[i]) {
                t += " (const sampler)";
            }
        }
        return t;
    };
    std::string text = fmt::format("kind {} vs {} | attrs {}", kind, stage(v.vs), v.attributes.size());
    for (const Source& a : v.attributes) {
        text += fmt::format(" a{}", a.cls == Source::Class::Slot ? static_cast<int>(a.slot) : -1);
    }
    text += v.has_ps ? " | ps " + stage(v.ps) : std::string(" | no ps");
    text += fmt::format(" | colors {} depth {}", v.key.num_color_attachments, fixed != nullptr && fixed->depth_write ? "write" : "test-only");
    return text;
}
void DcCensus(u64 ctx, const Variant& v, const VkbVulkan::FixedState* fixed, u32 kind) {
    c_dc_draws.fetch_add(1, std::memory_order_relaxed);
    {
        std::scoped_lock lock{dc_shape_mutex};
        auto [it, fresh] = dc_shapes.try_emplace(&v);
        if (fresh) {
            it->second.first = DcShape(v, fixed, kind);
        }
        ++it->second.second;
    }
    u64 draw = DcMix(DcMix(DcMix(0xcbf29ce484222325ull, reinterpret_cast<u64>(&v)), reinterpret_cast<u64>(fixed)), kind);
    c_dc_variant_same.fetch_add(t_dc_prev_variant == &v ? 1 : 0, std::memory_order_relaxed);
    t_dc_prev_variant = &v;
    for (u32 k = 0; k < 2; ++k) {
        if (k == 1 && !v.has_ps) {
            continue;
        }
        const Stage& st = k == 0 ? v.vs : v.ps;
        const auto [key, nocb] = DcStageKey(ctx, st);
        c_dc_stage_n[k].fetch_add(1, std::memory_order_relaxed);
        c_dc_stage_same[k].fetch_add(key == t_dc_prev_stage[k] ? 1 : 0, std::memory_order_relaxed);
        c_dc_same_but_cb[k].fetch_add(key != t_dc_prev_stage[k] && nocb == t_dc_prev_stage_nocb[k] ? 1 : 0, std::memory_order_relaxed);
        t_dc_prev_stage[k] = key, t_dc_prev_stage_nocb[k] = nocb;
        draw = DcMix(draw, key);
    }
    for (u32 i = 0; i < v.attributes.size(); ++i) {
        Core::NativeDraw::VertexElement e;
        if (v.attributes[i].cls == Source::Class::Slot && Nd::VertexElementOf(ctx, v.attributes[i].slot, e)) {
            draw = DcMix(DcMix(DcMix(DcMix(draw, e.buffer), e.start), e.stride), e.bytes);
        }
    }
    const u64 index_view = Rd<u64>(ctx, 0x58);
    draw = DcMix(DcMix(DcMix(draw, index_view), index_view != 0 ? Rd<u64>(index_view, 0x30) : 0), Rd<u32>(ctx, 0x64));
    const auto targets = TargetViews(ctx);
    for (u32 cb = 0; cb < 8; ++cb) {
        draw = DcMix(draw, targets[cb]);
    }
    draw = DcMix(DcMix(draw, Rd<u64>(ctx, CtxDepthStencilView)), Rd<u32>(ctx, 0x4724));
    c_dc_draw_same.fetch_add(draw == t_dc_prev_draw ? 1 : 0, std::memory_order_relaxed);
    t_dc_prev_draw = draw;
}

/// Binds and records one draw of a compiled variant into the frame stream (mutex held)
/// note 45 (R2 design): Record's phases on the engine thread (0 views + attachments, 1 stage bindings, 2 vertex + index, 3 the rest + the job hand-over) and the job on the recorder
std::atomic<u64> c_phase_ns[4]{}, c_job_ns{0}, c_job_n{0}, c_fixed_ns{0}, c_variant_find_ns{0};
/// issue 82 point 2 (TLG_VKB_TARGET_MEMO, default on, =0 off): most draws use the same targets as the draw before them on the same thread. Each thread keeps the
/// attachments it found for its last draw and reuses them while the draw's target set (view ids, formats, slots in use) is the same and the view epoch has not
/// moved (a view or an image went, note 46): then neither the first-use view check nor the attachment lookups run again, and the shared objects lock is not taken
/// for them. Not used with the late images (R2b part 2b, resolved on the recorder) or the contract census (it notes every draw's targets).
bool TargetMemoOn() { static const bool on = [] { const char* e = std::getenv("TLG_VKB_TARGET_MEMO"); return e == nullptr || e[0] != '0'; }(); return on; }
std::atomic<u64> c_target_memo_hits{0}, c_target_memo_misses{0};
struct TargetSet {
    u64 epoch{~0ull};
    std::array<u64, 8> ids{};            ///< engine view id per colour slot (0: no view)
    std::array<vk::Format, 8> formats{}; ///< the pipeline's format per colour slot
    u64 depth_id{};                      ///< engine view id of the depth target (0: none)
    u32 color_count{}, mrt_mask{};
    bool depth{}, stencil{};
    bool operator==(const TargetSet&) const = default;
};
struct TargetMemo {
    TargetSet key{}; ///< epoch ~0: nothing kept
    std::array<vk::ImageView, 8> colors{};
    vk::ImageView depth{};
    bool depth_has_stencil{};
    u32 width{}, height{}, layers{};
    boost::container::small_vector<Stream::Use, 9> uses;
};
bool TimesOn() { static const bool on = [] { const char* e = std::getenv("TLG_VKB_TIMES"); return e != nullptr && e[0] == '1'; }(); return on || (t_depth_pass && DepthCensusOn()); } // note 109 census: the cascade draws timed alone ///< note 45: these timers only with TLG_VKB_TIMES=1
bool BatchOn();
bool JoinBatch(DrawJob& job);
thread_local u64 t_join_dsv = 0, t_join_rtv0 = 0; ///< R7 step C: the engine views of the draw joining (set by Record)
thread_local u64 t_join_rtvs = 0; ///< G2: all colour targets of the draw joining
/// G2 (TLG_VKB_RECORD_ALL, with TLG_VKB_RECORD): record mode, batches and the lean path for the indexed draws of every pass, not only the shadow cascades.
/// Default again since 2026-11-27 (off 2026-11-23..27 for tabnul issue 130: the coloured glass of the eye sign in s07 AL_a01_SkyAthletics_01 was lost in a batch;
/// fixed in PR 14: batched draws use VulkanFirstVertex). TLG_VKB_RECORD_ALL=0 turns it off. TLG_VKB_RECORD (the cascades) stays on.
bool RecordAll() {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_RECORD_ALL"); return e == nullptr || e[0] != '0'; }();
    return on;
}
/// The batch join key of the colour targets: the count and the eight render target words (C8b: one core for the context and a native draw's targets)
inline u64 RtvHashOf(u32 count, const std::array<u64, 8>& raw) {
    u64 h = 0xcbf29ce484222325ull ^ count;
    for (u32 i = 0; i < 8; ++i) {
        h = (h ^ raw[i]) * 0x100000001b3ull;
    }
    return h;
}
inline u64 RtvHash(u64 ctx) {
    const u32 count = Rd<u32>(ctx, CtxRenderTargetCount);
    std::array<u64, 8> raw;
    for (u32 i = 0; i < 8; ++i) {
        raw[i] = Rd<u64>(ctx, CtxRenderTargets + i * 8);
    }
    return RtvHashOf(count, raw);
}
/// F1c: the draw's AA sub-pixel offset (the scene geometry is jittered), decided in game order; the job path and the lean batch path (issue 134) both use it.
/// C8b: over a source of the draw's words (`src.Dsv()`, `src.IndexView()`, `src.IndexType()`, `src.Ps()`, `src.Srv(slot)` of the pixel stage), read lazily in
/// the order this function always read them.
template <typename Src>
bool AaDrawJitterCore(const Src& src, const Variant& v, const VkbVulkan::FixedState& fixed, u32 kind, u64 a1, u64 a2, u64 a3, u32 instances, std::array<float, 2>& jitter) {
    const u64 dsv = src.Dsv();
    // the depth texture's id (+0x30 resource, +0x10 id): the motion pass and the G-buffer bind the same depth through different view objects
    const u64 dsv_resource = dsv != 0 && IsHeapPointer(dsv) ? Rd<u64>(dsv, 0x30) : 0;
    const u64 dsv_id = dsv_resource != 0 && IsHeapPointer(dsv_resource) ? Rd<u64>(dsv_resource, 0x10) : 0;
    const u64 ps = v.has_ps && v.ps.info ? v.ps.info->pgm_hash : 0ull;
    if (ps == Core::Vkb::Aa::MotionPassPs) {
        Core::Vkb::Aa::NoteSceneDepth(dsv_id);
    }
    const bool geometry = (kind == 2) || a1 > 6 || instances > 1;
    // issue 54: a mesh is its index data, as the normal renderer's rule (vk_rasterizer.cpp: index address and count): the address of the first index and
    // the index count (an indirect draw: the index data and its arguments), whatever shader draws it, so a second pass of a surface with another vertex shader
    // matches its shifted pre-pass. Not indexed: no mesh. TLG_VKB_AA_MESH_KEY=0: the old key (counts and the vertex shader; it never matched, issue 54)
    u64 mesh = 0;
    if (!Core::Vkb::Aa::MeshKeySwitch()) {
        mesh = Mix(Mix(Mix(a1, a2), a3), v.vs.info ? v.vs.info->pgm_hash : 0ull);
    } else if (const u64 index_view = src.IndexView(); (kind == 0 || kind == 2) && index_view != 0) {
        const u64 index_address = static_cast<u64>(Rd<u32>(index_view, 0x64) & 0xff) << 32 | (Rd<u32>(index_view, 0x60) & 0xfffffffeu);
        const u64 index_bytes = src.IndexType() == 1 ? 4 : 2;
        mesh = index_address == 0 ? 0 : kind == 0 ? Mix(index_address + a2 * index_bytes, a1) : Mix(Mix(index_address, a1), a2);
    }
    // does the pixel shader read a scene depth (decals, lights): its used texture slots' resources against the scene depth ids
    bool samples_depth = false;
    const u64 ps_object = src.Ps();
    if (Core::Vkb::Aa::IsSceneDepth(dsv_id) && ps_object != 0 && IsHeapPointer(ps_object)) {
        const u64 masks[2] = {Rd<u64>(ps_object, 0x30 + 0xc0), Rd<u64>(ps_object, 0x30 + 0xc8)};
        for (u32 half = 0; half < 2 && !samples_depth; ++half) {
            for (u64 bits = masks[half]; bits != 0 && !samples_depth; bits &= bits - 1) {
                const u32 s = half * 64 + static_cast<u32>(std::countr_zero(bits));
                const u64 view = src.Srv(s);
                const u64 resource = view != 0 && IsHeapPointer(view) ? Rd<u64>(view, 0x30) : 0;
                samples_depth = resource != 0 && IsHeapPointer(resource) && Core::Vkb::Aa::IsSceneDepth(Rd<u64>(resource, 0x10));
            }
        }
    }
    return Core::Vkb::Aa::DrawJitter(dsv_id, fixed.depth_write, geometry, samples_depth, mesh, jitter);
}

/// The AA jitter's words from the device context (the lean batch path)
struct CtxAaSource {
    u64 ctx;
    u64 Dsv() const {
        return Rd<u64>(ctx, CtxDepthStencilView);
    }
    u64 IndexView() const {
        return Rd<u64>(ctx, 0x58);
    }
    u32 IndexType() const {
        return Rd<u32>(ctx, 0x64);
    }
    u64 Ps() const {
        return Rd<u64>(ctx, CtxPixelShader);
    }
    u64 Srv(u32 slot) const {
        return Rd<u64>(ctx, SrvTable(1) + slot * 8);
    }
};
bool AaDrawJitter(u64 ctx, const Variant& v, const VkbVulkan::FixedState& fixed, u32 kind, u64 a1, u64 a2, u64 a3, u32 instances, std::array<float, 2>& jitter) {
    return AaDrawJitterCore(CtxAaSource{ctx}, v, fixed, kind, a1, a2, a3, instances, jitter);
}
/// C8b: the AA jitter's words from the decoded draw (a captured draw's shader resource slots are still read from its context, when the jitter asks for them)
struct DecodedAaSource {
    const Decoded& d;
    u64 Dsv() const {
        return d.dsv;
    }
    u64 IndexView() const {
        return d.index_view;
    }
    u32 IndexType() const {
        return d.index_type;
    }
    u64 Ps() const {
        return d.ps;
    }
    u64 Srv(u32 slot) const {
        if (d.ctx != 0) {
            return Rd<u64>(d.ctx, SrvTable(1) + slot * 8);
        }
        for (const auto& [s, object] : d.srv) {
            if (s == slot) {
                return object;
            }
        }
        return 0;
    }
};
bool AaDrawJitter(const Decoded& d, const Variant& v, const VkbVulkan::FixedState& fixed, u32 kind, u64 a1, u64 a2, u64 a3, u32 instances, std::array<float, 2>& jitter) {
    return AaDrawJitterCore(DecodedAaSource{d}, v, fixed, kind, a1, a2, a3, instances, jitter);
}
u32 VulkanFirstVertex(const Decoded& d, const Variant& v, u32 first) {
    if (!BaseVertexOn() || first == 0) {
        return first;
    }
    return VulkanFirstVertexOf(d.vs, v, first);
}

/// C8b: what Record read from the device context, read first: the same reads with the same SlotObject guards, on the same thread, and nothing between here and
/// the old use points writes the context or the objects read (pure reads moved earlier). `stages`: the stage slot objects too (a record-mode variant reads its
/// rows from the context instead; they are decoded for it only for the C8c reference record).
void DecodeFromContext(u64 ctx, const Variant& v, u32 kind, u64 a1, u64 a2, u64 a3, bool stages, Decoded& d) {
    d.Reset();
    d.ctx = ctx, d.kind = kind, d.a1 = a1, d.a2 = a2, d.a3 = a3;
    d.vs = Rd<u64>(ctx, CtxVertexShader);
    d.ps = Rd<u64>(ctx, CtxPixelShader);
    d.rtv_count = Rd<u32>(ctx, CtxRenderTargetCount);
    d.rtv = TargetViews(ctx);
    d.rtv0 = Rd<u64>(ctx, CtxRenderTargets);
    d.dsv = Rd<u64>(ctx, CtxDepthStencilView);
    d.rtv_hash = RtvHash(ctx);
    d.instances = std::max(Rd<u32>(ctx, 0x4724), 1u);
    d.index_view = Rd<u64>(ctx, 0x58);
    d.index_format = Rd<u32>(ctx, 0x60);
    d.index_type = Rd<u32>(ctx, 0x64);
    d.stages = stages;
    if (stages) {
        for (const Stage* st : {&v.vs, &v.ps}) {
            if (st == &v.ps && !v.has_ps) {
                continue;
            }
            StageObjects& so = d.stage[st->index & 1];
            for (const Source& src : st->buffers) { // (BindStage's buffer slot read)
                so.buffers.push_back(src.cls == Source::Class::Slot && src.kind != 4 ? SlotObject(ctx, st->index, src.kind, src.slot) : 0);
            }
            for (const Source& src : st->images) {
                so.images.push_back(src.cls == Source::Class::Slot && src.kind == 1 ? SlotObject(ctx, st->index, 1, src.slot) : 0);
            }
            for (const Source& src : st->samplers) {
                so.samplers.push_back(src.cls == Source::Class::Slot && src.kind == 2 ? SlotObject(ctx, st->index, 2, src.slot) : 0);
            }
        }
    }
    for (u32 i = 0; i < v.attributes.size(); ++i) {
        Core::NativeDraw::VertexElement e{};
        const bool found = v.attributes[i].cls == Source::Class::Slot && Nd::VertexElementOf(ctx, v.attributes[i].slot, e);
        d.vertex.push_back({found, e});
    }
}

/// C8b: a named object as SlotObject would take it from a slot (0: none, not a heap pointer, not aligned)
u64 GuardedObject(u64 object) {
    return object != 0 && IsHeapPointer(object) && (object & 7) == 0 ? object : 0;
}
/// C8b: the description's binding of a slot (null: not named); `slots` is sorted by (stage, kind, slot)
const SlotBinding* FindSlot(const DrawDesc& in, u32 stage, u32 kind, u32 slot) {
    if(binding_trial::particles && !slot_replay::path) {
        static thread_local slot_replay::Index index;
        const auto* hit=index.get(SlotsOf(in), {stage, kind, slot});
        if(binding_trial::verify) {
            ++binding_trial::hint_checked;
            const auto* expected=slot_replay::lookup(SlotsOf(in),{stage,kind,slot});
            if(expected!=hit){ ++binding_trial::hint_wrong; return expected; }
        }
        return hit;
    }
    return slot_replay::find(SlotsOf(in), {stage, kind, slot});
}
/// C8b: TargetViews' array of a description (slots past the count empty; slot 7: the target-7 object)
std::array<u64, 8> ViewsOf(const DrawDesc& in) {
    std::array<u64, 8> views{};
    for (u32 slot = 0; slot < 7; ++slot) {
        views[slot] = slot < in.rtv_count ? in.rtv[slot].object : 0;
    }
    views[7] = in.rtv[7].object;
    return views;
}
/// C8i: a stage with flat user data (the shader's own table walk over descriptor words; BindStage rebuilds them per draw)
bool FlatStage(const Stage& st) {
    return st.has_flat || (st.info && std::any_of(st.info->buffers.begin(), st.info->buffers.end(),
                                                  [](const auto& b) { return b.buffer_type == VkbShader::BufferType::Flatbuf; }));
}
/// C8i: every input of a stage's usage table, as the layout builder visits it: `fn(type, kind, slot)` with the slot kind (1 resource, 2 sampler, 3 constant
/// buffer, 4 unordered access) for a direct input and for each slot the engine's masks name of a table input (19, 21, 22, 25), else kind 0
template <typename Fn>
void ForEachFlatInput(const Stage& st, Fn&& fn) {
    const u64 shader = st.shader;
    const u64 gnm = shader != 0 ? Rd<u64>(shader, 0x120) : 0;
    if (gnm == 0) {
        return;
    }
    const u32 inputs_offset = st.index == 0 ? 0x28 : 0x3c;
    const u32 count = Rd<u8>(gnm, 3);
    for (u32 i = 0; i < count && i < 40; ++i) {
        const u64 e = gnm + inputs_offset + i * 4;
        const u32 type = Rd<u8>(e, 0);
        const u32 slot = Rd<u8>(e, 1);
        switch (type) {
        case 0: fn(type, 1u, slot); break;
        case 1: fn(type, 2u, slot); break;
        case 2: fn(type, 3u, slot); break;
        case 4: fn(type, 4u, slot); break;
        case 19:
        case 21:
        case 22:
        case 25: {
            const u32 limit = type == 19 ? 128u : type == 25 ? 8u : 16u;
            const u32 kind = type == 19 ? 1u : type == 21 ? 2u : type == 22 ? 3u : 4u;
            const std::array<u64, 2> used = Nd::UsedSlotsOf(shader, type);
            for (u32 s = 0; s < limit; ++s) {
                if (((used[s >> 6] >> (s & 63)) & 1) != 0) {
                    fn(type, kind, s);
                }
            }
            break;
        }
        default:
            fn(type, 0u, 0u);
            break;
        }
    }
}
/// C8i: the vertex buffer slot binding of a description (null: not named)
const VertexBinding* FindVertex(const DrawDesc& in, u32 slot) {
    for (u32 i = 0; i < static_cast<u32>(in.vertex_count) && i < in.vertex.size(); ++i) {
        if (in.vertex[i].slot == slot) {
            return &in.vertex[i];
        }
    }
    return nullptr;
}
/// C8i: whether the description names everything the flat layout of `st` reads (the slots of its direct inputs and of its tables' masks, with an entry that
/// may name no object: an empty slot; at stage 0 the fetch shader and every vertex buffer slot the input layout's elements use). False: `why` set.
bool FlatDescribable(const DrawDesc& in, const Stage& st, NativeWhy& why) {
    bool ok = true;
    ForEachFlatInput(st, [&](u32 type, u32 kind, u32 slot) {
        if (!ok) {
            return;
        }
        if (kind == 1 || kind == 2 || kind == 3) {
            if (FindSlot(in, st.index, kind, slot) == nullptr) {
                ok = false, why = NativeWhy::FlatSlotMissing;
            }
            return;
        }
        switch (type) {
        case 27: // the extended user data pointer: the builder's own table
            return;
        case 18:
            if (st.index != 0 || in.fetch == 0) {
                ok = false, why = NativeWhy::FlatInput;
            }
            return;
        case 23: {
            const u64 layout = st.index == 0 ? GuardedObject(in.input_layout) : 0;
            const u32 elements = layout != 0 ? Rd<u32>(layout, Core::NativeDraw::LayoutElementCount) : 0;
            if (layout == 0 || elements == 0 || elements > 32) {
                ok = false, why = NativeWhy::FlatInput;
                return;
            }
            for (u32 el = 0; el < elements && ok; ++el) {
                const u32 vertex_slot = Rd<u32>(layout + Core::NativeDraw::LayoutElements + el * Core::NativeDraw::LayoutElementStride, 8);
                if (FindVertex(in, vertex_slot) == nullptr) {
                    ok = false, why = NativeWhy::FlatSlotMissing;
                }
            }
            return;
        }
        default: // unordered access views in a graphics stage (no description slot), the global table (26), an unknown type
            ok = false, why = NativeWhy::FlatInput;
            return;
        }
    });
    return ok;
}
/// C8i: the description's answers to the layout builder for stage `stage`
struct FlatReaderSelf {
    const DrawDesc* in;
    u32 stage;
};
u64 FlatSlotWord(const void* self, u32 kind, u32 slot) {
    const auto& f = *static_cast<const FlatReaderSelf*>(self);
    const SlotBinding* s = kind <= 3 ? FindSlot(*f.in, f.stage, kind, slot) : nullptr;
    return s == nullptr ? 0 : kind == 3 ? s->cb.buffer.object : s->object.object;
}
u64 FlatFetch(const void* self) {
    return static_cast<const FlatReaderSelf*>(self)->in->fetch;
}
u64 FlatInputLayout(const void* self) {
    return static_cast<const FlatReaderSelf*>(self)->in->input_layout;
}
u64 FlatVertex(const void* self, u32 slot, u32 field) {
    const VertexBinding* b = FindVertex(*static_cast<const FlatReaderSelf*>(self)->in, slot);
    return b == nullptr ? 0 : field == 0 ? b->buffer.object : field == 1 ? b->stride : b->offset;
}
bool BuildFlatFromDesc(const DrawDesc& in, const Stage& st, Core::NativeDraw::UserLayout& out) {
    const FlatReaderSelf self{&in, st.index};
    Core::NativeDraw::SlotReader reader{};
    reader.slot = &FlatSlotWord, reader.fetch = &FlatFetch, reader.input_layout = &FlatInputLayout, reader.vertex = &FlatVertex, reader.self = &self;
    Nd::BuildUserLayoutFrom(reader, st.index, st.shader, st.index == 0 ? 0x28 : 0x3c, false, out);
    return out.unsupported_types == 0;
}
/// C8i: the canonical identity of a flat stage's user data, pointer-free: per input of its usage table, in order, the slot's object id (a direct input or a
/// table mask's slot), the fetch shader's code address, and per vertex table element the inputs its V# is made from (its slot, the buffer's id, stride,
/// offset, the element's format index and byte offset). A captured draw reads the context (as the builder does), a native one its description.
u64 FlatIdentity(const Decoded& d, const Stage& st) {
    const auto id_of = [](u64 object) -> u64 { return object != 0 && IsHeapPointer(object) ? Rd<u64>(object, 0x10) : 0; };
    const u64 ctx = d.ctx;
    const DrawDesc* in = d.native;
    u64 h = 0xcbf29ce484222325ull;
    const auto mix = [&](u64 w) { h = (h ^ w) * 0x100000001b3ull; };
    ForEachFlatInput(st, [&](u32 type, u32 kind, u32 slot) {
        mix(u64{type} << 32 | kind << 16 | slot);
        if (kind >= 1 && kind <= 3) {
            u64 object = 0;
            if (ctx != 0) {
                object = SlotObject(ctx, st.index, kind, slot);
            } else if (in != nullptr) {
                const SlotBinding* s = FindSlot(*in, st.index, kind, slot);
                object = s == nullptr ? 0 : GuardedObject(kind == 3 ? s->cb.buffer.object : s->object.object);
            }
            mix(id_of(object));
            return;
        }
        if (type == 18) {
            const u64 fetch = ctx != 0 ? (st.index == 0 && Rd<u64>(ctx, CtxVertexShader) != 0 ? Nd::FetchObjectOf(ctx, Rd<u64>(ctx, CtxVertexShader)) : 0)
                                       : in != nullptr && st.index == 0 ? in->fetch : 0;
            mix(fetch != 0 ? Rd<u64>(fetch, 0x30) : 0);
            return;
        }
        if (type == 23) {
            const u64 layout = st.index != 0 ? 0 : ctx != 0 ? Rd<u64>(ctx, CtxInputLayout) : in != nullptr ? GuardedObject(in->input_layout) : 0;
            const u32 elements = layout != 0 ? Rd<u32>(layout, Core::NativeDraw::LayoutElementCount) : 0;
            for (u32 el = 0; el < elements && el < 32; ++el) {
                const u64 element = layout + Core::NativeDraw::LayoutElements + el * Core::NativeDraw::LayoutElementStride;
                const u32 vertex_slot = Rd<u32>(element, 8);
                u64 buffer = 0;
                u32 stride = 0, offset = 0;
                if (ctx != 0) {
                    buffer = vertex_slot < 32 ? Rd<u64>(ctx, 0x70 + vertex_slot * 8) : 0;
                    if (buffer != 0) {
                        stride = Rd<u32>(ctx, 0x170 + vertex_slot * 4), offset = Rd<u32>(ctx, 0x1f0 + vertex_slot * 4);
                    }
                } else if (const VertexBinding* b = in != nullptr ? FindVertex(*in, vertex_slot) : nullptr; b != nullptr) {
                    buffer = b->buffer.object;
                    if (buffer != 0) {
                        stride = b->stride, offset = b->offset;
                    }
                }
                mix(vertex_slot), mix(id_of(buffer)), mix(u64{stride} << 32 | offset), mix(u64{Rd<u32>(element, 4)} << 32 | Rd<u32>(element, 12));
            }
        }
    });
    return h;
}
/// C8b: the same state from an explicit description (reads no context). False: a Source cannot be bound from it (`why` set). The constant spans point into
/// `in.constants`: `in` must outlive the use of `d`.
bool DecodeFromDesc(const DrawDesc& in, const Variant& v, Decoded& d, NativeWhy& why) {
    const ReadSite read_site{RS::Decode}; // r3g5 H1
    const auto refuse = [&](NativeWhy w) {
        why = w;
        return false;
    };
    d.Reset();
    d.native = &in;
    d.kind = in.kind;
    const PortDraw* const port = t_port != nullptr && t_port == in.port.get() ? t_port : nullptr; // r3g8/r3g9: what was decoded at publication
    if (in.kind == 2) {
        d.a1 = GuardedObject(in.args.object), d.a2 = in.args_offset, d.a3 = 0; // (Submit, kind 2: a1 the argument buffer object, a2 the offset)
    } else {
        d.a1 = in.count, d.a2 = in.first, d.a3 = in.kind == 0 ? static_cast<u64>(static_cast<u32>(in.base_vertex)) : 0;
    }
    if (in.kind == 0 || in.kind == 2) {
        d.index_view = GuardedObject(in.index.view.object), d.index_format = in.index.format, d.index_type = in.index.type;
        if (d.index_view == 0 || (in.kind == 2 && d.a1 == 0)) {
            return refuse(NativeWhy::SlotMissing);
        }
    }
    d.instances = std::max(in.instances, 1u);
    d.vs = in.vs.object, d.ps = in.ps.object;
    d.rtv_count = in.rtv_count;
    d.rtv = ViewsOf(in);
    d.rtv0 = d.rtv[0];
    d.dsv = in.dsv.object;
    std::array<u64, 8> raw = d.rtv;
    raw[7] = 0; // (RtvHash reads the eighth render target word, not the target-7 object; a native draw has none)
    d.rtv_hash = RtvHashOf(in.rtv_count, raw);
    d.stages = true;
    for (const Stage* st : {&v.vs, &v.ps}) {
        if (st == &v.ps && !v.has_ps) {
            continue;
        }
        StageObjects& so = d.stage[st->index & 1];
        for (const Source& src : st->buffers) {
            u64 object = 0;
            std::span<const u8> owned{};
            u64 owned_hash = 0;
            if (src.cls == Source::Class::Slot) {
                if (src.kind == 4) {
                    return refuse(NativeWhy::Unsupported); // an unordered access view in a graphics stage (a captured draw is skipped for it)
                }
                const SlotBinding* s = FindSlot(in, st->index, src.kind, src.slot);
                if (s == nullptr) {
                    return refuse(NativeWhy::SlotMissing);
                }
                if (src.kind == 3) {
                    if (s->cb.kind == ConstRange::Kind::Owned) {
                        if (s->cb.size == 0 || static_cast<u64>(s->cb.offset) + s->cb.size > in.constants.size()) {
                            return refuse(NativeWhy::Unsupported);
                        }
                        owned = std::span<const u8>{in.constants.data() + s->cb.offset, s->cb.size};
                    } else if (s->cb.kind == ConstRange::Kind::Shared) { // r3g7: the shared immutable block, its hash known
                        if (!s->cb.block || s->cb.block->bytes.empty() || s->cb.block->hash == 0) {
                            return refuse(NativeWhy::Unsupported);
                        }
                        owned = std::span<const u8>{s->cb.block->bytes};
                        owned_hash = s->cb.block->hash;
                        c_shared_blocks_bound.fetch_add(1, std::memory_order_relaxed);
                    } else if (s->cb.kind == ConstRange::Kind::Engine) {
                        object = GuardedObject(s->cb.buffer.object);
                        if (object == 0) {
                            return refuse(NativeWhy::SlotMissing);
                        }
                        ++d.engine_cbs; // L2: still the engine's renamed memory
                    } else {
                        return refuse(NativeWhy::SlotMissing);
                    }
                } else {
                    object = GuardedObject(s->object.object);
                    if (object == 0) {
                        return refuse(NativeWhy::SlotMissing);
                    }
                }
            } else if (src.cls != Source::Class::ProgramConstant && src.cls != Source::Class::Special) {
                return refuse(NativeWhy::Unsupported); // (unmapped: a captured draw is skipped for it)
            }
            so.buffers.push_back(object);
            so.owned.push_back(owned);
            so.owned_hash.push_back(owned_hash);
        }
        for (const Source& src : st->images) {
            if (src.cls != Source::Class::Slot || src.kind != 1) {
                return refuse(NativeWhy::Unsupported);
            }
            const SlotBinding* s = FindSlot(in, st->index, 1, src.slot);
            const u64 object = s != nullptr ? GuardedObject(s->object.object) : 0;
            if (object == 0) {
                return refuse(NativeWhy::SlotMissing);
            }
            so.images.push_back(object);
        }
        for (u32 i = 0; i < st->samplers.size(); ++i) {
            const Source& src = st->samplers[i];
            if (i < st->constant_samplers.size() && st->constant_samplers[i]) { // the shader's own S#: no slot
                so.samplers.push_back(0);
                continue;
            }
            if (src.cls != Source::Class::Slot || src.kind != 2) {
                return refuse(NativeWhy::Unsupported);
            }
            const SlotBinding* s = FindSlot(in, st->index, 2, src.slot);
            const u64 object = s != nullptr ? GuardedObject(s->object.object) : 0;
            if (object == 0) {
                return refuse(NativeWhy::SlotMissing);
            }
            so.samplers.push_back(object);
        }
    }
    if (!v.attributes.empty()) { // C8c (P-A6): each fetch attribute's element as VertexElementOf would read it, from the description's table
        std::array<Core::NativeDraw::VertexSlot, 2> table{};
        for (u32 i = 0; i < static_cast<u32>(in.vertex_count); ++i) {
            table[i] = {.slot = in.vertex[i].slot, .buffer = GuardedObject(in.vertex[i].buffer.object), .offset = in.vertex[i].offset, .stride = in.vertex[i].stride};
        }
        const u64 layout = GuardedObject(in.input_layout);
        for (u32 i = 0; i < v.attributes.size(); ++i) {
            Core::NativeDraw::VertexElement e{};
            const bool found = port != nullptr ? port->elements != nullptr && i < port->elements->size() && (e = (*port->elements)[i], true)
                                               : v.attributes[i].cls == Source::Class::Slot && layout != 0 &&
                                                     Nd::VertexElementFrom(layout, v.attributes[i].slot, table.data(), in.vertex_count, e);
            if (!found) {
                return refuse(NativeWhy::SlotMissing); // (a captured draw is skipped for it)
            }
            d.vertex.push_back({true, e});
        }
    }
    for (const Stage* st : {&v.vs, &v.ps}) { // C8i: a flat stage's layout is built from the description at the bind (BindStage): all it reads named
        if (port != nullptr && port->flat[st->index & 1]) {
            continue; // r3g9: checked and built at publication
        }
        if ((st != &v.ps || v.has_ps) && FlatStage(*st) && !FlatDescribable(in, *st, why)) {
            return false;
        }
    }
    for (const SlotBinding& s : SlotsOf(in)) { // the AA jitter: the pixel stage's shader resource slots, by slot
        if (s.stage == 1 && s.kind == 1) {
            d.srv.push_back({s.slot, GuardedObject(s.object.object)});
        }
    }
    return true;
}

/// C8c: the canonical record of a decoded draw (section 10 of native plan/c8/c8b-vkb-typed-entry.md), built before anything is resolved. It reads engine
/// objects and constant bytes and resolves nothing. Content only: identity fields of `r` are the caller's. A constant buffer binding carries its size only (its
/// bytes go to the constants: ring placement and the renamed object never enter the record, so owned and engine bytes compare).
thread_local std::vector<u8> t_canonical_bytes;
void Canonical(const Decoded& d, const Variant& v, const VkbVulkan::FixedState& fixed, u64 variant_key, const std::array<u64, 24>& fixed_key, Core::C8::DrawRecord& r) {
    using Core::C8::BindKind;
    r.vs = v.vs.info ? v.vs.info->pgm_hash : 0ull;
    r.ps = v.has_ps && v.ps.info ? v.ps.info->pgm_hash : 0ull;
    std::array<u32, 56> w{};
    const bool indirect = d.kind == 2; // C8c: a1 is the argument buffer object (named by id below, not by pointer); the instance count is in the arguments
    w[0] = d.kind;
    w[1] = indirect ? 0u : static_cast<u32>(d.a1);
    w[2] = static_cast<u32>(d.a2);
    w[3] = d.kind == 0 ? static_cast<u32>(d.a3) : 0u; // C8c: only an indexed draw has a third argument (its base vertex); a captured auto draw's a3 is whatever
                                                       // the caller's register held (DrawAuto takes two), which Submit never reads for kind 1
    w[4] = indirect ? 0u : d.instances;
    w[5] = d.rtv_count;
    w[6] = static_cast<u32>(variant_key);
    w[7] = static_cast<u32>(variant_key >> 32);
    for (u32 k = 0; k < 24; ++k) {
        const u64 word = k == 0 || k == 2 || k == 4 ? 0 : fixed_key[k]; // (the state objects' pointers; their ids stay)
        w[8 + k * 2] = static_cast<u32>(word);
        w[9 + k * 2] = static_cast<u32>(word >> 32);
    }
    r.SetState(w.data(), static_cast<u32>(w.size()));
    r.state_hash = Core::C8::Hash64(&fixed, sizeof(fixed)); // (interned: equal key words give the same object, so the same bytes)
    r.binding_count = 0;
    r.overflow = false;
    const auto id_of = [](u64 object) -> u64 { return object != 0 ? Rd<u64>(object, 0x10) : 0; };
    const auto gen_of = [](u64 object) -> u64 { // r3g10: a port draw's generations as copied at publication (not the live table)
        if (object == 0) {
            return 0;
        }
        if (const PortObject* o = PortFind(object); o != nullptr) {
            return o->gen;
        }
        return Core::Vkb::ObjectPointerGen(object);
    };
    const auto add = [&](u32 slot, BindKind kind, u64 handle, u64 generation, u64 offset, u64 size) {
        (void)r.AddBinding(Core::C8::Binding{static_cast<u16>(slot), static_cast<u8>(kind), handle, generation, offset, size}); // (past MaxBindings: overflow)
    };
    for (u32 cb = 0; cb < std::min<u32>(d.rtv_count, 7); ++cb) {
        if (d.rtv[cb] != 0) {
            add(cb, BindKind::ColorTarget, id_of(d.rtv[cb]), gen_of(d.rtv[cb]), 0, 0);
        }
    }
    if (d.rtv[7] != 0) {
        add(7, BindKind::ColorTarget, id_of(d.rtv[7]), gen_of(d.rtv[7]), 0, 0);
    }
    if (d.dsv != 0) {
        add(0, BindKind::DepthTarget, id_of(d.dsv), gen_of(d.dsv), 0, 0);
    }
    if (d.kind == 0 || d.kind == 2) { // C8c: the index view (offset: format << 8 | type), the indirect arguments (their offset, 20 bytes)
        add(0, BindKind::IndexBuffer, id_of(d.index_view), gen_of(d.index_view), static_cast<u64>(d.index_format) << 8 | d.index_type, 0);
    }
    if (indirect) {
        add(0, BindKind::Other, id_of(d.a1), gen_of(d.a1), static_cast<u32>(d.a2), 20);
    }
    for (u32 i = 0; i < d.vertex.size(); ++i) { // C8c (P-A6): each fetch attribute's element (size: stride << 32 | data format << 8 | number format)
        const auto& [found, e] = d.vertex[i];
        add(i, BindKind::VertexBuffer, found ? id_of(e.buffer) : 0, found ? gen_of(e.buffer) : 0, found ? e.start : 0,
            found ? (static_cast<u64>(e.stride) << 32 | static_cast<u64>(e.data_format) << 8 | e.num_format) : 0);
    }
    std::vector<u8>& bytes = t_canonical_bytes;
    bytes.clear();
    for (const Stage* st : {&v.ps, &v.vs}) {
        if (!d.stages || (st == &v.ps && !v.has_ps)) {
            continue;
        }
        const StageObjects& so = d.stage[st->index & 1];
        const u32 base = (st->index & 1) << 8;
        for (u32 i = 0; i < st->buffers.size(); ++i) {
            const Source& src = st->buffers[i];
            if (src.cls == Source::Class::Special && st->info && i < st->info->buffers.size() &&
                st->info->buffers[i].buffer_type == VkbShader::BufferType::Flatbuf) { // C8i: the flat user data by what it is built from (pointer-free)
                add(0x800 | (st->index & 1), BindKind::Other, FlatIdentity(d, *st), 0, 0, 0);
                continue;
            }
            if (src.cls != Source::Class::Slot) {
                continue; // (program constants and special buffers: the variant's own, equal by its key)
            }
            const u64 object = i < so.buffers.size() ? so.buffers[i] : 0;
            if (src.kind == 3) {
                const std::span<const u8> owned = i < so.owned.size() ? so.owned[i] : std::span<const u8>{};
                const u8* data = nullptr;
                u32 size = 0;
                if (!owned.empty()) {
                    data = owned.data(), size = static_cast<u32>(owned.size());
                } else if (object != 0) { // where the engine renamed it (BindStage's address and size)
                    const u64 address = static_cast<u64>(Rd<u32>(object, 0x60)) | static_cast<u64>(Rd<u32>(object, 0x64) & 0xffu) << 32;
                    const u32 n = Rd<u32>(object, 0x180);
                    if (address != 0 && n != 0 && n <= 65536) {
                        Core::C8::Reads::Note(address, Core::C8::Reads::Reader::GraphicsRaw); // r3g5 H1: the engine's constant bytes (one note per window)
                        data = reinterpret_cast<const u8*>(address), size = n;
                    }
                }
                add(base | src.slot, BindKind::UniformBuffer, 0, 0, 0, size);
                const size_t at = bytes.size();
                bytes.resize(at + sizeof(u32) + size);
                std::memcpy(bytes.data() + at, &size, sizeof(u32));
                if (size != 0) {
                    std::memcpy(bytes.data() + at + sizeof(u32), data, size);
                }
                continue;
            }
            u64 offset = 0, size = 0;
            if (object != 0 && (Rd<u32>(object, 0x44) == 1 || Rd<u32>(object, 0x44) == 0xb)) { // a buffer view: its range of its buffer
                const u64 buffer = Rd<u64>(object, 0x30);
                const u64 buffer_bytes = buffer != 0 ? Rd<u32>(buffer, 0x180) : 0;
                size = buffer_bytes;
                ViewRangeP(object, true, buffer, buffer_bytes, offset, size);
            }
            add(base | src.slot, BindKind::StorageBuffer, id_of(object), gen_of(object), offset, size);
        }
        for (u32 i = 0; i < st->images.size(); ++i) {
            const u64 object = i < so.images.size() ? so.images[i] : 0;
            add(base | st->images[i].slot, BindKind::Texture, id_of(object), gen_of(object), 0, 0);
        }
        for (u32 i = 0; i < st->samplers.size(); ++i) {
            if (i < st->constant_samplers.size() && st->constant_samplers[i]) {
                add(base | st->samplers[i].slot, BindKind::Sampler, static_cast<u64>(st->constant_ids[i]) | 1ull << 63, 0, 0, 0);
                continue;
            }
            const u64 object = i < so.samplers.size() ? so.samplers[i] : 0;
            add(base | st->samplers[i].slot, BindKind::Sampler, id_of(object), gen_of(object), 0, 0);
        }
    }
    r.SetConstants(bytes.data(), static_cast<u32>(bytes.size()));
    r.args = indirect ? Core::C8::DrawArgs{0, 0, static_cast<u32>(d.a2)} : Core::C8::DrawArgs{static_cast<u32>(d.a1), d.instances, static_cast<u32>(d.a2)};
}
/// C8c verify: the captured draw's canonical record into `sink` (its fixed key words and variant key computed again from the context: pure reads, the same
/// interned state). False: nothing appended.
bool ReferenceRecord(u64 ctx, const Decoded& d, const Variant& v, const VkbVulkan::FixedState& fixed, Core::C8::PassRecord& sink) {
    std::array<u64, 24> key{};
    const VkbVulkan::FixedState* again = Nd::FixedStateOf(ctx, &key);
    const u64 variant_key = VariantKey(ctx, d.vs, d.ps, Nd::FetchObjectOf(ctx, d.vs), &fixed, d.kind == 2);
    if (again != &fixed) {
        sink.unresolved = true; // (cannot happen while the context is unchanged since the draw's own lookup)
    }
    Canonical(d, v, fixed, variant_key, key, sink.AddDraw());
    c_native_reference_records.fetch_add(1, std::memory_order_relaxed);
    return true;
}

/// C8c (P-A2): the reference record of a captured draw. A record-mode twin is canonicalized through the plain variant of the same key (the variant a native
/// draw uses: equal Source lists on both sides), decoded again for it into its own Decoded (the twin's decode stays the one Submit reads). The graphics mutex
/// is held (Record's callers). Without a plain variant the twin itself is used (its Source lists may differ: a mismatch, never a false match).
thread_local Decoded t_reference_decoded;
bool ReferenceRecordOf(u64 ctx, const Variant& v, const VkbVulkan::FixedState& fixed, u32 kind, u64 a1, u64 a2, u64 a3, Core::C8::PassRecord& sink) {
    if (v.record) {
        const u64 vs = Rd<u64>(ctx, CtxVertexShader), ps = Rd<u64>(ctx, CtxPixelShader);
        const auto it = variants.find(VariantKey(ctx, vs, ps, Nd::FetchObjectOf(ctx, vs), &fixed, kind == 2));
        if (it != variants.end() && it->second && it->second->ok && !it->second->record) {
            DecodeFromContext(ctx, *it->second, kind, a1, a2, a3, true, t_reference_decoded);
            return ReferenceRecord(ctx, t_reference_decoded, *it->second, fixed, sink);
        }
    }
    return ReferenceRecord(ctx, t_decoded, v, fixed, sink);
}

/// C8b: the old body of Record: resolves, publishes and enqueues the decoded draw (captured or native). It reads the device context only in the debug tools
/// (`d.ctx` set) and for a record-mode variant's rows. False: the draw was dropped (each reason counted as before); every early return of the old body is here.
bool Submit(const Decoded& d, Variant& v, const VkbVulkan::FixedState& fixed, bool particle_row=false) {
    const ReadSite read_site{RS::Submit}; // r3g5 H1
    const u32 kind = d.kind;
    const u64 a1 = d.a1, a2 = d.a2, a3 = d.a3;
    Core::TestDelay::XtickTag(v.ps.info != nullptr ? v.ps.info->pgm_hash : 0); // stage 2 cross-tick probe
    if (Core::TestDelay::TwinCensusOn()) [[unlikely]] { // stage 2 census per pass
        Core::TestDelay::TwinPass(d.dsv, d.rtv0);
    }
    if (Core::Vkb::FillReadersOn() || Core::Vkb::R3dTraceSize() != 0) {
        Core::Vkb::CensusTag((v.has_ps && v.ps.info ? v.ps.info->pgm_hash : 0x10000000000ull) | (v.vs.info ? u64{v.vs.info->pgm_hash} << 32 : 0)); // note 49 census: a draw, its pixel shader (debug R3d trace: vertex shader above)
    }
    // note 41, test only: TLG_VKB_TEST_SKIP_DRAW_PS=hex,hex,... skips the draws of those pixel shaders (visual bisect; the picture is wrong)
    static const std::vector<u64> skip_ps = [] {
        std::vector<u64> out;
        if (const char* e = std::getenv("TLG_VKB_TEST_SKIP_DRAW_PS")) {
            for (const char* p = e; *p != 0;) {
                char* end = nullptr;
                const u64 h = std::strtoull(p, &end, 16);
                if (end == p) {
                    break;
                }
                out.push_back(h);
                p = *end == ',' ? end + 1 : end;
            }
        }
        return out;
    }();
    if (!skip_ps.empty() && v.has_ps && v.ps.info && std::find(skip_ps.begin(), skip_ps.end(), v.ps.info->pgm_hash) != skip_ps.end()) {
        return SubmitFail(SubmitWhy::SkipPs);
    }
    const u64 t0 = TimesOn() ? NowNs() : 0; // note 60: no clock reads per draw with the timers off
    // views the engine made through a path its view-creation hooks do not see are noted at their first use (their description is kept at + 0x40)
    // R2b part 2b: a view id seen with a format is never checked again on this thread (ids are never reused); the check itself stays here (it reads the engine view)
    thread_local std::array<u64, 1024> known_views{};
    // issue 82 point 2: this draw's target set against the one of the last draw on this thread (the epoch is read before any lookup: a change during them marks it stale)
    thread_local TargetMemo t_targets;
    const bool target_memo = TargetMemoOn() && !LateImagesOn() && !Core::Vkb::ContractCensusOn();
    TargetSet target_key{};
    bool targets_reused = false, targets_keep = target_memo;
    if (target_memo) {
        target_key.epoch = Core::Vkb::ViewEpoch();
        const auto& targets = d.rtv;
        target_key.color_count = std::min<u32>(v.key.num_color_attachments, 8);
        target_key.mrt_mask = v.key.mrt_mask;
        for (u32 cb = 0; cb < target_key.color_count; ++cb) {
            target_key.ids[cb] = targets[cb] != 0 ? Rd<u64>(targets[cb], 0x10) : 0;
            target_key.formats[cb] = v.color_formats[cb];
        }
        const u64 dsv = d.dsv;
        target_key.depth_id = dsv != 0 ? Rd<u64>(dsv, 0x10) : 0;
        target_key.depth = v.key.z_format != Core::NativeTarget::DepthTarget::ZFormat::Invalid;
        target_key.stencil = v.key.stencil_format != Core::NativeTarget::DepthTarget::StencilFormat::Invalid;
        targets_reused = target_key == t_targets.key;
        (targets_reused ? c_target_memo_hits : c_target_memo_misses).fetch_add(1, std::memory_order_relaxed);
    }
    const auto view_known = [](u64 id) {
        if (!LateImagesOn()) {
            return false;
        }
        u64& slot = known_views[(id * 0x9e3779b97f4a7c15ull) >> 54];
        if (slot == id) {
            return true;
        }
        if (Core::Vkb::ViewFormat(id) == vk::Format::eUndefined) {
            return false;
        }
        slot = id;
        return true;
    };
    if (!targets_reused) { // issue 82: a reused target set had every view known at the last draw, and none has gone since (the epoch)
        const auto& targets = d.rtv;
        for (u32 cb = 0; cb < v.key.num_color_attachments; ++cb) {
            if (targets[cb] != 0 && !view_known(Rd<u64>(targets[cb], 0x10)) && Core::Vkb::ViewFormat(Rd<u64>(targets[cb], 0x10)) == vk::Format::eUndefined) {
                Core::NativeDevice::NoteView(Core::NativeDevice::Kind::RenderTargetView, targets[cb], targets[cb] + 0x40);
                c_late_views.fetch_add(1, std::memory_order_relaxed);
                targets_keep = false; // noted just now: the next draw checks again
            }
        }
        if (const u64 dsv = d.dsv; dsv != 0 && !view_known(Rd<u64>(dsv, 0x10)) && Core::Vkb::ViewFormat(Rd<u64>(dsv, 0x10)) == vk::Format::eUndefined) {
            Core::NativeDevice::NoteView(Core::NativeDevice::Kind::DepthStencilView, dsv, dsv + 0x40);
            c_late_views.fetch_add(1, std::memory_order_relaxed);
            targets_keep = false;
        }
    }
    u64 ph = TimesOn() ? NowNs() : 0;
    const auto phase = [&](u32 i) { if (!TimesOn()) { return; } const u64 n = NowNs(); c_phase_ns[i].fetch_add(n - ph, std::memory_order_relaxed); ph = n; };
    const vk::CommandBuffer cmd{}; // V4g: resolved here; its commands are recorded by the recording thread (the job below)
    // the attachments, in the pipeline's formats (their images move to the general layout here, before the pass)
    std::unique_ptr<DrawJob> job{new DrawJob}; // A4 (note 48): the draw's record, filled in place
    Stream::Pass& pass = job->pass;
    auto& attachment_uses = job->attachment_uses; // V4d: written by the pass
    auto& uses = job->uses;                       // V4d: read by this draw
    pass.color_count = v.key.num_color_attachments;
    u32 width = ~0u, height = ~0u, layers = ~0u;
    const auto& views = d.rtv;
    const bool late_images = LateImagesOn(); // R2b part 2b: the targets by view id, resolved later
    if (late_images) {
        for (u32 cb = 0; cb < pass.color_count; ++cb) {
            if ((v.key.mrt_mask & (1u << cb)) == 0 || v.color_formats[cb] == vk::Format::eUndefined || views[cb] == 0) {
                continue;
            }
            job->late_targets.push_back({.view_id = Rd<u64>(views[cb], 0x10), .format = v.color_formats[cb], .cb = static_cast<u8>(cb)});
        }
        if (v.key.z_format != Core::NativeTarget::DepthTarget::ZFormat::Invalid) {
            const u64 dsv = d.dsv;
            if (dsv == 0) {
                c_skip_depth.fetch_add(1, std::memory_order_relaxed);
                return SubmitFail(SubmitWhy::LateDepth);
            }
            job->late_targets.push_back({.view_id = Rd<u64>(dsv, 0x10), .format = vk::Format::eUndefined, .cb = 0xff});
            job->want_stencil = v.key.stencil_format != Core::NativeTarget::DepthTarget::StencilFormat::Invalid;
        }
        if (job->late_targets.empty()) {
            c_skip_no_attachment.fetch_add(1, std::memory_order_relaxed);
            return SubmitFail(SubmitWhy::LateNoAttachment);
        }
        width = height = layers = 0; // set by the resolver
    }
    if (Core::Vkb::ContractCensusOn() && d.ctx != 0) { // api-contract.md C17 (debug): domain / hull / geometry shader slots (ctx + 0x4678 / 0x4680 / 0x4688), topology >= 10 (patches)
        const u64 ctx = d.ctx;
        const u64 ds = Rd<u64>(ctx, 0x4678), hs = Rd<u64>(ctx, 0x4680), gs = Rd<u64>(ctx, 0x4688);
        const u32 topology = Rd<u32>(ctx, 0x4480);
        if (ds != 0 || hs != 0 || gs != 0 || topology >= 10) {
            Core::Vkb::ContractNote(fmt::format("C17 draw with stages ds {} hs {} gs {}, topology {}", ds != 0, hs != 0, gs != 0, topology));
        }
    }
    if (Core::Vkb::ContractCensusOn() && d.ctx != 0 && Rd<u64>(d.ctx, CtxTarget7) != 0) { // api-contract.md C10 (debug): the target-7 mode (the Pro's ID buffer, note 10)
        const u64 ctx = d.ctx;
        const auto describe = [](u64 view) -> std::string {
            const u64 resource = view != 0 ? Rd<u64>(view, 0x30) : 0;
            return resource == 0 ? std::string("none") : fmt::format("{}x{} dxgi {}", Rd<u32>(resource, 0x180), Rd<u32>(resource, 0x184), Rd<u32>(resource, 0x190));
        };
        const u64 t7 = Rd<u64>(ctx, CtxTarget7);
        const u64 t7_resource = Rd<u64>(t7, 0x30);
        Core::Vkb::ContractTarget7(t7_resource != 0 ? Rd<u64>(t7_resource, 0x10) : 0,
                                   fmt::format("C10 draw in target-7 mode: target 7 {}, target 0 {}, pixel shader writes target 7 {}, uconfig gradient mode {}", describe(t7),
                                               describe(Rd<u64>(ctx, 0x4488)), (v.key.mrt_mask >> 7) & 1, Rd<u8>(ctx, 0x44c8)));
    }
    if (targets_reused) { // issue 82 point 2: the last draw's attachments (same views, formats and slots; nothing gone since)
        pass.colors = t_targets.colors;
        pass.depth = t_targets.depth;
        pass.depth_has_stencil = t_targets.depth_has_stencil;
        attachment_uses = t_targets.uses;
        width = t_targets.width, height = t_targets.height, layers = t_targets.layers;
    }
    for (u32 cb = 0; !late_images && !targets_reused && cb < pass.color_count; ++cb) {
        if ((v.key.mrt_mask & (1u << cb)) == 0 || v.color_formats[cb] == vk::Format::eUndefined || views[cb] == 0) {
            continue;
        }
        Core::Vkb::Attachment a;
        if (!Core::Vkb::AttachmentFor(Rd<u64>(views[cb], 0x10), v.color_formats[cb], cmd, a)) {
            static std::atomic<u32> logged{0};
            if (logged.fetch_add(1, std::memory_order_relaxed) < 12) {
                const u64 view = views[cb];
                const u64 resource = Rd<u64>(view, 0x30);
                LOG_WARNING(Render_Vulkan, "vkb draw: no attachment for target slot {}: view id {} tag {} kind {:#x} desc {:#x} {:#x}; resource {:#x} id {} kind {} {}x{} format {} bind {:#x} memory {:#x}",
                            cb, Rd<u64>(view, 0x10), Rd<u32>(view, 0x18), Rd<u32>(view, 0x44), Rd<u32>(view, 0x40), Rd<u32>(view, 0x48), resource,
                            resource ? Rd<u64>(resource, 0x10) : 0, resource ? Rd<u32>(resource, 0x124) : 0, resource ? Rd<u32>(resource, 0x180) : 0,
                            resource ? Rd<u32>(resource, 0x184) : 0, resource ? Rd<u32>(resource, 0x190) : 0, resource ? Rd<u32>(resource, 0x1a0) : 0,
                            resource ? Rd<u64>(resource, 0x30) : 0);
            }
            c_skip_target.fetch_add(1, std::memory_order_relaxed);
            return SubmitFail(SubmitWhy::Target);
        }
        if (Core::Vkb::ContractCensusOn()) { // api-contract.md V7 (debug): the RTV's DXGI sRGB-ness (29, 91, 93; 90 / 92 typeless map to sRGB in the engine table) against our attachment format
            const u32 dxgi = Rd<u32>(views[cb], 0x40);
            const bool engine_srgb = dxgi == 29 || dxgi == 91 || dxgi == 93 || dxgi == 90 || dxgi == 92;
            const bool ours_srgb = vk::to_string(v.color_formats[cb]).find("Srgb") != std::string::npos;
            Core::Vkb::ContractNote(fmt::format("V7 render target dxgi {} -> {} ({})", dxgi, vk::to_string(v.color_formats[cb]), engine_srgb == ours_srgb ? "same sRGB-ness" : "sRGB DIFFERS"));
        }
        pass.colors[cb] = a.view;
        attachment_uses.push_back(Stream::ImageUse(a.image, true));
        width = std::min(width, a.extent.width), height = std::min(height, a.extent.height), layers = std::min(layers, a.layers);
    }
    if (!late_images && !targets_reused && v.key.z_format != Core::NativeTarget::DepthTarget::ZFormat::Invalid) {
        const u64 dsv = d.dsv;
        Core::Vkb::Attachment a;
        if (dsv == 0 || !Core::Vkb::AttachmentFor(Rd<u64>(dsv, 0x10), vk::Format::eUndefined, cmd, a)) {
            c_skip_depth.fetch_add(1, std::memory_order_relaxed);
            return SubmitFail(SubmitWhy::Depth);
        }
        pass.depth = a.view;
        attachment_uses.push_back(Stream::ImageUse(a.image, true));
        pass.depth_has_stencil = a.has_stencil && v.key.stencil_format != Core::NativeTarget::DepthTarget::StencilFormat::Invalid;
        width = std::min(width, a.extent.width), height = std::min(height, a.extent.height), layers = std::min(layers, a.layers);
    }
    if (width == ~0u) {
        c_skip_no_attachment.fetch_add(1, std::memory_order_relaxed);
        return SubmitFail(SubmitWhy::NoAttachment);
    }
#if defined(__clang__)
    pass.extent = {width, height};
#else // GCC: {..} also matches operator=(VkExtent2D const&) and is ambiguous
    pass.extent = vk::Extent2D{width, height};
#endif
    pass.layers = layers;
    if (targets_keep && !targets_reused) { // issue 82: found in full; kept for the next draw on this thread
        t_targets.key = target_key;
        t_targets.colors = pass.colors;
        t_targets.depth = pass.depth;
        t_targets.depth_has_stencil = pass.depth_has_stencil;
        t_targets.uses = attachment_uses;
        t_targets.width = width, t_targets.height = height, t_targets.layers = layers;
    }
    phase(0);
    // the resources of both stages, pixel first (the pipeline layout's order)
    VkbShader::PushData& push = job->push;
    push.xoffset = fixed.transform.x_offset;
    push.xscale = fixed.transform.x_scale;
    push.yoffset = fixed.transform.y_offset;
    push.yscale = fixed.transform.y_scale;
    Bound& b = job->b;
    Ranges& ranges = job->ranges;
    u32 buffer_index = 0;
    LateList* const late = ResolveOnRecorder() && !(v.record && BatchOn()) ? &job->late : nullptr; // R2b (note 64); R3b: a batched draw's index buffer is found now
    LateImages* const late_imgs = late_images ? &job->late_images : nullptr; // R2b part 2b
    // issue 42: the draw's sampler look (the anisotropy setting; the scene texture bias for a scene material pass while the AA runs)
    const Core::Vkb::Aa::SamplerLook look = Core::Vkb::Aa::LookFor(v.key.mrt_mask);
    const bool dc = t_depth_pass && DepthCensusOn();
    const u64 dc_b0 = dc ? NowNs() : 0;
    const u64 dc_c0 = t_dc_copies;
    if (v.record) {
        t_row_look = look;
        // R3: the draw's row in the host ring (the row table); the shaders read every resource through it
        const Stream::Slice slice = RowSlice(std::max<u32>(v.row_dwords, 1) * 4);
        u32* row = reinterpret_cast<u32*>(slice.data);
        // C8d (P-A5): a native draw has a record-mode variant only through the native lean row: its row from the decoded objects (every hazard pushed)
        const u64 native_serial = d.ctx == 0 ? NativeRowSerial() : 0;
        const bool built = d.ctx != 0 ? (!v.has_ps || BuildRow(d.ctx, v.ps, row, uses)) && BuildRow(d.ctx, v.vs, row, uses)
                                      : d.native != nullptr && (NativeLeanOn() || particle_row) && (!v.has_ps || NativeRow(d, v.ps, row, uses, native_serial)) &&
                                            NativeRow(d, v.vs, row, uses, native_serial);
        if (!built) {
            c_rec_row_fail.fetch_add(1, std::memory_order_relaxed);
            t_row_failed = true; // the caller draws it the plain way
            return SubmitFail(SubmitWhy::RecordRow);
        }
        push.buf_offsets.fill(0);
        push.row_base = static_cast<u32>(slice.offset / 4);
        job->record = true;
        c_rec_draws.fetch_add(1, std::memory_order_relaxed);
    } else {
    // the HDR output pass with an upscale session: its images are mapped for RunUpscaleHdr (never with late images: those are found later)
    job->hdr_out = v.hdr_out && late_imgs == nullptr && Core::Vkb::Aa::UpscaleSession();
    struct MapScope {
        explicit MapScope(std::vector<std::pair<u32, VkImage>>* m) { t_image_map = m; }
        ~MapScope() { t_image_map = nullptr; }
    } map_scope{job->hdr_out ? &job->image_map : nullptr};
    if (v.has_ps && !BindStage(d, v.ps, cmd, push, buffer_index, b, ranges, uses, late, late_imgs, look)) {
        return false;
    }
    if (!BindStage(d, v.vs, cmd, push, buffer_index, b, ranges, uses, late, late_imgs, look)) {
        return false;
    }
    }
    if (dc) {
        c_dc_bind_ns.fetch_add(NowNs() - dc_b0, std::memory_order_relaxed);
        c_dc_copies.fetch_add(t_dc_copies - dc_c0, std::memory_order_relaxed);
    }
    phase(1);
    // the vertex inputs: each fetch attribute from its element of the input layout
    auto& input_bindings = job->input_bindings;
    auto& input_attributes = job->input_attributes;
    auto& vertex_buffers = job->vertex_buffers;
    auto& vertex_offsets = job->vertex_offsets;
    auto& vertex_sizes = job->vertex_sizes; // V4h: in place (staged), 0 on a device copy
    using InstanceIdType = VkbShader::Gcn::VertexAttribute::InstanceIdType;
    for (u32 i = 0; i < v.attributes.size(); ++i) {
        const auto& attribute = v.fetch.attributes[i];
        Core::NativeDraw::VertexElement e;
        Core::Vkb::BufferWindow w;
        bool vertex_late = false;
        const bool have = i < d.vertex.size() && d.vertex[i].first; // C8b: VertexElementOf at the decode (a pure read: the same answer as here)
        if (have) {
            e = d.vertex[i].second;
        }
        if (late != nullptr && have && e.bytes > attribute.inst_offset) {
            // R2b: the frame ring now, any other buffer by the recording thread
            const u64 size = e.bytes - attribute.inst_offset;
            if (e.buffer != 0) {
                const u64 memory = Rd<u64>(e.buffer, 0x30), offset = e.start + attribute.inst_offset;
                if (!Core::Vkb::BufferInRing(memory + offset, size, w)) {
                    late->push_back({.object = e.buffer, .id = Rd<u64>(e.buffer, 0x10), .memory = memory, .bytes = Rd<u32>(e.buffer, 0x180), .offset = offset, .size = size,
                                     .slot = static_cast<u16>(i), .what = LateBuffer::Vertex});
                    vertex_late = true;
                }
            } else {
                late->push_back({.offset = e.address + attribute.inst_offset, .size = size, .slot = static_cast<u16>(i), .what = LateBuffer::Vertex});
                vertex_late = true;
            }
        } else if (!have || e.bytes <= attribute.inst_offset ||
            !BufferOfObjectP(e.buffer, e.start + attribute.inst_offset, e.bytes - attribute.inst_offset, w)) { // R7: by the slot's buffer object
            c_skip_vertex.fetch_add(1, std::memory_order_relaxed);
            return SubmitFail(SubmitWhy::Vertex);
        }
        const u32 data_format = attribute.data_format != 0 ? attribute.data_format : e.data_format;
        const u32 num_format = attribute.data_format != 0 ? attribute.num_format : e.num_format;
        const auto step = attribute.GetStepRate();
        const u32 divisor = step == InstanceIdType::OverStepRate0 ? v.vs.runtime.sw.vs.step_rate_0 : step == InstanceIdType::OverStepRate1 ? v.vs.runtime.sw.vs.step_rate_1 : 1;
        input_bindings.push_back({.binding = i, .stride = e.stride, .inputRate = step == InstanceIdType::None ? vk::VertexInputRate::eVertex : vk::VertexInputRate::eInstance,
                                  .divisor = divisor});
        input_attributes.push_back({.location = i, .binding = i,
                                    .format = VkbVulkan::Vkb::LiverpoolToVK::SurfaceFormat(static_cast<VkbAmdGpu::DataFormat>(data_format), static_cast<VkbAmdGpu::NumberFormat>(num_format)),
                                    .offset = 0});
        if (vertex_late) { // R2b: filled by DrawJob::ResolveLate
            vertex_buffers.push_back({});
            vertex_sizes.push_back(0);
            vertex_offsets.push_back(0);
            continue;
        }
        vertex_buffers.push_back(w.buffer);
        vertex_sizes.push_back(w.device ? 0 : e.bytes - attribute.inst_offset);
        Core::Vkb::NoteBind(2, w, e.bytes - attribute.inst_offset, false);
        vertex_offsets.push_back(w.offset);
        uses.push_back(Stream::BufferUse(w.buffer, w.offset, e.bytes - attribute.inst_offset, false));
    }
    // the index buffer
    vk::Buffer& index_buffer = job->index_buffer;
    u64& index_offset = job->index_offset;
    vk::IndexType& index_type = job->index_type;
    u64& index_size = job->index_size; // V4h: in place (staged), 0 on a device copy
    vk::Buffer& args_buffer = job->args_buffer;
    u64& args_offset = job->args_offset;
    if (kind == 0 || kind == 2) {
        const u64 view = d.index_view;
        const u32 type = d.index_type;
        const u64 address = view != 0 ? (static_cast<u64>(Rd<u32>(view, 0x64) & 0xff) << 32 | (Rd<u32>(view, 0x60) & 0xfffffffeu)) : 0;
        index_type = type == 1 ? vk::IndexType::eUint32 : vk::IndexType::eUint16;
        const u64 index_bytes = type == 1 ? 4 : 2;
        // an indirect draw's index count is in its arguments: the whole index range of the view (its max index size, as the console's VGT_INDX_MAX_SIZE)
        const u64 index_range = kind == 0 ? (a2 + a1) * index_bytes : static_cast<u64>(view != 0 ? Rd<u32>(view, 0x68) : 0) * index_bytes;
        Core::Vkb::BufferWindow w;
        bool index_late = false;
        if (late != nullptr && view != 0 && address != 0 && index_range != 0 && d.index_format == 0x39 && type <= 1) {
            // R2b: the frame ring now, any other buffer by the recording thread
            const u64 memory = Rd<u64>(view, 0x30);
            if (memory == 0 || !Core::Vkb::BufferInRing(memory, index_range, w)) {
                if (memory != 0) {
                    late->push_back({.object = view, .id = Rd<u64>(view, 0x10), .memory = memory, .bytes = Rd<u32>(view, 0x180), .offset = 0, .size = index_range, .what = LateBuffer::Index});
                } else {
                    late->push_back({.offset = address, .size = index_range, .what = LateBuffer::Index});
                }
                index_late = true;
            } else if ((w.offset % index_bytes) != 0) {
                c_skip_index.fetch_add(1, std::memory_order_relaxed);
                return SubmitFail(SubmitWhy::IndexAlign);
            }
        }
        if (!index_late) {
        // R7 (note 56): the index buffer object's own memory from its start (census: always so)
        const bool found = late != nullptr ? static_cast<bool>(w.buffer) : view != 0 && BufferOfObjectP(view, 0, index_range, w);
        if (address == 0 || index_range == 0 || d.index_format != 0x39 || type > 1 || !found || (w.offset % index_bytes) != 0) {
            c_skip_index.fetch_add(1, std::memory_order_relaxed);
            return SubmitFail(SubmitWhy::Index);
        }
        if (Core::Vkb::R7CensusOn()) {
            Core::Vkb::R7Census(4, view, address, index_range); // note 56
        }
        index_buffer = w.buffer, index_offset = w.offset;
        index_size = w.device ? 0 : index_range;
        Core::Vkb::NoteBind(3, w, index_range, false);
        uses.push_back(Stream::BufferUse(w.buffer, w.offset, index_range, false));
        }
    }
    if (kind == 2) {
        // V5a: DrawIndexedInstancedIndirect(args buffer a1, offset a2): the arguments (index count, instance count, first index, base vertex, first instance: the layout of
        // VkDrawIndexedIndirectCommand) at the buffer's memory plus the offset (the engine's SET_BASE + data offset)
        const u64 packed = a1 != 0 && IsHeapPointer(a1) ? Rd<u64>(a1, 0x30) : 0;
        const u64 args = ((packed & 0xfffffff8ull) | ((packed >> 32) & 0xff) << 32) + static_cast<u32>(a2);
        Core::Vkb::BufferWindow w;
        if (late != nullptr && packed != 0) { // R2b: by the recording thread
            late->push_back({.object = a1, .id = Rd<u64>(a1, 0x10), .memory = Rd<u64>(a1, 0x30), .bytes = Rd<u32>(a1, 0x180), .offset = static_cast<u32>(a2), .size = 20,
                             .what = LateBuffer::Args});
        } else if (packed == 0 || !BufferOfObjectP(a1, static_cast<u32>(a2), 20, w) || (w.offset & 3) != 0) {
            c_skip_indirect.fetch_add(1, std::memory_order_relaxed);
            return SubmitFail(SubmitWhy::Indirect);
        }
        if (late == nullptr) { // (R2b: else filled by DrawJob::ResolveLate)
            args_buffer = w.buffer, args_offset = w.offset;
            uses.push_back(Stream::BufferUse(w.buffer, w.offset, 20, false));
        }
        c_indirect_recorded.fetch_add(1, std::memory_order_relaxed);
    }
    phase(2);
    // the pass, then the pipeline and its state
    // V4g: the image types of the descriptor writes (in the order the job writes them), then the commands, on the recording thread
    auto& image_types = job->image_types;
    image_types.resize(b.images.size());
    for (u32 r = 0; r < ranges.size(); r += 3) {
        const Stage& st = (v.has_ps && r == 0) ? v.ps : v.vs;
        for (u32 k = 0; k < ranges[r + 1].second; ++k) {
            image_types[ranges[r + 1].first + k] = st.info->images[k].is_written ? vk::DescriptorType::eStorageImage : vk::DescriptorType::eSampledImage;
        }
    }
    const u32 instances = d.instances;
    job->instances = instances;
    {
        static const u64 dump_hash = [] { const char* e = std::getenv("TLG_VKB_DRAW_DUMP"); return e != nullptr ? std::strtoull(e, nullptr, 16) : 0ull; }();
        static std::atomic<u32> dump_draws{0};
        const u64 ps = v.has_ps && v.ps.info ? v.ps.info->pgm_hash : 0ull;
        if (dump_hash != 0 && (ps == dump_hash || (ps & 0xffffffffull) == dump_hash) && [] { const u32 n = dump_draws.fetch_add(1, std::memory_order_relaxed); return n == 100 || n == 400 || n == 1000; }()) {
            DrawDumpLine(fmt::format("draw: kind {} a1 {} a2 {} a3 {} instances {} (ctx+0x4724 {}); pass {}x{} layers {} colors {}", kind, a1, a2, a3, instances, d.ctx != 0 ? Rd<u32>(d.ctx, 0x4724) : instances, pass.extent.width, pass.extent.height, pass.layers, pass.color_count));
        }
    }
    // note 41, debug only: TLG_VKB_DRAW_CENSUS=1: every draw of the graphics submissions from TLG_VKB_IMAGE_DUMP_AT (default 2600) on for about one frame (8 submissions),
    // one line each into log/vkb_draw_dump.txt: shaders, counts, pass, and what each pixel shader image slot holds
    {
        static const bool census = [] { const char* e = std::getenv("TLG_VKB_DRAW_CENSUS"); return e != nullptr && e[0] == '1'; }();
        static std::atomic<u64> census_at = [] { const char* e = std::getenv("TLG_VKB_IMAGE_DUMP_AT"); return e != nullptr ? std::strtoull(e, nullptr, 10) : 2600ull; }();
        // TLG_VKB_DRAW_CENSUS_TRIGGER=<file> (debug): when the file appears, the census runs again from the next submission (its first line is the label), and the file is removed
        if (static const char* trigger = std::getenv("TLG_VKB_DRAW_CENSUS_TRIGGER"); census && trigger != nullptr) {
            static std::atomic<u64> checked{0};
            const u64 now = Core::Vkb::GraphicsSubmits();
            if (checked.exchange(now, std::memory_order_relaxed) != now && std::filesystem::exists(trigger)) {
                std::string label;
                {
                    std::ifstream f(trigger);
                    std::getline(f, label);
                }
                std::error_code ec;
                std::filesystem::remove(trigger, ec);
                census_at.store(now + 1, std::memory_order_relaxed);
                DrawDumpLine(fmt::format("=== census {} from submit {}", label, now + 1));
                Core::Vkb::R3dDumpTraced(label.substr(0, label.find(' '))); // debug R3d trace (TLG_VKB_R3D_TRACE)
                Core::Vkb::R3dStaleCheck(label.substr(0, label.find(' '))); // debug (TLG_VKB_R3D_STALE_CHECK)
                // "<label> ps=<hash>": the first draw of that pixel shader from now on dumps its images into vkb_image_dump/<label>/
                if (const auto at = label.find("ps="); at != std::string::npos) {
                    std::scoped_lock lock{g_live_dump_mutex};
                    g_live_dump_label = label.substr(0, at);
                    while (!g_live_dump_label.empty() && g_live_dump_label.back() == ' ') {
                        g_live_dump_label.pop_back();
                    }
                    g_live_dump_ps.store(std::strtoull(label.c_str() + at + 3, nullptr, 16), std::memory_order_relaxed);
                } else if (const auto vat = label.find("vs="); vat != std::string::npos) {
                    std::scoped_lock lock{g_live_dump_mutex};
                    g_live_dump_label = label.substr(0, vat);
                    while (!g_live_dump_label.empty() && g_live_dump_label.back() == ' ') {
                        g_live_dump_label.pop_back();
                    }
                    g_live_dump_vs.store(std::strtoull(label.c_str() + vat + 3, nullptr, 16), std::memory_order_relaxed);
                }
            }
        }
        if (census && d.ctx != 0 && Core::Vkb::GraphicsSubmits() >= census_at.load(std::memory_order_relaxed) && Core::Vkb::GraphicsSubmits() < census_at.load(std::memory_order_relaxed) + 8) {
            const u64 ctx = d.ctx; // (the census line reads the context: captured draws only)
            std::string text = fmt::format("submit {} vs {:#x} ps {:#x} kind {} a1 {} a2 {} instances {} pass {}x{} colors {} depth {}", Core::Vkb::GraphicsSubmits(),
                                           v.vs.info ? v.vs.info->pgm_hash : 0ull, v.has_ps && v.ps.info ? v.ps.info->pgm_hash : 0ull, kind, a1, a2, instances, pass.extent.width, pass.extent.height, pass.color_count,
                                           pass.depth ? 1 : 0);
            text += fmt::format(" dtest {} dwrite {} dcmp {} cull {}", fixed.depth_test ? 1 : 0, fixed.depth_write ? 1 : 0, vk::to_string(fixed.depth_compare),
                                static_cast<u32>(VkCullModeFlags(fixed.cull_mode)));
            text += fmt::format(" stest {} sref {} cmpmask {:x} wmask {:x} sfunc {} pass {} fail {} zfail {} stencil_attached {}", fixed.stencil_test ? 1 : 0, fixed.stencil_reference[0],
                                fixed.stencil_compare_mask[0], fixed.stencil_write_mask[0], vk::to_string(fixed.stencil_front_ops.compare_op),
                                vk::to_string(fixed.stencil_front_ops.pass_op), vk::to_string(fixed.stencil_front_ops.fail_op), vk::to_string(fixed.stencil_front_ops.depth_fail_op),
                                pass.depth_has_stencil ? 1 : 0);
            text += " bufs";
            for (u32 i = 0; i < b.guest.size(); ++i) {
                text += fmt::format(" {:#x}/{}", b.guest[i].first, b.guest[i].second);
            }
            if (v.has_ps) {
                text += " expfmt";
                for (u32 cb = 0; cb < 8; ++cb) {
                    text += fmt::format(" {}:{}/{}", cb, static_cast<u32>(v.ps.runtime.hw.fs.color_buffers[cb].export_format),
                                        static_cast<u32>(v.ps.runtime.hw.fs.color_buffers[cb].data_format));
                }
            }
            text += fmt::format(" vp {},{} {}x{} z {}..{} sc {},{} {}x{} clipdis {} fs {}", fixed.viewports[0].x, fixed.viewports[0].y, fixed.viewports[0].width,
                                fixed.viewports[0].height, fixed.viewports[0].minDepth, fixed.viewports[0].maxDepth, fixed.scissors[0].offset.x, fixed.scissors[0].offset.y,
                                fixed.scissors[0].extent.width, fixed.scissors[0].extent.height, fixed.clip_disabled ? 1 : 0, static_cast<u32>(fixed.front_face));
            if (const u64 raster = Rd<u64>(ctx, 0x46c8); raster != 0) {
                text += fmt::format(" bias {} clamp {} slope {}", Rd<s32>(raster, 0x3c), Rd<float>(raster, 0x40), Rd<float>(raster, 0x44));
            }
            if (const u64 blend = Rd<u64>(ctx, 0x46f0); blend != 0) { // api map: D3D11_BLEND_DESC AlphaToCoverageEnable (not implemented), blend enable of target 0
                text += fmt::format(" a2c {} blend0 {}", Rd<u8>(blend, 0x30), Rd<u8>(blend, 0x34));
            }
            {
                const auto targets = TargetViews(ctx);
                for (u32 cb = 0; cb < v.key.num_color_attachments; ++cb) {
                    text += fmt::format(" m{}={:x}/{:x}{}", cb, static_cast<u32>(VkColorComponentFlags(v.key.write_masks[cb])), fixed.target_write_mask[cb],
                                        v.key.blend[cb].enable ? "b" : "");
                    text += fmt::format(" o{}={} ({})", cb, targets[cb] != 0 ? Rd<u64>(targets[cb], 0x10) : 0ull, targets[cb] != 0 ? Core::Vkb::DescribeView(Rd<u64>(targets[cb], 0x10)).substr(0, 12) : std::string());
                }
            }
            if (v.has_ps) {
                for (u32 i = 0; i < v.ps.images.size(); ++i) {
                    const Source& src = v.ps.images[i];
                    const u64 object = src.cls == Source::Class::Slot && src.kind == 1 ? SlotObject(ctx, v.ps.index, 1, src.slot) : 0;
                    text += fmt::format(" | t{} {}", src.slot, object != 0 ? fmt::format("view {} {}", Rd<u64>(object, 0x10), Core::Vkb::DescribeView(Rd<u64>(object, 0x10))) : std::string("none"));
                }
            }
            DrawDumpLine(text);
        }
    }
    // note 41, debug only: TLG_VKB_IMAGE_DUMP_PS=<pixel shader hash> (TLG_VKB_IMAGE_DUMP_AT=<graphics submit>, default 2600): the first such draw from then on dumps its
    // images (inputs in0.., the color targets out0.., the depth target depth) right after the draw, once
    auto& dump_views = job->dump_views;
    bool& dump_buffers = job->dump_buffers;
    job->dump_prefix.clear();
    {
        static const u64 dump_ps = [] { const char* e = std::getenv("TLG_VKB_IMAGE_DUMP_PS"); return e != nullptr ? std::strtoull(e, nullptr, 16) : 0ull; }();
        static const u64 dump_at = [] { const char* e = std::getenv("TLG_VKB_IMAGE_DUMP_AT"); return e != nullptr ? std::strtoull(e, nullptr, 10) : 2600ull; }();
        static const u64 dump_nth = [] { const char* e = std::getenv("TLG_VKB_IMAGE_DUMP_NTH"); return e != nullptr ? std::strtoull(e, nullptr, 10) : 0ull; }();
        static std::atomic<u64> seen{0};
        // note 90: in debugger mode a slow pass's pixel shader is armed (Stream::TakeSlowPsArm); its next draw is dumped the same way into vkb_image_dump/debugger/,
        // which the freeze moves into its folder (slow_draws/)
        const bool debugger_dump = Core::FrameWalk::DebuggerMode() && v.has_ps && v.ps.info && Stream::TakeSlowPsArm(v.ps.info->pgm_hash);
        std::string live_prefix;
        if (u64 live = g_live_dump_ps.load(std::memory_order_relaxed); live != 0 && v.has_ps && v.ps.info &&
            (v.ps.info->pgm_hash == live || (v.ps.info->pgm_hash & 0xffffffffull) == live) && g_live_dump_ps.compare_exchange_strong(live, 0)) {
            std::scoped_lock lock{g_live_dump_mutex};
            live_prefix = g_live_dump_label + "/";
        } else if (u64 live_vs = g_live_dump_vs.load(std::memory_order_relaxed); live_vs != 0 && v.vs.info &&
                   (v.vs.info->pgm_hash == live_vs || (v.vs.info->pgm_hash & 0xffffffffull) == live_vs) && g_live_dump_vs.compare_exchange_strong(live_vs, 0)) {
            std::scoped_lock lock{g_live_dump_mutex};
            live_prefix = g_live_dump_label + "/";
        }
        const std::string prefix = debugger_dump ? fmt::format("debugger/ps_{:016x}/", v.ps.info->pgm_hash) : live_prefix;
        job->dump_prefix = prefix;
        if (debugger_dump || !live_prefix.empty() || (dump_ps != 0 && v.has_ps && v.ps.info && v.ps.info->pgm_hash == dump_ps && Core::Vkb::GraphicsSubmits() >= dump_at && seen.fetch_add(1) == dump_nth)) {
            for (const Stage* st : {&v.vs, &v.ps}) {
                for (u32 i = 0; i < st->images.size(); ++i) {
                    const Source& src = st->images[i];
                    const u64 object = d.ctx != 0 ? (src.cls == Source::Class::Slot && src.kind == 1 ? SlotObject(d.ctx, st->index, 1, src.slot) : 0)
                                                  : (i < d.stage[st->index & 1].images.size() ? d.stage[st->index & 1].images[i] : 0);
                    if (object != 0) {
                        dump_views.push_back({Rd<u64>(object, 0x10), fmt::format("{}{}_in{}_slot{}", prefix, st == &v.ps ? "ps" : "vs", i, src.slot)});
                    }
                }
            }
            const auto& targets = d.rtv;
            for (u32 cb = 0; cb < v.key.num_color_attachments; ++cb) {
                if (targets[cb] != 0) {
                    dump_views.push_back({Rd<u64>(targets[cb], 0x10), fmt::format("{}out{}", prefix, cb)});
                }
            }
            if (const u64 dsv = d.dsv; dsv != 0) {
                dump_views.push_back({Rd<u64>(dsv, 0x10), prefix + "depth"});
            }
            // and the buffers: the guest bytes now (at the draw call), the GPU's copy after the draw
            const auto dir = Common::FS::GetUserPath(Common::FS::PathType::LogDir) / "vkb_image_dump" / prefix;
            std::error_code ec;
            std::filesystem::create_directories(dir, ec);
            b.guest.resize(b.buffers.size());
            for (u32 i = 0; i < b.guest.size(); ++i) {
                const auto [address, size] = b.guest[i];
                if (address != 0 && size != 0 && size <= (64u << 20)) {
                    if (FILE* f = std::fopen((dir / fmt::format("g{}_{:#x}_{}B.raw", i, address, size)).string().c_str(), "wb")) {
                        std::fwrite(reinterpret_cast<const void*>(address), 1, size, f);
                        std::fclose(f);
                    }
                }
            }
            dump_buffers = true;
            LOG_INFO(Render_Vulkan, "vkb image dump: draw of ps {:#x} at graphics submit {}: {} images", dump_ps, Core::Vkb::GraphicsSubmits(), dump_views.size());
        }
    }
    Core::Vkb::Census::Work(0);
    // the glitch marker's and the frame walk's draw table (draws.json): one row per draw, as the PS4 path wrote (F6 / F5; TLG_MARKER=0 off)
    if (Core::Marker::Enabled()) {
        Core::Marker::NoteRow({.vs_hash = v.vs.info ? v.vs.info->pgm_hash : 0ull,
                               .ps_hash = v.has_ps && v.ps.info ? v.ps.info->pgm_hash : 0ull,
                               .color0 = d.rtv0, // engine render target view of slot 0 (Ctx::RenderTargets)
                               .depth = d.dsv,     // engine depth stencil view (Ctx::DepthStencilView)
                               .frame = static_cast<u32>(Core::DebugServer::PresentCount()),
                               .count = static_cast<u32>(a1),
                               .instances = instances,
                               .kind = static_cast<u8>(kind == 2 ? 1 : 0),
                               .draw_class = 15,
                               .flags = 2,
                               .colors = static_cast<u8>(pass.color_count),
                               .width = static_cast<u16>(pass.extent.width),
                               .height = static_cast<u16>(pass.extent.height)});
    }
    job->pipeline = v.pipeline->Handle();
    job->pipeline_row = v.row_twin != nullptr ? v.row_twin->pipeline->Handle() : vk::Pipeline{};
    job->depth_format = v.depth_format;
    job->no_prerecord = v.has_ps && v.ps.info && v.ps.info->pgm_hash == Core::Vkb::Aa::UpscalePs; // C3: the final quad (the AA notes its timeline value)
    job->layout = v.pipeline->GetLayout();
    job->push_descriptors = v.pipeline->UsesPushDescriptors();
    job->set_layout = v.pipeline->GetDescriptorSetLayout();
    job->fixed_state = &fixed; // interned by FixedStateOf, never freed
    job->masks = v.key.write_masks;
    job->kind = kind, job->a1 = a1, job->a2 = a2, job->a3 = a3;
    job->first_vertex = kind == 2 ? 0u : VulkanFirstVertex(d, v, static_cast<u32>(kind == 0 ? a3 : a2));
    job->jittered = false;
    if (Core::Vkb::Aa::On()) [[unlikely]] { // F1c: decided here, in game order (two recording threads must not see different offsets within a frame)
        job->jittered = AaDrawJitter(d, v, fixed, kind, a1, a2, a3, instances, job->jitter);
    }
    job->view_epoch = target_key.epoch;
    const auto owns = [](const StageObjects& so) { return std::any_of(so.owned.begin(), so.owned.end(), [](std::span<const u8> bytes) { return !bytes.empty(); }); };
    if (d.ctx == 0 && (owns(d.stage[0]) || owns(d.stage[1]))) {
        job->ring_generation = Stream::HostRingGeneration(); // (the owned constants' chunks were taken at or before this generation)
    }
    job->ps_hash = v.has_ps && v.ps.info ? v.ps.info->pgm_hash : 0ull;
    job->color_format0 = static_cast<u32>(v.color_formats[0]);
    job->debug_id = 0, job->capture = false;
    job->vs_hash = v.vs.info ? v.vs.info->pgm_hash : 0ull;
    if (Core::FrameWalk::DebuggerMode()) [[unlikely]] { // note 91
        static std::atomic<u64> ids{0};
        job->debug_id = ids.fetch_add(1, std::memory_order_relaxed) + 1;
        if (Stream::FrameCaptureOn()) {
            job->capture = true;
            Stream::CaptureDrawQueued();
        }
    }
    job->work = Stream::Work::Draw;
    t_join_dsv = d.dsv, t_join_rtv0 = d.rtv0, t_join_rtvs = d.rtv_hash;
    if (job->record && BatchOn() && JoinBatch(*job)) { // R3b
        phase(3);
        c_recorded.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    Stream::Enqueue(std::move(job));
    phase(3);
    c_recorded.fetch_add(1, std::memory_order_relaxed);
    if (TimesOn()) {
        c_record_ns.fetch_add(NowNs() - t0, std::memory_order_relaxed);
    }
    return true;
}

// ----- the dataset's draw tap (scene_replay/draw_tap.h): programs with their slots, and a draw's bindings as they are now. Reads only
using TapJson = nlohmann::json;
std::mutex g_library_mutex;
TapJson g_library = TapJson::array(); ///< (g_library_mutex)
TapJson StageText(const Stage& st) {
    const auto source = [](const Source& s) { return TapJson{static_cast<u32>(s.cls), s.kind, s.slot, s.address, s.size}; };
    TapJson buffers = TapJson::array(), images = TapJson::array(), samplers = TapJson::array();
    for (u32 i = 0; i < st.buffers.size(); ++i) {
        TapJson b = source(st.buffers[i]);
        b.push_back(static_cast<u32>(st.info->buffers[i].buffer_type)), b.push_back(st.info->buffers[i].is_written);
        buffers.push_back(std::move(b));
    }
    for (u32 i = 0; i < st.images.size(); ++i) {
        TapJson b = source(st.images[i]);
        b.push_back(static_cast<u32>(st.image_types[i])), b.push_back(st.info->images[i].is_written), b.push_back(st.info->images[i].NumBindings(*st.info));
        images.push_back(std::move(b));
    }
    for (u32 i = 0; i < st.samplers.size(); ++i) {
        TapJson b = source(st.samplers[i]);
        b.push_back(i < st.info->samplers.size() && st.info->samplers[i].is_depth), b.push_back(st.constant_samplers[i] != nullptr);
        samplers.push_back(std::move(b));
    }
    return {{"hash", fmt::format("{:016x}", st.info->pgm_hash)}, {"module", st.kept}, {"first_binding", st.start_in.unified}, {"first_buffer", st.start_in.buffer},
            {"buffers", std::move(buffers)}, {"images", std::move(images)}, {"samplers", std::move(samplers)}, {"flat", st.has_flat}};
}
void NoteProgram(Variant& v, bool indirect) {
    TapJson colors = TapJson::array();
    const auto& k = v.key;
    for (u32 i = 0; i < k.num_color_attachments; ++i) {
        const auto& b = k.blend[i];
        colors.push_back({static_cast<u32>(v.color_formats[i]), static_cast<u32>(static_cast<VkColorComponentFlags>(k.write_masks[i])), static_cast<bool>(b.enable), static_cast<u32>(b.src_color),
                          static_cast<u32>(b.dst_color), static_cast<u32>(b.color_op), static_cast<u32>(b.src_alpha), static_cast<u32>(b.dst_alpha), static_cast<u32>(b.alpha_op)});
    }
    TapJson attributes = TapJson::array();
    for (u32 i = 0; i < v.attributes.size(); ++i) {
        const auto& a = v.fetch.attributes[i];
        attributes.push_back({v.attributes[i].slot, a.data_format, a.num_format, a.inst_offset, a.instance_data});
    }
    TapJson j{{"vs", StageText(v.vs)}, {"indirect", indirect}, {"attributes", std::move(attributes)}, {"colors", std::move(colors)}, {"depth_format", static_cast<u32>(v.depth_format)},
              {"has_depth", k.z_format != Core::NativeTarget::DepthTarget::ZFormat::Invalid}, {"has_stencil", k.stencil_format != Core::NativeTarget::DepthTarget::StencilFormat::Invalid},
              {"topology", static_cast<u32>(k.prim_type)}, {"polygon", static_cast<u32>(k.polygon_mode)}, {"depth_clamp", k.depth_clamp_enable != 0}, {"depth_clip", k.depth_clip_enable != 0},
              {"negative_one_to_one", k.negative_one_to_one != 0}, {"provoking_first", k.provoking_first != 0}, {"samples", k.num_samples}, {"logic_op", k.logic_op_enable != 0}};
    if (v.has_ps) j["ps"] = StageText(v.ps);
    const std::scoped_lock lock{g_library_mutex};
    v.in_library = static_cast<s32>(g_library.size());
    g_library.push_back(std::move(j));
}
/// The program as the geometry scene's own encoder takes it: which of the engine's slots each binding reads, the modules, the raster setup. What that encoder
/// does not know is refused by name there (tests/scene_replay/gbuffer.cpp Library::Unknown: the same rules over a capture)
void KeepForGeometry(Variant& v, bool indirect) {
    using Core::GeometryOwn::Program;
    Program p;
    const auto& k = v.key;
    const bool forward=k.num_color_attachments==6 && Core::GeometryOwn::ForwardColourOn();
    p.leading=forward && Core::GeometryOwn::LeadingOn() && !k.blend[0].enable;
    if (p.leading && v.vs.info->pgm_hash==0x69e47a1d && v.attributes.size()==4 && v.fetch.attributes.size()==4) {
        p.vertices=true;
        constexpr u32 slots[]{0,1,3,4};
        for(u32 j=0;j<4;++j) {
            const auto& a=v.fetch.attributes[j];
            if(v.attributes[j].cls!=Source::Class::Slot || v.attributes[j].slot!=slots[j] ||
               a.data_format || a.num_format || a.inst_offset || a.instance_data) return;
        }
    }
    const char* why = !v.attributes.empty() && !p.vertices ? "vertex attributes" : k.num_samples != 1 || k.logic_op_enable || static_cast<u32>(k.polygon_mode) != 0 || static_cast<u32>(k.prim_type) != 4 ? "a raster setup" : nullptr;
    u32 binding = 0;
    for (Stage* st : {&v.ps, &v.vs}) { // (one counter over both, the pixel stage first)
        if (st == &v.ps && !v.has_ps) {
            continue;
        }
        Program::Stage& to = st == &v.vs ? p.vertex : p.pixel;
        const bool special=p.leading && st==&v.ps && st->info->pgm_hash==0x33cc8957;
        if (st->start_in.unified != binding || (st->has_flat && !special)) {
            why = "flat user data or another layout";
        }
        for (u32 i = 0; i < st->buffers.size(); ++i) {
            const Source& s = st->buffers[i];
            const auto& b = st->info->buffers[i];
            const bool slot = s.cls == Source::Class::Slot && (s.kind == 3 || s.kind == 1);
            const bool unused = static_cast<u32>(s.cls) == 1 && static_cast<u32>(b.buffer_type) == 6;
            if (special && !b.is_written && !slot && !unused) {
                if (b.buffer_type==VkbShader::BufferType::Flatbuf && st->info->flattened_ud_buf.size()==204) {
                    to.buffers.emplace_back(Program::Reads::Flat,0);
                    continue;
                }
                if(s.cls==Source::Class::ProgramConstant && s.size==12288 && s.address && !to.literal) {
                    to.literal=s.address;
                    to.buffers.emplace_back(Program::Reads::Literal,0);
                    continue;
                }
            }
            if (b.is_written || (!slot && !unused)) {
                why = "a buffer of another kind";
            }
            to.buffers.emplace_back(!slot ? Program::Reads::Nothing : s.kind == 3 ? Program::Reads::Constants : Program::Reads::Stream, s.slot);
        }
        for (u32 i = 0; i < st->images.size(); ++i) {
            if (st->images[i].cls != Source::Class::Slot || (st->image_types[i] != vk::ImageViewType::e2D &&
                (!forward || (st->image_types[i]!=vk::ImageViewType::e3D && st->image_types[i]!=vk::ImageViewType::e2DArray))) || st->info->images[i].is_written || st->info->images[i].NumBindings(*st->info) != 1) {
                why = "an image of another kind";
            }
            if (forward) to.image_types.push_back(static_cast<u32>(st->image_types[i]));
            to.images.push_back(st->images[i].slot);
        }
        for (u32 i = 0; i < st->samplers.size(); ++i) {
            if (st->samplers[i].cls != Source::Class::Slot || st->constant_samplers[i] != nullptr) {
                why = "a sampler of another kind";
            }
            to.samplers.push_back(st->samplers[i].slot);
        }
        binding += static_cast<u32>(to.buffers.size() + to.images.size() + to.samplers.size());
        to.hash = st->info->pgm_hash;
        to.spirv = std::move(st->spirv), st->spirv = {};
    }
    for (u32 i = 0; i < k.num_color_attachments; ++i) {
        const auto& b=k.blend[i];
        const bool alpha=forward && !p.leading && i==0;
        if (static_cast<u32>(static_cast<VkColorComponentFlags>(k.write_masks[i])) != 15 ||
            bool(b.enable)!=alpha || (alpha && (u32(b.src_color)!=6 || u32(b.dst_color)!=7 ||
                u32(b.color_op)!=0 || u32(b.src_alpha)!=1 || u32(b.dst_alpha)!=0 || u32(b.alpha_op)!=0))) {
            why = "blending or a colour mask";
        }
        p.colour_formats.push_back(static_cast<u32>(v.color_formats[i]));
    }
    if (why != nullptr) {
        return Core::GeometryOwn::RefuseProgram(why);
    }
    p.instanced = indirect, p.depth_format = static_cast<u32>(v.depth_format), p.depth_clamp = k.depth_clamp_enable != 0, p.depth_clip = k.depth_clip_enable != 0;
    p.negative_one_to_one = k.negative_one_to_one != 0, p.provoking_first = k.provoking_first != 0;
    if (forward) return Core::GeometryOwn::KeepForward(std::move(p));
    Core::GeometryOwn::KeepProgram(std::move(p));
}
TapJson SamplerText(vk::Sampler s) {
    vk::SamplerCreateInfo i{};
    if (!s || !Core::Vkb::SamplerInfoOf(s, i)) return nullptr;
    return {static_cast<u32>(i.magFilter), static_cast<u32>(i.minFilter), static_cast<u32>(i.mipmapMode), static_cast<u32>(i.addressModeU), static_cast<u32>(i.addressModeV), static_cast<u32>(i.addressModeW),
            i.mipLodBias, i.anisotropyEnable != 0, i.maxAnisotropy, i.minLod, i.maxLod, i.compareEnable != 0, static_cast<u32>(i.compareOp), static_cast<u32>(i.borderColor)};
}
u32 StateAt(const VkbVulkan::FixedState& f, Core::SceneCapture::DrawSink& sink) {
    const auto [it, fresh] = sink.state_at.try_emplace(&f, static_cast<u32>(sink.states.size())); // (interned by FixedStateOf, never freed)
    if (!fresh) return it->second;
    const auto& v = f.viewports[0];
    const auto& r = f.scissors[0];
    const auto ops = [](const auto& o) { return TapJson{static_cast<u32>(o.fail_op), static_cast<u32>(o.pass_op), static_cast<u32>(o.depth_fail_op), static_cast<u32>(o.compare_op)}; };
    sink.states.push_back({{"viewports", f.viewport_count}, {"viewport", {v.x, v.y, v.width, v.height, v.minDepth, v.maxDepth}}, {"scissor", {r.offset.x, r.offset.y, r.extent.width, r.extent.height}},
                           {"clip_disabled", f.clip_disabled}, {"transform", {f.transform.x_offset, f.transform.y_offset, f.transform.x_scale, f.transform.y_scale}},
                           {"depth", {f.depth_target, f.depth_test, f.depth_write, f.depth_clear, static_cast<u32>(f.depth_compare), f.depth_bounds_test}},
                           {"bias", {f.depth_bias, f.depth_bias_constant, f.depth_bias_clamp, f.depth_bias_slope}},
                           {"stencil", {f.stencil_target, f.stencil_test, f.stencil_clear}}, {"front", ops(f.stencil_front_ops)}, {"back", ops(f.stencil_back_ops)},
                           {"reference", f.stencil_reference}, {"write_mask", f.stencil_write_mask}, {"compare_mask", f.stencil_compare_mask},
                           {"restart", f.primitive_restart}, {"restart_list", instance->IsListRestartSupported() || !f.list_topology}, {"cull", static_cast<u32>(static_cast<VkCullModeFlags>(f.cull_mode))},
                           {"front_face", static_cast<u32>(f.front_face)}, {"discard", f.rasterizer_discard}, {"color_enabled", f.color_enabled}, {"blend_constants", f.blend_constants}});
    return it->second;
}
void TapDraw(u64 ctx, const Decoded& d, Variant& v, const VkbVulkan::FixedState& fixed, Core::SceneCapture::DrawSink& sink) {
    if (v.in_library < 0) NoteProgram(v, d.kind == 2); // (made before the capture was asked for: not expected)
    const auto kept = [&](u64 address, u64 bytes) {
        return bytes != 0 && bytes <= (1u << 20) && address >= 0x800000000ull && address < 0x2000000000ull ? sink.keep(reinterpret_cast<const void*>(address), bytes) : std::string{};
    };
    const auto on_device = [&](u64 address, u64 bytes) { if (address != 0 && bytes != 0) sink.buffers.emplace(address, bytes); };
    const Core::Vkb::Aa::SamplerLook look = Core::Vkb::Aa::LookFor(v.key.mrt_mask);
    const auto stage = [&](Stage& st) {
        const StageObjects& so = d.stage[st.index & 1];
        TapJson buffers = TapJson::array(), images = TapJson::array(), samplers = TapJson::array();
        for (u32 i = 0; i < st.buffers.size(); ++i) {
            const Source& src = st.buffers[i];
            const u64 object = i < so.buffers.size() ? so.buffers[i] : 0;
            if (src.cls == Source::Class::Slot && src.kind == 3 && object != 0) {
                const u64 address = static_cast<u64>(Rd<u32>(object, 0x60)) | static_cast<u64>(Rd<u32>(object, 0x64) & 0xffu) << 32, size = Rd<u32>(object, 0x180);
                buffers.push_back({"constants", object, address, size, kept(address, size)});
            } else if (src.cls == Source::Class::Slot && src.kind == 1 && object != 0) {
                const u64 buffer = Rd<u64>(object, 0x30), bytes = buffer != 0 ? Rd<u32>(buffer, 0x180) : 0;
                u64 offset = 0, size = bytes;
                ViewRangeP(object, true, buffer, bytes, offset, size);
                const u64 address = buffer != 0 ? Rd<u64>(buffer, 0x30) + offset : 0;
                buffers.push_back({"view", object, address, size}), on_device(address, size);
            } else if (src.cls == Source::Class::ProgramConstant) {
                buffers.push_back({"program", 0, src.address, src.size, kept(src.address, src.size)});
            } else if (src.cls == Source::Class::Special && st.info->buffers[i].buffer_type == VkbShader::BufferType::Flatbuf) {
                Nd::BuildUserLayout(ctx, st.index, st.shader, st.index == 0 ? 0x28 : 0x3c, false, st.live); // (as BindStage does at every draw)
                st.info->user_data = std::span<const u32>{st.live.sgpr.data(), st.live.sgpr.size()};
                st.info->RefreshFlatBuf();
                const auto& flat = st.info->flattened_ud_buf;
                buffers.push_back({"flat", 0, 0, flat.size() * 4, sink.keep(flat.data(), flat.size() * 4)});
            } else {
                buffers.push_back({"none", object, static_cast<u32>(src.cls), src.kind});
            }
        }
        for (u32 i = 0; i < st.images.size(); ++i) {
            const u64 object = i < so.images.size() ? so.images[i] : 0, view = object != 0 ? Rd<u64>(object, 0x10) : 0;
            images.push_back({object, view});
            if (view != 0) sink.textures.insert(view);
        }
        for (u32 i = 0; i < st.samplers.size(); ++i) {
            const u64 object = i < so.samplers.size() ? so.samplers[i] : 0;
            const bool is_depth = i < st.info->samplers.size() && st.info->samplers[i].is_depth;
            const Core::Vkb::Aa::SamplerLook own = Core::Vkb::Aa::ForSampler(look, is_depth);
            const u64 name = st.constant_samplers[i] ? 0x100000000ull | st.constant_ids[i] : object;
            if (!sink.samplers.contains(name)) sink.samplers[name] = SamplerText(st.constant_samplers[i] ? ConstantSamplerFor(st, i, is_depth, own) : object != 0 ? SamplerForP(object, is_depth, own.bias_q, own.aniso) : vk::Sampler{});
            samplers.push_back(name);
        }
        return TapJson{{"buffers", std::move(buffers)}, {"images", std::move(images)}, {"samplers", std::move(samplers)}};
    };
    TapJson j{{"program", v.in_library}, {"state", StateAt(fixed, sink)}, {"kind", d.kind}, {"a", {d.a1, d.a2, d.a3}}, {"instances", d.instances}, {"vs_object", d.vs}, {"ps_object", d.ps}, {"vs", stage(v.vs)}};
    if (v.has_ps) j["ps"] = stage(v.ps);
    j["first_vertex"] = d.kind == 2 ? 0u : VulkanFirstVertex(d, v, static_cast<u32>(d.kind == 0 ? d.a3 : d.a2));
    TapJson vertex = TapJson::array();
    for (u32 i = 0; i < v.attributes.size(); ++i) {
        const auto& [found, e] = d.vertex[i];
        const auto& a = v.fetch.attributes[i];
        const u32 data = a.data_format != 0 ? a.data_format : e.data_format, num = a.data_format != 0 ? a.num_format : e.num_format;
        const u64 whole = e.buffer != 0 ? Rd<u64>(e.buffer, 0x30) : 0;
        vertex.push_back({found, whole, whole != 0 ? Rd<u32>(e.buffer, 0x180) : 0, e.start + a.inst_offset, e.stride,
                          static_cast<u32>(VkbVulkan::Vkb::LiverpoolToVK::SurfaceFormat(static_cast<VkbAmdGpu::DataFormat>(data), static_cast<VkbAmdGpu::NumberFormat>(num))), a.instance_data});
        on_device(whole, whole != 0 ? Rd<u32>(e.buffer, 0x180) : 0);
    }
    j["vertex"] = std::move(vertex);
    if ((d.kind == 0 || d.kind == 2) && d.index_view != 0) {
        const u64 memory = Rd<u64>(d.index_view, 0x30), bytes = Rd<u32>(d.index_view, 0x180);
        j["index"] = {d.index_view, memory, bytes, d.index_type, static_cast<u64>(Rd<u32>(d.index_view, 0x64) & 0xff) << 32 | (Rd<u32>(d.index_view, 0x60) & 0xfffffffeu), Rd<u32>(d.index_view, 0x68), d.index_format};
        on_device(memory, bytes);
    }
    if (d.kind == 2 && d.a1 != 0 && IsHeapPointer(d.a1)) {
        const u64 packed = Rd<u64>(d.a1, 0x30), address = (packed & 0xfffffff8ull) | (packed >> 32 & 0xff) << 32;
        j["args"] = {d.a1, address, Rd<u32>(d.a1, 0x180), static_cast<u32>(d.a2)};
        on_device(address, Rd<u32>(d.a1, 0x180));
    }
    TapJson targets = TapJson::array();
    for (u32 i = 0; i < v.key.num_color_attachments; ++i) targets.push_back(d.rtv[i] != 0 ? Rd<u64>(d.rtv[i], 0x10) : 0);
    j["targets"] = std::move(targets), j["depth"] = d.dsv != 0 ? Rd<u64>(d.dsv, 0x10) : 0;
    sink.draws.push_back(std::move(j));
}
/// The captured draw: decoded from the context, then submitted (C8b: Record's old body is Submit). C8c verify: with a reference sink set on this thread, its
/// canonical record goes there first, before anything is resolved.
void Record(u64 ctx, Variant& v, const VkbVulkan::FixedState& fixed, u32 kind, u64 a1, u64 a2, u64 a3) {
    Core::C8::PassRecord* const sink = t_reference_sink;
    DecodeFromContext(ctx, v, kind, a1, a2, a3, !v.record || sink != nullptr, t_decoded);
    bool noted = false;
    if (sink != nullptr) [[unlikely]] {
        noted = ReferenceRecordOf(ctx, v, fixed, kind, a1, a2, a3, *sink);
    }
    if (Core::SceneCapture::t_draws != nullptr) [[unlikely]] {
        TapDraw(ctx, t_decoded, v, fixed, *Core::SceneCapture::t_draws);
        Core::SceneCapture::t_draws->draws.back()["submitted"] = Submit(t_decoded, v, fixed);
        return;
    }
    const bool submitted=Submit(t_decoded, v, fixed);
    if (display_stage::observing && submitted) [[unlikely]]
        display_stage::observing->Draw(ctx,t_decoded.rtv0,static_cast<u32>(v.color_formats[0]));
    if (noted && v.record && t_row_failed) { // R3: the row could not be built: the caller records the same draw again the plain way (and notes it then)
        sink->draws.pop_back();
    }
}

/// R2b (note 64): the buffers the capture left are found here, on the recording thread (stream recording held: the objects lock nests inside it, as FindLocked expects).
/// The census tools and TLG_VKB_CB_AT_DRAW resolve on the engine's render thread at the draw (they read engine objects or thread-local tags while they resolve).
std::atomic<u64> c_late_buffers{0}, c_late_failed{0}, c_late_targets{0}, c_late_images{0};
bool LateImagesOn() {
    static const bool on = [] {
        const char* e = std::getenv("TLG_VKB_LATE_IMAGES");
        const auto set = [](const char* name) { const char* v = std::getenv(name); return v != nullptr && v[0] != 0 && v[0] != '0'; };
        // the draw dump and census print the pass at the capture
        return e != nullptr && e[0] == '1' && ResolveOnRecorder() && !set("TLG_VKB_DRAW_DUMP") && !set("TLG_VKB_DRAW_CENSUS") &&
               !set("TLG_VKB_IMAGE_DUMP_PS");
    }();
    return on;
}
bool ResolveOnRecorder() {
    static const bool on = [] {
        const char* cb = std::getenv("TLG_VKB_CB_AT_DRAW");
        return (cb == nullptr || cb[0] != '1') && Stream::RecorderOn() && !StageCensusOn() && !Core::Vkb::R7CensusOn() &&
               !Core::Vkb::FillReadersOn();
    }();
    return on;
}
/// COORD-1212-bazzite C5c: a draw publishes what it binds (its resolved uses: buffers, images, vertex / index / indirect arguments, record-mode rows) and its targets
/// (attachments, written: load, store and clear included). It cannot when a late resource was not found (it is skipped or resolved again while recording), in a
/// debug dump or capture, or when it is one of the draws that hand work to native AA / frame generation / the HDR output (they record into images of their own).
std::array<std::atomic<u64>, 6> c_draw_unpublished{}; ///< C5c: switch off, not prepared, late resource missing, debug, AA / FG / HDR hand-over, HDR UI format
nlohmann::json DrawPublicationReport() {
    return {{"switch_off", c_draw_unpublished[0].load()}, {"not_prepared", c_draw_unpublished[1].load()}, {"late_missing", c_draw_unpublished[2].load()},
            {"debug", c_draw_unpublished[3].load()}, {"aa_handover", c_draw_unpublished[4].load()}, {"hdr_ui_format", c_draw_unpublished[5].load()}};
}
bool DrawJob::Publish(Stream::UseSink& sink) const {
    static const bool registered = [] { Core::Vkb::Coord::AddReport("c5c_draws_unpublished", DrawPublicationReport); return true; }();
    (void)registered;
    const auto no = [](u32 why) {
        c_draw_unpublished[why].fetch_add(1, std::memory_order_relaxed);
        return false;
    };
    if (!Core::Vkb::Coord::DeclareOn()) {
        return no(0);
    }
    if (!prepared) {
        return no(1);
    }
    if (!prepared_ok) {
        return no(2);
    }
    if (!dump_views.empty() || dump_buffers || capture || debug_id != 0) {
        return no(3);
    }
    if (hdr_out || ps_hash == Core::Vkb::Aa::MotionPassPs || ps_hash == Core::Vkb::Aa::UpscalePs || vs_hash == Core::Vkb::Aa::SmaaVs) {
        return no(4);
    }
    // (the HDR UI hand-over: the recording's own test, less its session check, so a superset: an 11/11/10 colour pass narrower than the draw's viewport)
    if (color_format0 == static_cast<u32>(vk::Format::eB10G11R11UfloatPack32) && pass.color_count == 1 &&
        (fixed_state == nullptr || static_cast<float>(pass.extent.width) < fixed_state->viewports[0].width)) {
        return no(5);
    }
    for (const Stream::Use& u : uses) {
        sink.Add(u);
    }
    for (const Stream::Use& u : attachment_uses) {
        sink.Add(u);
    }
    return true;
}
bool DrawJob::ResolveLate() {
    const u64 alignment = instance->StorageMinAlignment();
    c_late_buffers.fetch_add(late.size(), std::memory_order_relaxed);
    for (const LateBuffer& l : late) {
        Core::Vkb::BufferWindow w;
        const bool found = l.object != 0 ? Core::Vkb::BufferOfObjectFields(l.object, l.id, l.memory, l.bytes, l.offset, l.size, w) : Core::Vkb::FindBuffer(l.offset, l.size, w);
        switch (l.what) {
        case LateBuffer::Stage: {
            if (!found) {
                c_skip_buffer.fetch_add(1, std::memory_order_relaxed);
                c_late_failed.fetch_add(1, std::memory_order_relaxed);
                return false;
            }
            const u64 aligned = w.offset & ~(alignment - 1);
            push.buf_offsets[l.push_index] = static_cast<u8>(w.offset - aligned);
#if defined(__clang__)
            b.buffers[l.slot] = {w.buffer, aligned, l.size + (w.offset - aligned)};
#else // GCC: {..} also matches operator=(VkDescriptorBufferInfo const&) and is ambiguous
            b.buffers[l.slot] = vk::DescriptorBufferInfo{w.buffer, aligned, l.size + (w.offset - aligned)};
#endif
            b.stageable[l.slot] = !w.device && !l.written ? 1 : 0;
            uses.push_back(Stream::BufferUse(w.buffer, w.offset, l.size, l.written));
            if (l.written) {
                Core::Vkb::NoteDrawWrites(l.memory + l.offset, l.size);
            }
            Core::Vkb::NoteBind(1, w, l.size, l.written);
            break;
        }
        case LateBuffer::Vertex:
            if (!found) {
                c_skip_vertex.fetch_add(1, std::memory_order_relaxed);
                c_late_failed.fetch_add(1, std::memory_order_relaxed);
                return false;
            }
            vertex_buffers[l.slot] = w.buffer;
            vertex_offsets[l.slot] = w.offset;
            vertex_sizes[l.slot] = w.device ? 0 : l.size;
            Core::Vkb::NoteBind(2, w, l.size, false);
            uses.push_back(Stream::BufferUse(w.buffer, w.offset, l.size, false));
            break;
        case LateBuffer::Index:
            if (!found || (w.offset % (index_type == vk::IndexType::eUint32 ? 4 : 2)) != 0) {
                c_skip_index.fetch_add(1, std::memory_order_relaxed);
                c_late_failed.fetch_add(1, std::memory_order_relaxed);
                return false;
            }
            index_buffer = w.buffer, index_offset = w.offset;
            index_size = w.device ? 0 : l.size;
            Core::Vkb::NoteBind(3, w, l.size, false);
            uses.push_back(Stream::BufferUse(w.buffer, w.offset, l.size, false));
            break;
        case LateBuffer::Args:
            if (!found || (w.offset & 3) != 0) {
                c_skip_indirect.fetch_add(1, std::memory_order_relaxed);
                c_late_failed.fetch_add(1, std::memory_order_relaxed);
                return false;
            }
            args_buffer = w.buffer, args_offset = w.offset;
            uses.push_back(Stream::BufferUse(w.buffer, w.offset, 20, false));
            break;
        }
    }
    // R2b part 2b: the targets (the pass size comes from them) and the shader images
    if (!late_targets.empty()) {
        c_late_targets.fetch_add(late_targets.size(), std::memory_order_relaxed);
        u32 width = ~0u, height = ~0u, layers = ~0u;
        for (const LateTarget& t : late_targets) {
            Core::Vkb::Attachment a;
            if (!Core::Vkb::AttachmentFor(t.view_id, t.format, vk::CommandBuffer{}, a)) {
                (t.cb == 0xff ? c_skip_depth : c_skip_target).fetch_add(1, std::memory_order_relaxed);
                c_late_failed.fetch_add(1, std::memory_order_relaxed);
                return false;
            }
            if (t.cb == 0xff) {
                pass.depth = a.view;
                pass.depth_has_stencil = a.has_stencil && want_stencil;
            } else {
                pass.colors[t.cb] = a.view;
            }
            attachment_uses.push_back(Stream::ImageUse(a.image, true));
            width = std::min(width, a.extent.width), height = std::min(height, a.extent.height), layers = std::min(layers, a.layers);
        }
#if defined(__clang__)
        pass.extent = {width, height};
#else // GCC: {..} also matches operator=(VkExtent2D const&) and is ambiguous
        pass.extent = vk::Extent2D{width, height};
#endif
        pass.layers = layers;
    }
    c_late_images.fetch_add(late_images.size(), std::memory_order_relaxed);
    for (const LateImage& li : late_images) {
        vk::ImageView view{};
        vk::Image image{};
        if (!Core::Vkb::ViewForCompute(li.view_id, li.type, vk::CommandBuffer{}, view, &image)) {
            c_skip_image.fetch_add(1, std::memory_order_relaxed);
            c_late_failed.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        b.images[li.slot].imageView = view;
        uses.push_back(Stream::ImageUse(image, li.written));
    }
    return true;
}

struct DrawStateCache {
    u64 generation{~0ull};
    VkCommandBuffer cmd{};
    VkPipeline pipeline{};
    bool jittered{};
    std::array<float, 2> jitter{};
    const VkbVulkan::FixedState* fixed{};
    u64 pass_key{~0ull};
    std::array<vk::ColorComponentFlags, VkbAmdGpu::NUM_COLOR_BUFFERS> masks{};
    boost::container::small_vector<vk::VertexInputBindingDescription2EXT, 16> bindings;
    boost::container::small_vector<vk::VertexInputAttributeDescription2EXT, 16> attributes;
    bool vertex_input{};
    boost::container::small_vector<vk::Buffer, 16> vertex_buffers;
    boost::container::small_vector<vk::DeviceSize, 16> vertex_offsets;
    VkBuffer index_buffer{};
    u64 index_offset{~0ull};
    vk::IndexType index_type{};
};
thread_local DrawStateCache t_draw_state; ///< R3b: namespace scope (a batch job resets it)
thread_local VkCommandBuffer t_global_cmd{};
thread_local u64 t_global_generation{~0ull};
/// R3b: the dynamic state a draw's pipeline declares (from the interned fixed state, the pass, the write masks); shared by the draw job and the batch job
void SendDynamicState(vk::CommandBuffer cmd, const VkbVulkan::FixedState& fixed, const Stream::Pass& pass, const std::array<vk::ColorComponentFlags, VkbAmdGpu::NUM_COLOR_BUFFERS>& masks,
                      bool jittered, const std::array<float, 2>& jitter, u64 ps_hash, u32 color_format0) {
    // the dynamic state the pipeline declares, all of it, every draw
    boost::container::small_vector<vk::Viewport, 16> viewports;
    boost::container::small_vector<vk::Rect2D, 16> scissors;
    for (u32 i = 0; i < std::max(fixed.viewport_count, 1u); ++i) {
        vk::Viewport viewport = fixed.viewports[i];
        if (!instance->IsDepthRangeUnrestrictedSupported()) {
            viewport.minDepth = std::max(viewport.minDepth, 0.f);
            viewport.maxDepth = std::min(viewport.maxDepth, 1.f);
        }
        if (fixed.clip_disabled && !fixed.viewport_empty) {
            viewport.x = 0.f;
            viewport.y = 0.f;
            viewport.width = float(std::min<u32>(instance->GetMaxViewportWidth(), 16384));
            viewport.height = float(std::min<u32>(instance->GetMaxViewportHeight(), 16384));
        } else if (jittered) { // F1c: the frame's sub-pixel offset, in pixels (their viewport jitter)
            viewport.x += jitter[0];
            viewport.y += jitter[1];
        }
        viewports.push_back(viewport);
        scissors.push_back(fixed.scissors[i]);
    }
    cmd.setViewportWithCount(viewports);
    cmd.setScissorWithCount(scissors);
    {
        const bool dt = fixed.depth_test && fixed.depth_target && pass.depth;
        const bool st = fixed.stencil_test && fixed.stencil_target && pass.depth_has_stencil;
        Stream::NotePassDraw((pass.depth ? 1u : 0u) | (pass.depth_has_stencil ? 2u : 0u) | (dt ? 4u : 0u) | (st ? 8u : 0u) |
                                 (fixed.depth_bounds_test && pass.depth ? 16u : 0u) | (dt && fixed.depth_write && !fixed.depth_clear ? 32u : 0u),
                             ps_hash, color_format0, viewports[0], scissors[0]);
    }
    static const u64 test_nodepth_ps = [] { const char* e = std::getenv("TLG_VKB_TEST_NODEPTH_PS"); return e != nullptr ? std::strtoull(e, nullptr, 16) : 0ull; }(); // note 41, test
    const bool depth_test = fixed.depth_test && fixed.depth_target && pass.depth && !(test_nodepth_ps != 0 && ps_hash == test_nodepth_ps);
    cmd.setDepthTestEnable(depth_test);
    cmd.setDepthWriteEnable(depth_test && fixed.depth_write && !fixed.depth_clear);
    cmd.setDepthCompareOp(depth_test ? fixed.depth_compare : vk::CompareOp::eAlways);
    if (instance->IsDepthBoundsSupported()) {
        cmd.setDepthBoundsTestEnable(fixed.depth_bounds_test && pass.depth);
        cmd.setDepthBounds(fixed.depth_bounds_min, fixed.depth_bounds_max);
    }
    // note 41, test only: TLG_VKB_TEST_SHADOW_BIAS=<constant>,<slope>: that bias on every draw into a pass without color targets
    static const std::array<float, 2> test_bias = [] {
        std::array<float, 2> r{0.0f, 0.0f};
        if (const char* e = std::getenv("TLG_VKB_TEST_SHADOW_BIAS")) {
            std::sscanf(e, "%f,%f", &r[0], &r[1]);
        }
        return r;
    }();
    static const float test_eq_bias = [] { const char* e = std::getenv("TLG_VKB_TEST_EQ_BIAS"); return e != nullptr ? static_cast<float>(std::atof(e)) : 0.0f; }();
    if (test_eq_bias != 0.0f && pass.color_count > 0 && fixed.depth_test && !fixed.depth_write) {
        cmd.setDepthBiasEnable(true);
        cmd.setDepthBias(test_eq_bias, 0.0f, 0.0f);
    } else if ((test_bias[0] != 0.0f || test_bias[1] != 0.0f) && pass.color_count == 0) {
        cmd.setDepthBiasEnable(true);
        cmd.setDepthBias(test_bias[0], 0.0f, test_bias[1]);
    } else {
        cmd.setDepthBiasEnable(fixed.depth_bias);
        cmd.setDepthBias(fixed.depth_bias_constant, fixed.depth_bias_clamp, fixed.depth_bias_slope);
    }
    const bool stencil_test = fixed.stencil_test && fixed.stencil_target && pass.depth_has_stencil;
    cmd.setStencilTestEnable(stencil_test);
    cmd.setStencilOp(vk::StencilFaceFlagBits::eFront, fixed.stencil_front_ops.fail_op, fixed.stencil_front_ops.pass_op, fixed.stencil_front_ops.depth_fail_op,
                     fixed.stencil_front_ops.compare_op);
    cmd.setStencilOp(vk::StencilFaceFlagBits::eBack, fixed.stencil_back_ops.fail_op, fixed.stencil_back_ops.pass_op, fixed.stencil_back_ops.depth_fail_op,
                     fixed.stencil_back_ops.compare_op);
    cmd.setStencilReference(vk::StencilFaceFlagBits::eFront, fixed.stencil_reference[0]);
    cmd.setStencilReference(vk::StencilFaceFlagBits::eBack, fixed.stencil_reference[1]);
    cmd.setStencilWriteMask(vk::StencilFaceFlagBits::eFront, fixed.stencil_clear ? 0u : fixed.stencil_write_mask[0]);
    cmd.setStencilWriteMask(vk::StencilFaceFlagBits::eBack, fixed.stencil_clear ? 0u : fixed.stencil_write_mask[1]);
    cmd.setStencilCompareMask(vk::StencilFaceFlagBits::eFront, fixed.stencil_compare_mask[0]);
    cmd.setStencilCompareMask(vk::StencilFaceFlagBits::eBack, fixed.stencil_compare_mask[1]);
    cmd.setCullMode(fixed.cull_mode);
    cmd.setFrontFace(fixed.front_face);
    const bool restart = fixed.primitive_restart && (instance->IsListRestartSupported() || !fixed.list_topology) &&
                         (instance->IsPatchListRestartSupported() || !fixed.patch_list_topology);
    cmd.setPrimitiveRestartEnable(restart);
    cmd.setRasterizerDiscardEnable(fixed.rasterizer_discard);
    cmd.setLineWidth(1.0f);
    cmd.setBlendConstants(fixed.blend_constants.data());
    if (instance->IsDynamicColorWriteMaskSupported() && pass.color_count != 0) {
        cmd.setColorWriteMaskEXT(0, std::span<const vk::ColorComponentFlags>{masks.data(), pass.color_count});
    }
    }

/// R3b: the record-mode draws of one pass, recorded together: the hazards of all and the pass once, then per draw only what changed (pipeline, dynamic state,
/// index buffer), the push constants (the row base) and the draw.
struct BatchDraw {
    vk::Pipeline pipeline{};
    vk::PipelineLayout layout{};
    const VkbVulkan::FixedState* fixed{};
    std::array<vk::ColorComponentFlags, VkbAmdGpu::NUM_COLOR_BUFFERS> masks{};
    VkbShader::PushData push{};
    vk::Buffer index_buffer{};
    u64 index_offset{};
    vk::IndexType index_type{};
    u64 index_size{}; ///< in place (staged by the recorder), 0 on a device copy
    vk::Buffer args_buffer{}; ///< an indirect draw's arguments (else null)
    u64 args_offset{};
    u32 count{}, first{}, instances{1};
    s32 vertex_offset{};
    u64 ps_hash{};
    u32 color_format0{};
    bool jittered{};
    std::array<float, 2> jitter{};
    vk::Pipeline pipeline_row{}; ///< G1: the draw-row twin's pipeline (null: none; the draw goes alone)
};
std::atomic<u64> c_batches{0}, c_batch_draws{0};
std::atomic<u64> c_flush_by[3]{}; ///< R3b: batches cut by another job / submit (0), by a pass change (1), at the pass's end (2)
thread_local u32 t_flush_reason = 0;
/// GPU costs: the same mesh has the same number in every frame
u64 MeshOf(vk::Buffer indices, u64 offset, u32 first) {
    return (reinterpret_cast<u64>(static_cast<VkBuffer>(indices)) * 0x9e3779b97f4a7c15ull ^ offset) * 0x100000001b3ull ^ first;
}
struct BatchJob final : Stream::Job {
    Stream::Pass pass{};
    u64 engine_dsv{}, engine_rtv0{}; ///< R7 step C: the engine views the pass was made from
    u64 engine_rtvs{}; ///< G2: all its colour targets
    u64 serial{};
    boost::container::small_vector<Stream::Use, 9> attachment_uses;
    std::vector<Stream::Use> uses;
    std::vector<BatchDraw> draws;
    vk::Format depth_format{};          ///< G2 verify: the pass's depth format (the pipelines')
    Core::Vkb::Indirect::Plan plan;     ///< G2: the indirect groups of a depth-only shadow batch (made at the flush; invalid: per draw)
    u8 PassKind() const override {
        return PassKindOf(pass);
    }
    u16 PassShape() const override {
        return static_cast<u16>(pass.color_count << 1 | (pass.depth ? 1 : 0));
    }
    /// COORD-1212-bazzite C5c: a batch publishes its resolved uses and its targets. Not in G2 verify mode (it draws into shared twin images of its own). The
    /// planned indirect commands ride in the host ring (written by the CPU at the flush, read by this batch only).
    bool Publish(Stream::UseSink& sink) const override {
        if (!Core::Vkb::Coord::DeclareOn() || Core::Vkb::Indirect::Mode() == 2 || draws.empty()) {
            return false;
        }
        for (const Stream::Use& u : uses) {
            sink.Add(u);
        }
        for (const Stream::Use& u : attachment_uses) {
            sink.Add(u);
        }
        return true;
    }
    void Run(vk::CommandBuffer cmd) override {
        for (BatchDraw& d : draws) { // V4h: an index buffer read in place gets its copy in front of the submission
            if (d.index_size != 0) {
                (void)Stream::StageRead(d.index_buffer, d.index_offset, d.index_size);
            }
        }
        if (!Stream::LegacyBarriersOn()) {
            (void)Stream::Hazard(cmd, std::span<const Stream::Use>{uses.data(), uses.size()});
        }
        t_draw_state = {}; // the plain draws after the batch send their state again
        cmd.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, draws.front().layout, 0, Core::Vkb::Indexed::Set(), {});
        t_global_cmd = static_cast<VkCommandBuffer>(cmd), t_global_generation = Stream::RecordingGeneration();
        cmd.setVertexInputEXT({}, {}); // the cascades' vertex shaders fetch their vertices themselves (no attributes)
        vk::Pipeline pipeline{};
        const VkbVulkan::FixedState* fixed{};
        const std::array<vk::ColorComponentFlags, VkbAmdGpu::NUM_COLOR_BUFFERS>* masks{};
        bool jittered{};
        std::array<float, 2> jitter{};
        vk::Buffer index_buffer{};
        u64 index_offset{~0ull};
        vk::IndexType index_type{};
        const auto reset_state = [&] {
            pipeline = vk::Pipeline{}, fixed = nullptr, masks = nullptr, jittered = false, jitter = {}, index_buffer = vk::Buffer{}, index_offset = ~0ull, index_type = {};
        };
        const auto state_of = [&](const BatchDraw& d, vk::Pipeline p) {
            if (p != pipeline) {
                cmd.bindPipeline(vk::PipelineBindPoint::eGraphics, p);
                pipeline = p;
            }
            if (d.fixed != fixed || masks == nullptr || *masks != d.masks || d.jittered != jittered || d.jitter != jitter) {
                SendDynamicState(cmd, *d.fixed, pass, d.masks, d.jittered, d.jitter, d.ps_hash, d.color_format0);
                fixed = d.fixed, masks = &d.masks, jittered = d.jittered, jitter = d.jitter;
            }
            cmd.pushConstants(d.layout, VkbVulkan::Vkb::AllGraphicsStageBits, 0, sizeof(d.push), &d.push);
        };
        const auto draw_one = [&](const BatchDraw& d) { // the per-draw way
            state_of(d, d.pipeline);
            if (Core::SceneCapture::IndexedTap::Path()) [[unlikely]]
                Core::SceneCapture::IndexedTap::Draw(d.pipeline, pass, d.push.row_base, bool(d.args_buffer), d.args_buffer ? d.args_offset : d.first, d.args_buffer ? 0u : d.count);
            if (d.index_buffer != index_buffer || d.index_offset != index_offset || d.index_type != index_type) {
                cmd.bindIndexBuffer(d.index_buffer, d.index_offset, d.index_type);
                index_buffer = d.index_buffer, index_offset = d.index_offset, index_type = d.index_type;
            }
            if (render::NoDraws(Stream::InQuery())) {
            } else if (d.args_buffer) {
                cmd.drawIndexedIndirect(d.args_buffer, d.args_offset, 1, 20);
            } else {
                cmd.drawIndexed(d.count, d.instances, d.first, d.vertex_offset, 0);
            }
            if (Stream::Costing() > 1) [[unlikely]] {
                Stream::CostStamp(cmd, Core::Vkb::GpuCosts::Draw, MeshOf(d.index_buffer, d.index_offset, d.first), reinterpret_cast<u64>(static_cast<VkPipeline>(d.pipeline)), d.args_buffer ? 0 : d.count * d.instances);
            }
        };
        const auto draw_planned = [&] { // G2: one indirect draw per group, then the draws that go alone
            for (const Core::Vkb::Indirect::Group& g : plan.groups) {
                const BatchDraw& d = draws[g.rep];
                state_of(d, d.pipeline_row);
                if (d.index_buffer != index_buffer || index_offset != 0 || d.index_type != index_type) {
                    cmd.bindIndexBuffer(d.index_buffer, 0, d.index_type);
                    index_buffer = d.index_buffer, index_offset = 0, index_type = d.index_type;
                }
                if (!render::NoDraws(Stream::InQuery())) cmd.drawIndexedIndirect(plan.args, g.args_offset, g.count, 20);
                if (Stream::Costing() > 1) [[unlikely]] {
                    Stream::CostStamp(cmd, Core::Vkb::GpuCosts::Draw, 0, reinterpret_cast<u64>(static_cast<VkPipeline>(d.pipeline_row)), g.count);
                }
            }
            for (const u32 i : plan.alone) {
                draw_one(draws[i]);
            }
        };
        if (plan.valid && Core::Vkb::Indirect::VerifyThis()) { // G2 verify: the old way into twin A, the indirect way into twin B, both cleared alike; compared later
            Stream::BreakPass(cmd);
            const vk::CompareOp op = draws.front().fixed->depth_compare;
            const float clear = op == vk::CompareOp::eGreater || op == vk::CompareOp::eGreaterOrEqual ? 0.0f : 1.0f;
            bool ok = Core::Vkb::Indirect::BeginTwin(cmd, 0, depth_format, pass.depth_has_stencil, pass.extent, pass.layers, clear);
            if (ok) {
                reset_state();
                for (const BatchDraw& d : draws) {
                    draw_one(d);
                }
                Core::Vkb::Indirect::EndTwin(cmd);
                ok = Core::Vkb::Indirect::BeginTwin(cmd, 1, depth_format, pass.depth_has_stencil, pass.extent, pass.layers, clear);
            }
            if (ok) {
                reset_state();
                draw_planned();
                Core::Vkb::Indirect::EndTwin(cmd);
                Core::Vkb::Indirect::FinishVerify(cmd, Stream::RecordingValue(), static_cast<u32>(draws.size()), static_cast<u32>(plan.groups.size()));
            } else {
                Core::Vkb::Indirect::AbortVerify();
            }
            reset_state();
        }
        if (Stream::UsePass(cmd, pass, std::span<const Stream::Use>{attachment_uses.data(), attachment_uses.size()})) {
            c_new_passes.fetch_add(1, std::memory_order_relaxed);
        }
        const bool g0 = Core::G0Census::On();
        const u64 g0_pass = g0 ? Core::G0Census::PassKey(pass) : 0;
        for (const BatchDraw& d : draws) {
            if (!g0) {
                break;
            }
            // G0 census: this draw as an indirect-draw candidate
            u64 bucket = reinterpret_cast<u64>(static_cast<VkPipeline>(d.pipeline)) * 0x9e3779b97f4a7c15ull ^ reinterpret_cast<u64>(d.fixed);
            for (const auto m : d.masks) {
                bucket = bucket * 31 + static_cast<u32>(m);
            }
            bucket = bucket * 31 + (d.jittered ? 1 : 0);
            Core::G0Census::NoteDraw(g0_class, g0_pass, bucket, reinterpret_cast<u64>(static_cast<VkPipeline>(d.pipeline)), reinterpret_cast<u64>(d.fixed),
                                     reinterpret_cast<u64>(static_cast<VkBuffer>(d.index_buffer)), static_cast<u32>(d.index_type), d.index_offset,
                                     static_cast<bool>(d.args_buffer), true);
        }
        if (plan.valid) {
            draw_planned();
        } else {
            for (const BatchDraw& d : draws) {
                draw_one(d);
            }
        }
        t_draw_state = {};
        c_batches.fetch_add(1, std::memory_order_relaxed);
        c_batch_draws.fetch_add(draws.size(), std::memory_order_relaxed);
    }
};
thread_local BatchJob* t_batch = nullptr; ///< R7 step D: a plain pointer (owned; enqueued at the flush)
/// G2 (TLG_VKB_GPU_SHADOWS): the indirect groups of a depth-only batch, on the thread that flushes it. A draw joins a group when it has a draw-row twin, is not the
/// engine's own indirect draw and its index window starts on an index; the group key is everything the per-draw way would bind or send for it (pipeline, dynamic
/// state, push data but the row base, index buffer and type). The whole batch stays per draw unless every draw is order-safe (depth only, see OrderSafe).
void PlanIndirect(BatchJob& b) {
    namespace I = Core::Vkb::Indirect;
    if (b.pass.color_count != 0 || !b.pass.depth) {
        return;
    }
    for (const BatchDraw& d : b.draws) {
        if (d.fixed == nullptr || !I::OrderSafe(*d.fixed)) {
            I::NoteBatch(static_cast<u32>(b.draws.size()), 0, 0, true);
            return;
        }
    }
    std::vector<I::Entry> entries(b.draws.size());
    u32 joining = 0;
    for (u32 i = 0; i < b.draws.size(); ++i) {
        const BatchDraw& d = b.draws[i];
        const u64 elem = d.index_type == vk::IndexType::eUint32 ? 4 : 2;
        const u64 first = d.index_offset / elem + d.first;
        I::Entry& e = entries[i];
        // (an index window read in place is moved to the staging ring at record time (StageRead): it goes alone, as the plan's offsets are of the game buffer)
        e.join = d.pipeline_row && !d.args_buffer && d.index_buffer && d.index_size == 0 && (d.index_offset % elem) == 0 && first <= 0xffffffffull;
        if (!e.join) {
            continue;
        }
        VkbShader::PushData push = d.push;
        push.row_base = 0;
        u64 h = 0xcbf29ce484222325ull;
        const auto mix = [&h](u64 v) { h = (h ^ v) * 0x100000001b3ull; };
        mix(reinterpret_cast<u64>(static_cast<VkPipeline>(d.pipeline_row)));
        mix(reinterpret_cast<u64>(d.fixed));
        for (const auto m : d.masks) {
            mix(static_cast<u32>(m));
        }
        u64 jw;
        std::memcpy(&jw, d.jitter.data(), 8);
        mix(d.jittered ? jw ^ 1 : 0);
        const u8* pb = reinterpret_cast<const u8*>(&push);
        for (u32 k = 0; k + 8 <= sizeof(push); k += 8) {
            u64 w;
            std::memcpy(&w, pb + k, 8);
            mix(w);
        }
        mix(reinterpret_cast<u64>(static_cast<VkBuffer>(d.index_buffer)));
        mix(static_cast<u64>(d.index_type));
        e.key = h;
        e.index_count = d.count, e.instance_count = d.instances, e.first_index = static_cast<u32>(first), e.vertex_offset = d.vertex_offset, e.row_base = d.push.row_base;
        ++joining;
    }
    if (joining == 0) {
        I::NoteBatch(static_cast<u32>(b.draws.size()), 0, static_cast<u32>(b.draws.size()), false);
        return;
    }
    const Stream::Slice args = RowSlice(static_cast<u64>(joining) * 20);
    I::BuildPlan(entries, args.buffer, args.offset, args.data, b.plan);
    I::NoteBatch(static_cast<u32>(b.draws.size()), static_cast<u32>(b.plan.groups.size()), static_cast<u32>(b.plan.alone.size()), false);
}
bool BatchMatches(u64 ctx) {
    return t_batch && !t_batch->draws.empty() && t_batch->engine_dsv == Rd<u64>(ctx, CtxDepthStencilView) && t_batch->engine_rtv0 == Rd<u64>(ctx, CtxRenderTargets) &&
           t_batch->engine_dsv != 0 && (!RecordAll() || t_batch->engine_rtvs == RtvHash(ctx));
}
u64 CurrentBatchSerial() {
    return t_batch ? t_batch->serial : 0;
}

/// G1 (scene on the GPU, the CPU part of "raw capture"): a cascade row from per-thread tables by engine object id. An engine id (+0x10) is never used again after its
/// object is deleted, and our answer for an id (its device buffer and window, its view, its sampler, their global-set slots) changes only when that object is deleted;
/// so an entry checked by (id, object pointer, the memory word it was made from) holds for the object's life, without the global memo epochs (which bump ~1.5 times a
/// frame). Only device answers are kept (ring windows move every submission: by arithmetic per draw). Hazards once per object per batch; no shared counters per draw.
/// Switches: TLG_VKB_FAST_ROW (default on since 2026-11-21, =0 off), TLG_VKB_FAST_ROW_VERIFY=1 (both rows made, the old one drawn, differences counted).
struct FastBuf {
    u64 id{}, object{}, buffer{}, memory{};
    u32 gen{};
    u64 epoch{};
    vk::Buffer vk_buffer{};
    u32 slot{}, offset{}, size{};
    u64 use_offset{}, use_size{};
    u64 serial{};
    bool device{};
};
struct FastImg {
    u64 id{}, object{};
    u32 gen{};
    u64 epoch{};
    u32 want{}, key{}, slot{};
    vk::Image image{};
    u64 serial{};
    u64 swap{}; ///< Core::Vkb::SwapEpoch at the lookup (button icons: the same view id can give another view)
};
struct FastSmp {
    u64 id{}, object{};
    u32 depth{}, slot{};
};
struct FastTables {
    std::vector<FastBuf> bufs = std::vector<FastBuf>(1u << 16);
    std::vector<FastBuf> idx = std::vector<FastBuf>(1u << 15);
    std::vector<FastImg> imgs = std::vector<FastImg>(1u << 14);
    std::vector<FastSmp> smps = std::vector<FastSmp>(1u << 12);
    u64 hits{}, misses{}, rows{}, ring{};
};
thread_local FastTables* t_fast = nullptr;
thread_local bool t_fast_verifying = false;
std::atomic<u64> c_fast_hits{0}, c_fast_misses{0}, c_fast_rows{0}, c_fast_ring{0}, c_fast_verify{0}, c_fast_verify_diff{0}, c_fast_refused{0};
inline FastTables& Fast() {
    if (t_fast == nullptr) {
        t_fast = new FastTables();
    }
    return *t_fast;
}
inline u32 FastHash(u64 id, u64 extra = 0) {
    return static_cast<u32>(((id ^ (extra * 0x9e3779b97f4a7c15ull)) * 0xff51afd7ed558ccdull) >> 40);
}
bool FastRowOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_FAST_ROW"); return e == nullptr || e[0] != '0'; }();
    return on;
}
/// G3 (TLG_VKB_ROW_BY_POINTER=1, off: verified 0 differences in 6.58 M rows, but no fps (106.9 off / 106.2 on, 2026-11-21)): buffer views, images and index buffers found by their pointer in the context, checked by the pointer's
/// generation (native_vkb_objects.h) and the global set's free epoch, without reading the engine objects (each a likely cache miss)
bool RowByPointer() {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_ROW_BY_POINTER"); return e != nullptr && e[0] == '1'; }();
    return on;
}
bool FastRowVerify() {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_FAST_ROW_VERIFY"); return e != nullptr && e[0] == '1'; }();
    return on;
}
void FastPublish(FastTables& f) {
    if ((++f.rows & 1023) == 0) {
        c_fast_rows.fetch_add(1024, std::memory_order_relaxed);
        c_fast_hits.fetch_add(std::exchange(f.hits, 0), std::memory_order_relaxed);
        c_fast_misses.fetch_add(std::exchange(f.misses, 0), std::memory_order_relaxed);
        c_fast_ring.fetch_add(std::exchange(f.ring, 0), std::memory_order_relaxed);
    }
}
/// C8d (P-A5): `Native`: the objects come from a native draw's decoded stage (`so`, per Source in the stage's order, as DecodeFromDesc fills it) instead of the
/// context's slots, and an owned constant block goes through OwnedSlice; everything else is the same code (the context instantiation is FastRow as before).
template <bool Native>
bool FastRowT(u64 ctx, const StageObjects* so, const Stage& st, u32* row, boost::container::small_vector<Stream::Use, 64>& uses, u64 serial) {
    const ReadSite read_site{RS::Row}; // r3g5 H1
    const Core::Vkb::ReaderTagScope reader_tag{st.info ? (st.info->pgm_hash & ~(1ull << 63)) | u64{st.index & 1} << 63 : 0, st.shader}; // r3g6/r3g7 atlas reader census
    (void)ctx, (void)so; // (each instantiation reads one of them)
    using BT = VkbShader::BufferType;
    FastTables& f = Fast();
    const auto& info = *st.info;
    u32 at = st.row_start;
    for (u32 i = 0; i < st.buffers.size(); ++i) {
        const Source& src = st.buffers[i];
        const auto& desc = info.buffers[i];
        if (desc.buffer_type == BT::GdsBuffer) {
            row[at++] = Core::Vkb::Indexed::BufferSlot(Stream::GdsBuffer());
            // C6a (D16): the GDS is a resource like any other (counters a shader writes order later users): used, so declared and barriered
            uses.push_back(Stream::BufferUse(Stream::GdsBuffer(), 0, VK_WHOLE_SIZE, desc.is_written));
            continue;
        }
        if (desc.buffer_type == BT::ClipPlanes) {
            row[at++] = Core::Vkb::Indexed::BufferSlot(Stream::NullBuffer());
            continue;
        }
        if (desc.buffer_type != BT::Guest || src.cls != Source::Class::Slot || (src.kind != 1 && src.kind != 3)) {
            return false;
        }
        u64 object = 0;
        if constexpr (Native) {
            if (const std::span<const u8> owned = i < so->owned.size() ? so->owned[i] : std::span<const u8>{}; !owned.empty()) { // C8d: the draw's own bytes
                const Stream::Slice slice = OwnedSlice(owned, 0, i < so->owned_hash.size() ? so->owned_hash[i] : 0);
                row[at++] = Core::Vkb::Indexed::BufferSlot(slice.buffer);
                row[at++] = static_cast<u32>(slice.offset);
                row[at++] = static_cast<u32>(owned.size());
                uses.push_back(Stream::BufferUse(slice.buffer, slice.offset, owned.size(), false));
                continue;
            }
            object = i < so->buffers.size() ? so->buffers[i] : 0;
        } else {
            object = SlotObject(ctx, st.index, src.kind, src.slot);
        }
        if (object == 0) {
            return false;
        }
        if (src.kind == 3) { // a constant buffer: renamed by the engine at every update, so its current data per draw (as the old row)
            const u64 address = static_cast<u64>(Rd<u32>(object, 0x60)) | static_cast<u64>(Rd<u32>(object, 0x64) & 0xffu) << 32;
            const u64 size = Rd<u32>(object, 0x180);
            if (address == 0 || size == 0) {
                return false;
            }
            Core::Vkb::BufferWindow w;
            const bool in_ring = Core::Vkb::ConstantInRing(address, size, w);
            if (in_ring) {
                Core::TestDelay::TwinRead(3, address, size); // stage 2 census: frame-ring constants (FastRow)
            }
            if (!in_ring) {
                if (size > 65536) {
                    return false;
                }
                if (Core::Vkb::R7NoCopy()) { // bound / bisect (TLG_VKB_R7_NO_CB_COPY=1): in place, not copied
                    if (!Core::Vkb::FindBuffer(address, size, w) || !w.buffer || (w.offset & 3) != 0) {
                        return false;
                    }
                    row[at++] = Core::Vkb::Indexed::BufferSlot(w.buffer);
                    row[at++] = static_cast<u32>(w.offset);
                    row[at++] = static_cast<u32>(size);
                    uses.push_back(Stream::BufferUse(w.buffer, w.offset, size, false));
                    continue;
                }
                if (t_fast_verifying) { // (verify: the old row made its own copy; this entry is not compared)
                    row[at++] = ~0u, row[at++] = ~0u, row[at++] = ~0u;
                    continue;
                }
                Core::TestDelay::TwinRead(2, address, size); // stage 2 census: FastRow copy
                const Stream::Slice slice = RowSlice(size);
                std::memcpy(slice.data, reinterpret_cast<const void*>(address), size);
                w.buffer = slice.buffer, w.offset = slice.offset, w.device = false;
            }
            if (!w.buffer || (w.offset & 3) != 0) {
                return false;
            }
            row[at++] = Core::Vkb::Indexed::BufferSlot(w.buffer);
            row[at++] = static_cast<u32>(w.offset);
            row[at++] = static_cast<u32>(size);
            uses.push_back(Stream::BufferUse(w.buffer, w.offset, size, false));
            continue;
        }
        // a buffer view
        static const bool dead_check = [] { const char* v = std::getenv("TLG_VKB_DEAD_VIEW_CHECK"); return v != nullptr && v[0] == '1'; }();
        // the guard (default on since 2026-12-01, owner: the A15 race stays possible, so a dead view is dropped and logged instead of crashing the
        // GPU; TLG_VKB_DEAD_VIEW_GUARD=0 off): a bound view that is dead or points at a dead / implausible buffer. The debug mode adds the prints
        // and the last-good bookkeeping (race hunt 2026-12-01).
        static const bool dead_guard = [] { const char* v = std::getenv("TLG_VKB_DEAD_VIEW_GUARD"); return v == nullptr || v[0] != '0'; }();
        if (dead_check || dead_guard) {
            const u32 refs = Rd<u32>(object, 8);
            const u64 vb = Rd<u64>(object, 0x30);
            const bool vb_ok = vb >= 0x10000 && vb < (1ull << 40);
            const u32 vb_refs = vb_ok ? Rd<u32>(vb, 8) : 0;
            struct Seen { u64 object, id, buffer, serial, vt; };
            static Seen last_good[2][128];
            static std::atomic<u32> dead_logged{0};
            if (refs == 0xdeadc0deu || !vb_ok || vb_refs == 0xdeadc0deu) {
                TLG_RARE("dead_view_bound", "stage {} slot {} vs {:08x}: view {:#x} refs {:#x} buffer {:#x} refs {:#x} (draw dropped; the A15 G-buffer race)", st.index,
                         src.slot, static_cast<u32>(info.pgm_hash), object, refs, vb, vb_refs);
                if (!dead_check) {
                    return false;
                }
                if (const Seen& g = last_good[st.index & 1][src.slot & 127]; dead_logged.fetch_add(1) < 8) {
                    std::fprintf(stdout, "Dead view slot %u: vs %08x ps-stage %u; last good view %llx id %llx buffer %llx vt %llx at serial %llu\n", src.slot,
                                 static_cast<u32>(info.pgm_hash), st.index, static_cast<unsigned long long>(g.object), static_cast<unsigned long long>(g.id),
                                 static_cast<unsigned long long>(g.buffer), static_cast<unsigned long long>(g.vt), static_cast<unsigned long long>(g.serial));
                }
                const u64 base = Core::NativeDraw::ImageBase();
                const auto guest = [base](u64 v) { return v >= base && v < base + 0x8000000 ? v - base + 0x1000000 : v; };
                std::fprintf(stdout, "Dead view: serial %llu stage %u slot %u view %llx refs %x vt %llx id %llx kind %u buffer %llx refs %x vt %llx\n",
                             static_cast<unsigned long long>(serial), st.index, src.slot, static_cast<unsigned long long>(object), refs,
                             static_cast<unsigned long long>(guest(Rd<u64>(object, 0))), static_cast<unsigned long long>(Rd<u64>(object, 0x10)),
                             Rd<u32>(object, 0x44), static_cast<unsigned long long>(vb), vb_refs,
                             static_cast<unsigned long long>(vb_ok ? guest(Rd<u64>(vb, 0)) : 0));
                std::fflush(stdout);
                return false;
            }
            if (dead_check) {
                const u64 base = Core::NativeDraw::ImageBase();
                Seen& g = last_good[st.index & 1][src.slot & 127];
                Core::Vkb::NoteBound(object, st.index, src.slot, static_cast<u32>(info.pgm_hash));
                g = {object, Rd<u64>(object, 0x10), vb, serial, Rd<u64>(object, 0) - base + 0x1000000};
            }
        }
        const bool by_pointer = RowByPointer();
        const u32 gen = by_pointer ? Core::Vkb::ObjectPointerGen(object) : 0;
        const u64 epoch = by_pointer ? Core::Vkb::Indexed::Epoch() : 0;
        FastBuf* hit = nullptr;
        if (by_pointer) {
            FastBuf& p = f.bufs[FastHash(object) & (f.bufs.size() - 1)];
            if (p.object == object && p.gen == gen && p.epoch == epoch && p.vk_buffer) {
                hit = &p;
            }
        }
        const u64 id = hit != nullptr ? hit->id : Rd<u64>(object, 0x10);
        const u64 buffer = hit != nullptr ? hit->buffer : Rd<u64>(object, 0x30);
        const u64 memory = hit != nullptr ? hit->memory : (buffer != 0 ? Rd<u64>(buffer, 0x30) : 0);
        FastBuf& e = hit != nullptr ? *hit : f.bufs[FastHash(by_pointer ? object : id) & (f.bufs.size() - 1)];
        if (hit != nullptr || (!by_pointer && e.id == id && e.object == object && e.buffer == buffer && e.memory == memory && e.vk_buffer)) {
            ++f.hits;
        } else {
            ++f.misses;
            if (Rd<u32>(object, 0x44) != 1 && Rd<u32>(object, 0x44) != 0xb) {
                return false;
            }
            const u64 bytes = buffer != 0 ? Rd<u32>(buffer, 0x180) : 0;
            u64 offset = 0, size = bytes;
            ViewRangeP(object, true, buffer, bytes, offset, size);
            Core::Vkb::BufferWindow w;
            if (bytes == 0) {
                return false;
            }
            if (Core::Vkb::BufferInRing(memory + offset, size, w)) { // ring data moves every submission: by arithmetic, not kept
                ++f.ring;
                Core::TestDelay::TwinRead(5, memory + offset, size); // stage 2 census: buffer view in the ring (FastRow)
                if (!w.buffer || (w.offset & 3) != 0) {
                    return false;
                }
                row[at++] = Core::Vkb::Indexed::BufferSlot(w.buffer);
                row[at++] = static_cast<u32>(w.offset);
                row[at++] = static_cast<u32>(size);
                uses.push_back(Stream::BufferUse(w.buffer, w.offset, size, false));
                continue;
            }
            if (!BufferOfObjectP(buffer, offset, size, w) || !w.device || !w.buffer || (w.offset & 3) != 0) {
                return false;
            }
            const u32 slot = Core::Vkb::Indexed::BufferSlot(w.buffer);
            if (slot == 0) {
                return false;
            }
            e = {id, object, buffer, memory, gen, epoch, w.buffer, slot, static_cast<u32>(w.offset), static_cast<u32>(size), w.offset, size, 0, true};
            Core::TestDelay::TwinRead(6, memory + offset, size); // stage 2 census: buffer view, device copy (FastRow miss; hits are not re-read)
        }
        row[at++] = e.slot;
        row[at++] = e.offset;
        row[at++] = e.size;
        if (e.serial != serial) { // its hazard once per batch
            uses.push_back(Stream::BufferUse(e.vk_buffer, e.use_offset, e.use_size, false));
            e.serial = serial;
        }
    }
    for (u32 i = 0; i < st.images.size(); ++i) {
        const Source& src = st.images[i];
        u64 object = 0;
        if constexpr (Native) {
            object = src.cls == Source::Class::Slot && src.kind == 1 && i < so->images.size() ? so->images[i] : 0;
        } else {
            object = src.cls == Source::Class::Slot && src.kind == 1 ? SlotObject(ctx, st.index, 1, src.slot) : 0;
        }
        if (object == 0) {
            return false;
        }
        const u32 want = static_cast<u32>(st.image_types[i]);
        const u32 key = info.images[i].array_key;
        const bool written = info.images[i].is_written;
        const bool by_pointer = RowByPointer();
        const u32 gen = by_pointer ? Core::Vkb::ObjectPointerGen(object) : 0;
        const u64 epoch = by_pointer ? Core::Vkb::Indexed::Epoch() : 0;
        const u64 swap = Core::Vkb::SwapEpoch();
        FastImg& e = f.imgs[FastHash(object, want | key << 8) & (f.imgs.size() - 1)];
        if (e.object == object && e.want == want && e.key == key && e.slot != 0 && e.swap == swap &&
            (by_pointer ? (e.gen == gen && e.epoch == epoch) : e.id == Rd<u64>(object, 0x10))) {
            ++f.hits;
        } else {
            ++f.misses;
            const u64 id = Rd<u64>(object, 0x10);
            vk::ImageView view{};
            vk::Image image{};
            if (!Core::Vkb::ViewForCompute(id, st.image_types[i], vk::CommandBuffer{}, view, &image)) {
                return false;
            }
            const u32 slot = Core::Vkb::Indexed::ImageSlot(key, view);
            if (slot == 0) {
                return false;
            }
            e = {id, object, gen, epoch, want, key, slot, image, 0, swap};
        }
        row[at++] = e.slot;
        if (written || e.serial != serial) {
            uses.push_back(Stream::ImageUse(e.image, written));
            e.serial = serial;
        }
    }
    for (u32 i = 0; i < st.samplers.size(); ++i) {
        const bool is_depth_s = i < info.samplers.size() && info.samplers[i].is_depth;
        const Core::Vkb::Aa::SamplerLook own = Core::Vkb::Aa::ForSampler(t_row_look, is_depth_s);
        if (st.constant_samplers[i]) {
            row[at++] = Core::Vkb::Indexed::SamplerSlot(ConstantSamplerFor(st, i, is_depth_s, own));
            continue;
        }
        const Source& src = st.samplers[i];
        u64 object = 0;
        if constexpr (Native) {
            object = src.cls == Source::Class::Slot && src.kind == 2 && i < so->samplers.size() ? so->samplers[i] : 0;
        } else {
            object = src.cls == Source::Class::Slot && src.kind == 2 ? SlotObject(ctx, st.index, 2, src.slot) : 0;
        }
        if (object == 0) {
            return false;
        }
        const u64 id = Rd<u64>(object, 0x10);
        const u32 depth = i < info.samplers.size() && info.samplers[i].is_depth ? 1 : 0;
        const u32 look_key = static_cast<u32>(static_cast<u16>(own.bias_q)) << 16 | (own.aniso & 0x7fffu) << 1 | depth;
        FastSmp& e = f.smps[FastHash(id, look_key + 1) & (f.smps.size() - 1)];
        if (e.id == id && e.object == object && e.depth == look_key && e.slot != 0) {
            ++f.hits;
        } else {
            ++f.misses;
            const vk::Sampler sampler = SamplerForP(object, depth != 0, own.bias_q, own.aniso);
            const u32 slot = sampler ? Core::Vkb::Indexed::SamplerSlot(sampler) : 0;
            if (slot == 0) {
                return false;
            }
            e = {id, object, look_key, slot};
        }
        row[at++] = e.slot;
    }
    return true;
}
bool FastRow(u64 ctx, const Stage& st, u32* row, boost::container::small_vector<Stream::Use, 64>& uses, u64 serial) {
    return FastRowT<false>(ctx, nullptr, st, row, uses, serial);
}
bool NativeRow(const Decoded& d, const Stage& st, u32* row, boost::container::small_vector<Stream::Use, 64>& uses, u64 serial) {
    const ReadSite read_site{RS::Row}; // r3g5 H1
    return FastRowT<true>(0, &d.stage[st.index & 1], st, row, uses, serial);
}
/// G1: the index buffer of a cascade draw from the table by the index buffer's id (its device or in-place window from its start; the range of this draw on top)
bool FastIndex(u64 view, u64 index_range, Core::Vkb::BufferWindow& w, boost::container::small_vector<Stream::Use, 64>& uses, u64 serial) {
    FastTables& f = Fast();
    const bool by_pointer = RowByPointer();
    const u32 gen = by_pointer ? Core::Vkb::ObjectPointerGen(view) : 0;
    const u64 epoch = by_pointer ? Core::Vkb::Indexed::Epoch() : 0;
    FastBuf& e = f.idx[FastHash(view, 3) & (f.idx.size() - 1)];
    if (by_pointer && e.object == view && e.gen == gen && e.epoch == epoch && e.vk_buffer && index_range <= e.use_size) {
        ++f.hits;
        w.buffer = e.vk_buffer, w.offset = e.use_offset, w.device = e.device;
        if (e.serial != serial) {
            uses.push_back(Stream::BufferUse(e.vk_buffer, e.use_offset, e.use_size, false));
            e.serial = serial;
        }
        return true;
    }
    const u64 id = Rd<u64>(view, 0x10);
    const u64 memory = Rd<u64>(view, 0x30);
    const u64 bytes = Rd<u32>(view, 0x180);
    if (!by_pointer && e.id == id && e.object == view && e.memory == memory && e.vk_buffer && index_range <= e.use_size) {
        ++f.hits;
    } else {
        ++f.misses;
        if (Core::Vkb::BufferInRing(memory, index_range, w)) { // ring data moves every submission: not kept
            uses.push_back(Stream::BufferUse(w.buffer, w.offset, index_range, false));
            return true;
        }
        Core::Vkb::BufferWindow whole;
        if (!BufferOfObjectP(view, 0, index_range, whole) || !whole.buffer) {
            return false;
        }
        if (!whole.device) { // in place: its device copy may come at a later bind (R3d): not kept
            w = whole;
            uses.push_back(Stream::BufferUse(w.buffer, w.offset, index_range, false));
            return true;
        }
        e = {id, view, view, memory, gen, epoch, whole.buffer, 0, 0, 0, whole.offset, std::max<u64>(bytes, index_range), 0, true};
    }
    w.buffer = e.vk_buffer, w.offset = e.use_offset, w.device = e.device;
    if (e.serial != serial) {
        uses.push_back(Stream::BufferUse(e.vk_buffer, e.use_offset, e.use_size, false));
        e.serial = serial;
    }
    return true;
}
void FlushBatchHere();
/// G2: a batch is cut after this many draws (TLG_VKB_BATCH_MAX, default 128; 0 = only at the pass's end) so the recording thread starts on a pass while the engine still
/// draws it: a whole pass in one batch reaches the GPU late, and the engine waits for the GPU after every dispatch (note 33)
inline void BatchCutIfFull() {
    static const u32 max = [] { const char* e = std::getenv("TLG_VKB_BATCH_MAX"); return e != nullptr ? static_cast<u32>(std::strtoul(e, nullptr, 10)) : 128u; }();
    const u32 limit = Core::Vkb::Indirect::On() && t_batch != nullptr && Core::G0Census::ClassOfPass(t_batch->pass) == Core::G0Census::Shadow ? Core::Vkb::Indirect::ShadowBatchMax() : max; // G2
    if (limit != 0 && t_batch != nullptr && t_batch->draws.size() >= limit) {
        t_flush_reason = 1;
        FlushBatchHere();
    }
}
bool LeanAppend(u64 ctx, Variant& v, const VkbVulkan::FixedState& fixed, u32 kind, u64 a1, u64 a2, u64 a3) {
    Core::TestDelay::XtickTag(v.ps.info != nullptr ? v.ps.info->pgm_hash : 0); // stage 2 cross-tick probe
    if (Core::TestDelay::TwinCensusOn()) [[unlikely]] { // stage 2 census per pass
        Core::TestDelay::TwinPass(Rd<u64>(ctx, CtxDepthStencilView), Rd<u64>(ctx, CtxRenderTargets));
    }
    // issue 134: with AA on, the lean path takes the job path's jitter decision (AaDrawJitter, same game order); before, AA sent every draw down the job path (DLAA
    // and FSR 3.1 condor 112 fps against 120 with AA off, the GPU half idle). The motion pass and SMAA stay on the job path (their recording-time notes).
    // TLG_VKB_AA_LEAN=0: the old rule (no lean draws with AA on)
    static const bool aa_lean = [] { const char* e = std::getenv("TLG_VKB_AA_LEAN"); return e == nullptr || e[0] != '0'; }();
    const bool aa = Core::Vkb::Aa::On();
    if (!BatchMatches(ctx) || (v.key.num_color_attachments != 0 && !RecordAll()) || (kind != 0 && kind != 2)) {
        return false;
    }
    if (aa && (!aa_lean || (v.has_ps && v.ps.info && v.ps.info->pgm_hash == Core::Vkb::Aa::MotionPassPs) || (v.vs.info && v.vs.info->pgm_hash == Core::Vkb::Aa::SmaaVs))) {
        return false;
    }
    if (v.has_ps && v.ps.info && v.ps.info->pgm_hash == Core::Vkb::Aa::UpscalePs && Core::Vkb::Aa::UpscaleSession()) [[unlikely]] {
        return false; // issue 188: the game's enlarge pass goes through DrawJob::Run, where the AA may upscale in its place
    }
    if (v.color_formats[0] == vk::Format::eB10G11R11UfloatPack32 && Core::Vkb::Aa::HdrUiDraw(fixed.viewports[0].width, fixed.clip_disabled)) [[unlikely]] {
        return false; // HDR interface draw: DrawJob::Run sends it to the output-size image
    }
    // issue 188: the game's SMAA edge weights always take the job path, where ClearGameSmaa decides (with the anti-aliasing row's Off the weights are
    // cleared while our AA is off too); TLG_VKB_SMAA_ROW_OFF=0: the old rule (only with AA on)
    if (v.vs.info && v.vs.info->pgm_hash == Core::Vkb::Aa::SmaaVs && Core::Vkb::Aa::SmaaRowOffSwitch()) {
        return false;
    }
    const u64 serial = t_batch->serial;
    // step E bound, kill experiment only (TLG_VKB_TEST_LEAN_FREE=1, the picture is wrong): the draw reuses the previous draw's row and index buffer (no row, no lookups)
    static const bool lean_free = [] { const char* e = std::getenv("TLG_VKB_TEST_LEAN_FREE"); return e != nullptr && e[0] == '1'; }();
    if (lean_free && !t_batch->draws.empty()) {
        BatchDraw d = t_batch->draws.back();
        d.pipeline = v.pipeline->Handle();
        d.layout = v.pipeline->GetLayout();
        d.fixed = &fixed;
        if (kind == 0) {
            d.count = static_cast<u32>(a1), d.first = static_cast<u32>(a2), d.vertex_offset = static_cast<s32>(static_cast<u32>(a3)), d.args_buffer = vk::Buffer{};
        }
        t_batch->draws.push_back(d);
        return true;
    }
    BatchDraw d{};
    d.pipeline = v.pipeline->Handle();
    d.pipeline_row = v.row_twin != nullptr ? v.row_twin->pipeline->Handle() : vk::Pipeline{};
    d.layout = v.pipeline->GetLayout();
    d.fixed = &fixed;
    d.masks = v.key.write_masks;
    d.push.xoffset = fixed.transform.x_offset;
    d.push.xscale = fixed.transform.x_scale;
    d.push.yoffset = fixed.transform.y_offset;
    d.push.yscale = fixed.transform.y_scale;
    d.ps_hash = v.has_ps && v.ps.info ? v.ps.info->pgm_hash : 0ull;
    d.color_format0 = static_cast<u32>(v.color_formats[0]);
    d.instances = std::max(Rd<u32>(ctx, 0x4724), 1u);
    boost::container::small_vector<Stream::Use, 64> uses;
    const Stream::Slice slice = RowSlice(std::max<u32>(v.row_dwords, 1) * 4);
    u32* row = reinterpret_cast<u32*>(slice.data);
    t_row_look = Core::Vkb::Aa::LookFor(v.key.mrt_mask); // issue 42 (merge): as the plain path's samplers
    static const bool lean_times = [] { const char* e = std::getenv("TLG_VKB_LEAN_TIMES"); return e != nullptr && e[0] == '1'; }();
    const u64 r0 = lean_times ? NowNs() : 0;
    if (FastRowOn() && FastRowVerify()) { // G1 verify: both rows; the old one is drawn
        std::array<u32, 1024> fast_row{};
        boost::container::small_vector<Stream::Use, 64> fast_uses;
        t_fast_verifying = true;
        const bool fast_ok = v.row_dwords <= fast_row.size() && (!v.has_ps || FastRow(ctx, v.ps, fast_row.data(), fast_uses, ~serial)) && FastRow(ctx, v.vs, fast_row.data(), fast_uses, ~serial);
        t_fast_verifying = false;
        if ((v.has_ps && !BuildRow(ctx, v.ps, row, uses, serial)) || !BuildRow(ctx, v.vs, row, uses, serial)) {
            return false;
        }
        c_fast_verify.fetch_add(1, std::memory_order_relaxed);
        bool same = fast_ok;
        for (u32 i = 0; same && i < v.row_dwords; ++i) {
            same = fast_row[i] == ~0u || fast_row[i] == row[i];
        }
        if (!same) {
            static std::atomic<u32> shown{0};
            if (shown.fetch_add(1, std::memory_order_relaxed) < 8) {
                std::string a, b;
                for (u32 i = 0; i < std::min<u32>(v.row_dwords, 24); ++i) {
                    a += fmt::format(" {:x}", fast_row[i]), b += fmt::format(" {:x}", row[i]);
                }
                LOG_WARNING(Render_Vulkan, "G1 verify: fast row {} differs ({} dwords): fast{} / old{}", fast_ok ? "made" : "refused", v.row_dwords, a, b);
            }
            c_fast_verify_diff.fetch_add(1, std::memory_order_relaxed);
        }
    } else if (FastRowOn()) { // G1: rows from the tables by engine id
        if ((v.has_ps && !FastRow(ctx, v.ps, row, uses, serial)) || !FastRow(ctx, v.vs, row, uses, serial)) {
            c_fast_refused.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        FastPublish(Fast());
    } else if ((v.has_ps && !BuildRow(ctx, v.ps, row, uses, serial)) || !BuildRow(ctx, v.vs, row, uses, serial)) {
        return false;
    }
    if (lean_times) {
        c_lean_row_ns.fetch_add(NowNs() - r0, std::memory_order_relaxed);
    }
    d.push.row_base = static_cast<u32>(slice.offset / 4);
    // the index buffer (the engine's index view, its own memory from its start, R7 / note 56)
    const u64 view = Rd<u64>(ctx, 0x58);
    { // research (TLG_VKB_ID_CENSUS=1): are the engine's object ids dense (a flat table by id instead of hash lookups)?
        static const bool id_census = [] { const char* e = std::getenv("TLG_VKB_ID_CENSUS"); return e != nullptr && e[0] == '1'; }();
        if (id_census) {
            static std::atomic<u64> lo{~0ull}, hi{0}, n{0};
            const u64 vb = SlotObject(ctx, 0, 1, 0);
            const u64 vbuf = vb != 0 ? Rd<u64>(vb, 0x30) : 0;
            for (const u64 id : {view != 0 ? Rd<u64>(view, 0x10) : 0, vb != 0 ? Rd<u64>(vb, 0x10) : 0, vbuf != 0 ? Rd<u64>(vbuf, 0x10) : 0}) {
                if (id == 0) {
                    continue;
                }
                u64 cur = lo.load();
                while (id < cur && !lo.compare_exchange_weak(cur, id)) {
                }
                cur = hi.load();
                while (id > cur && !hi.compare_exchange_weak(cur, id)) {
                }
            }
            if ((n.fetch_add(1) & 0xfffff) == 0) {
                LOG_WARNING(Render_Vulkan, "id census: index view id {} (object {:#x}), vertex view id {}, its buffer id {}; ids seen {}..{}", view != 0 ? Rd<u64>(view, 0x10) : 0, view,
                            vb != 0 ? Rd<u64>(vb, 0x10) : 0, vbuf != 0 ? Rd<u64>(vbuf, 0x10) : 0, lo.load(), hi.load());
            }
        }
    }
    const u32 type = Rd<u32>(ctx, 0x64);
    if (view == 0 || Rd<u32>(ctx, 0x60) != 0x39 || type > 1) {
        return false;
    }
    const u64 index_bytes = type == 1 ? 4 : 2;
    const u64 index_range = kind == 0 ? (a2 + a1) * index_bytes : static_cast<u64>(Rd<u32>(view, 0x68)) * index_bytes;
    Core::Vkb::BufferWindow w;
    if (FastRowOn() && !FastRowVerify()) { // G1: the index buffer from its table by id
        if (index_range == 0 || !FastIndex(view, index_range, w, uses, serial) || (w.offset % index_bytes) != 0) {
            return false;
        }
    } else {
        if (index_range == 0 || !BufferOfObjectP(view, 0, index_range, w) || (w.offset % index_bytes) != 0) {
            return false;
        }
        if (FastRowOn()) { // G1 verify: the index buffer too
            Core::Vkb::BufferWindow fw;
            boost::container::small_vector<Stream::Use, 64> fast_uses;
            if (!FastIndex(view, index_range, fw, fast_uses, ~serial) || fw.buffer != w.buffer || fw.offset != w.offset || fw.device != w.device) {
                c_fast_verify_diff.fetch_add(1, std::memory_order_relaxed);
                static std::atomic<u32> shown{0};
                if (shown.fetch_add(1, std::memory_order_relaxed) < 8) {
                    LOG_WARNING(Render_Vulkan, "G1 verify: index buffer differs: fast {:x}+{} dev {} / old {:x}+{} dev {}", reinterpret_cast<u64>(static_cast<VkBuffer>(fw.buffer)), fw.offset, fw.device,
                                reinterpret_cast<u64>(static_cast<VkBuffer>(w.buffer)), w.offset, w.device);
                }
            }
        }
        uses.push_back(Stream::BufferUse(w.buffer, w.offset, index_range, false));
    }
    d.index_buffer = w.buffer, d.index_offset = w.offset, d.index_size = w.device ? 0 : index_range;
    d.index_type = type == 1 ? vk::IndexType::eUint32 : vk::IndexType::eUint16;
    if (kind == 2) {
        Core::Vkb::BufferWindow aw;
        if (a1 == 0 || !IsHeapPointer(a1) || !BufferOfObjectP(a1, static_cast<u32>(a2), 20, aw) || (aw.offset & 3) != 0) {
            return false;
        }
        d.args_buffer = aw.buffer, d.args_offset = aw.offset;
        uses.push_back(Stream::BufferUse(aw.buffer, aw.offset, 20, false));
    } else {
        // issue 130: what Vulkan adds to the vertex index, as the plain path (0 when the vertex shader adds the base vertex itself; a3 drew such a mesh at twice
        // its offset, the eye sign's glass in s07 AL_a01_SkyAthletics_01)
        d.count = static_cast<u32>(a1), d.first = static_cast<u32>(a2), d.vertex_offset = static_cast<s32>(VulkanFirstVertex(ctx, v, static_cast<u32>(a3)));
    }
    if (!t_batch || t_batch->serial != serial) { // a job went into the stream while the row was made (it flushed the batch): the generic path
        return false;
    }
    if (aa) [[unlikely]] { // issue 134: decided last, so a refused draw is decided once (by the job path)
        d.jittered = AaDrawJitter(ctx, v, fixed, kind, a1, a2, a3, d.instances, d.jitter);
    }
    t_batch->uses.insert(t_batch->uses.end(), uses.begin(), uses.end());
    t_batch->draws.push_back(d);
    if (t_batch->depth_format == vk::Format::eUndefined) {
        t_batch->depth_format = v.depth_format; // G2 verify
    }
    c_lean.fetch_add(1, std::memory_order_relaxed);
    BatchCutIfFull();
    return true;
}
/// C8d (P-A5): LeanAppend for a native draw (the record-mode twin `v`, the description decoded against it): the same tests in the same order, the same BatchDraw.
/// What LeanAppend reads from the context comes from the description: the batch match (BatchMatches' words: the depth view, the slot-0 target word, the
/// target hash, as Submit's JoinBatch keyed the batch for the draw that opened it), the row objects (NativeRow: FastRow's tables; owned blocks by OwnedSlice), the
/// index view, format and type, the argument buffer, the instance count and the base vertex. False: nothing was appended (the caller opens a batch through
/// Submit, or takes the current path).
std::atomic<u64> c_native_lean{0}, c_native_lean_refused{0};
bool NativeLeanAppend(const Decoded& n, Variant& v, const VkbVulkan::FixedState& fixed) {
    const ReadSite read_site{RS::Lean}; // r3g5 H1
    const u32 kind = n.kind;
    const u64 a1 = n.a1, a2 = n.a2, a3 = n.a3;
    Core::TestDelay::XtickTag(v.ps.info != nullptr ? v.ps.info->pgm_hash : 0); // stage 2 cross-tick probe
    if (Core::TestDelay::TwinCensusOn()) [[unlikely]] { // stage 2 census per pass
        Core::TestDelay::TwinPass(n.dsv, n.rtv0);
    }
    static const bool aa_lean = [] { const char* e = std::getenv("TLG_VKB_AA_LEAN"); return e == nullptr || e[0] != '0'; }();
    const bool aa = Core::Vkb::Aa::On();
    const bool batch_matches = t_batch && !t_batch->draws.empty() && t_batch->engine_dsv == n.dsv && t_batch->engine_rtv0 == n.rtv0 && t_batch->engine_dsv != 0 &&
                               (!RecordAll() || t_batch->engine_rtvs == n.rtv_hash);
    if (!batch_matches || (v.key.num_color_attachments != 0 && !RecordAll()) || (kind != 0 && kind != 2)) {
        return false;
    }
    if (aa && (!aa_lean || (v.has_ps && v.ps.info && v.ps.info->pgm_hash == Core::Vkb::Aa::MotionPassPs) || (v.vs.info && v.vs.info->pgm_hash == Core::Vkb::Aa::SmaaVs))) {
        return false;
    }
    if (v.has_ps && v.ps.info && v.ps.info->pgm_hash == Core::Vkb::Aa::UpscalePs && Core::Vkb::Aa::UpscaleSession()) [[unlikely]] {
        return false;
    }
    if (v.color_formats[0] == vk::Format::eB10G11R11UfloatPack32 && Core::Vkb::Aa::HdrUiDraw(fixed.viewports[0].width, fixed.clip_disabled)) [[unlikely]] {
        return false;
    }
    if (v.vs.info && v.vs.info->pgm_hash == Core::Vkb::Aa::SmaaVs && Core::Vkb::Aa::SmaaRowOffSwitch()) {
        return false;
    }
    const u64 serial = t_batch->serial;
    BatchDraw d{};
    d.pipeline = v.pipeline->Handle();
    d.pipeline_row = v.row_twin != nullptr ? v.row_twin->pipeline->Handle() : vk::Pipeline{};
    d.layout = v.pipeline->GetLayout();
    d.fixed = &fixed;
    d.masks = v.key.write_masks;
    d.push.xoffset = fixed.transform.x_offset;
    d.push.xscale = fixed.transform.x_scale;
    d.push.yoffset = fixed.transform.y_offset;
    d.push.yscale = fixed.transform.y_scale;
    d.ps_hash = v.has_ps && v.ps.info ? v.ps.info->pgm_hash : 0ull;
    d.color_format0 = static_cast<u32>(v.color_formats[0]);
    d.instances = std::max(n.instances, 1u);
    boost::container::small_vector<Stream::Use, 64> uses;
    const Stream::Slice slice = RowSlice(std::max<u32>(v.row_dwords, 1) * 4);
    u32* row = reinterpret_cast<u32*>(slice.data);
    t_row_look = Core::Vkb::Aa::LookFor(v.key.mrt_mask); // issue 42 (merge): as the plain path's samplers
    if ((v.has_ps && !NativeRow(n, v.ps, row, uses, serial)) || !NativeRow(n, v.vs, row, uses, serial)) {
        c_fast_refused.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    FastPublish(Fast());
    d.push.row_base = static_cast<u32>(slice.offset / 4);
    const u64 view = n.index_view;
    const u32 type = n.index_type;
    if (view == 0 || n.index_format != 0x39 || type > 1) {
        return false;
    }
    const u64 index_bytes = type == 1 ? 4 : 2;
    const u64 index_range = kind == 0 ? (a2 + a1) * index_bytes : static_cast<u64>(Rd<u32>(view, 0x68)) * index_bytes;
    Core::Vkb::BufferWindow w;
    if (index_range == 0 || !FastIndex(view, index_range, w, uses, serial) || (w.offset % index_bytes) != 0) {
        return false;
    }
    d.index_buffer = w.buffer, d.index_offset = w.offset, d.index_size = w.device ? 0 : index_range;
    d.index_type = type == 1 ? vk::IndexType::eUint32 : vk::IndexType::eUint16;
    if (kind == 2) {
        Core::Vkb::BufferWindow aw;
        if (a1 == 0 || !IsHeapPointer(a1) || !BufferOfObjectP(a1, static_cast<u32>(a2), 20, aw) || (aw.offset & 3) != 0) {
            return false;
        }
        d.args_buffer = aw.buffer, d.args_offset = aw.offset;
        uses.push_back(Stream::BufferUse(aw.buffer, aw.offset, 20, false));
    } else {
        d.count = static_cast<u32>(a1), d.first = static_cast<u32>(a2), d.vertex_offset = static_cast<s32>(VulkanFirstVertex(n, v, static_cast<u32>(a3)));
    }
    if (!t_batch || t_batch->serial != serial) { // a job went into the stream while the row was made (it flushed the batch)
        return false;
    }
    if (aa) [[unlikely]] {
        d.jittered = AaDrawJitter(n, v, fixed, kind, a1, a2, a3, d.instances, d.jitter);
    }
    t_batch->uses.insert(t_batch->uses.end(), uses.begin(), uses.end());
    t_batch->draws.push_back(d);
    if (t_batch->depth_format == vk::Format::eUndefined) {
        t_batch->depth_format = v.depth_format;
    }
    c_native_lean.fetch_add(1, std::memory_order_relaxed);
    BatchCutIfFull();
    return true;
}
thread_local bool t_batch_flushing = false;
std::atomic<u64> c_cut_by_work[16]{};
void FlushBatchHere();
void FlushBeforeJob(u32 work) {
    if (t_batch && !t_batch->draws.empty() && !t_batch_flushing) {
        c_cut_by_work[std::min<u32>(work, 15)].fetch_add(1, std::memory_order_relaxed);
    }
    FlushBatchHere();
}
void FlushBatchHere() {
    if (t_batch_flushing || !t_batch || t_batch->draws.empty()) {
        return;
    }
    t_batch_flushing = true;
    c_flush_by[std::min<u32>(t_flush_reason, 2)].fetch_add(1, std::memory_order_relaxed);
    t_flush_reason = 0;
    t_batch->work = Stream::Work::Draw;
    t_batch->weight = static_cast<u32>(std::max<size_t>(t_batch->draws.size(), 1)); // G2: a batch counts as its draws in the submission split
    if (Core::Vkb::Indirect::On() && Core::G0Census::ClassOfPass(t_batch->pass) == Core::G0Census::Shadow) {
        PlanIndirect(*t_batch);
    }
    t_batch->no_prerecord = Core::Vkb::Indirect::Mode() == 2; // (C3: G2's verify reads the timeline value)
    std::unique_ptr<Stream::Job> job{t_batch};
    t_batch = nullptr;
    Stream::EnqueueNoHook(std::move(job));
    t_batch_flushing = false;
}
bool BatchOn() {
    static const bool on = [] {
        const char* e = std::getenv("TLG_VKB_RECORD_BATCH");
        const bool want = e == nullptr || e[0] != '0';
        if (want) {
            Stream::SetBeforeEnqueue(&FlushBeforeJob);
        }
        return want;
    }();
    return on;
}
/// The draw job of a record-mode indexed draw joins the open batch (false: it goes alone)
bool JoinBatch(DrawJob& job) {
    if ((job.kind != 0 && (job.kind != 2 || !job.args_buffer)) || !job.dump_views.empty() || job.debug_id != 0 || job.vs_hash == Core::Vkb::Aa::SmaaVs || !job.index_buffer ||
        (job.ps_hash == Core::Vkb::Aa::UpscalePs && (Core::Vkb::Aa::UpscaleSession() || Core::Vkb::DlssGlue::FgWanted())) ||
        (job.color_format0 == static_cast<u32>(vk::Format::eB10G11R11UfloatPack32) &&
         Core::Vkb::Aa::HdrUiDraw(job.fixed_state->viewports[0].width, job.fixed_state->clip_disabled))) {
        return false; // the final quad goes alone: the AA upscale replaces it, DLSS FG copies its target after it (Aa::NoteFinalQuad)
    }
    if (t_batch && !(t_batch->pass == job.pass)) {
        t_flush_reason = 1;
        FlushBatchHere();
    }
    if (!t_batch) {
        static std::atomic<u64> serials{1};
        t_batch = new BatchJob;
        t_batch->serial = serials.fetch_add(1, std::memory_order_relaxed);
        t_batch->engine_dsv = t_join_dsv, t_batch->engine_rtv0 = t_join_rtv0, t_batch->engine_rtvs = t_join_rtvs;
        t_batch->pass = job.pass;
        t_batch->g0_class = Core::G0Census::On() ? Core::G0Census::ClassOfPass(job.pass) : u8{0xff};
        t_batch->attachment_uses = job.attachment_uses;
        t_batch->draws.reserve(1024);
        t_batch->uses.reserve(2048);
    }
    t_batch->uses.insert(t_batch->uses.end(), job.uses.begin(), job.uses.end());
    if (t_batch->depth_format == vk::Format::eUndefined) {
        t_batch->depth_format = job.depth_format; // G2 verify
    }
    t_batch->draws.push_back({.pipeline = job.pipeline, .layout = job.layout, .fixed = job.fixed_state, .masks = job.masks, .push = job.push,
                              .index_buffer = job.index_buffer, .index_offset = job.index_offset, .index_type = job.index_type, .index_size = job.index_size, .args_buffer = job.kind == 2 ? job.args_buffer : vk::Buffer{}, .args_offset = job.args_offset, .count = static_cast<u32>(job.a1),
                              .first = static_cast<u32>(job.a2), .instances = job.instances, .vertex_offset = static_cast<s32>(job.first_vertex), .ps_hash = job.ps_hash,
                              .color_format0 = job.color_format0, .jittered = job.jittered, .jitter = job.jitter, .pipeline_row = job.pipeline_row});
    return true;
}

void DrawJob::Run(vk::CommandBuffer cmd) {
    if (Core::G0Census::On()) [[unlikely]] { // G0 census: a plain draw (its own descriptor push)
        u64 bucket = reinterpret_cast<u64>(static_cast<VkPipeline>(pipeline)) * 0x9e3779b97f4a7c15ull ^ reinterpret_cast<u64>(fixed_state);
        for (const auto m : masks) {
            bucket = bucket * 31 + static_cast<u32>(m);
        }
        bucket = bucket * 31 + (jittered ? 1 : 0);
        Core::G0Census::NoteDraw(Core::G0Census::ClassOfPass(pass), Core::G0Census::PassKey(pass), bucket, reinterpret_cast<u64>(static_cast<VkPipeline>(pipeline)),
                                 reinterpret_cast<u64>(fixed_state), reinterpret_cast<u64>(static_cast<VkBuffer>(index_buffer)), static_cast<u32>(index_type),
                                 index_offset, kind == 2, false);
    }
    const VkbVulkan::FixedState& fixed = *fixed_state;
    struct JobTime {
        u64 t0;
        ~JobTime() {
            if (t0 != 0) {
                c_job_ns.fetch_add(NowNs() - t0, std::memory_order_relaxed);
                c_job_n.fetch_add(1, std::memory_order_relaxed);
            }
        }
    } job_time{TimesOn() ? NowNs() : 0};
    if (prepared ? !prepared_ok : (AnyLate() && !ResolveLate())) { // R2b (note 64): a buffer not found: the draw is skipped, as at the capture before
        return;
    }
    // note 65 bound, kill experiment only (TLG_VKB_TEST_NO_DRAW_COMMANDS=1, nothing is drawn): the draw job resolves, then records nothing (no barrier, no pass,
    // no state, no draw): what the recording thread's own work for draws costs the frame
    static const bool no_commands = [] { const char* e = std::getenv("TLG_VKB_TEST_NO_DRAW_COMMANDS"); return e != nullptr && e[0] == '1'; }();
    if (no_commands) {
        return;
    }
    // V4h: engine memory read in place gets a copy in our device ring in front of the submission
    for (u32 i = 0; i < b.buffers.size() && i < b.stageable.size(); ++i) {
        if (b.stageable[i] != 0) {
            (void)Stream::StageRead(b.buffers[i].buffer, b.buffers[i].offset, b.buffers[i].range);
        }
    }
    for (u32 i = 0; i < vertex_buffers.size() && i < vertex_sizes.size(); ++i) {
        if (vertex_sizes[i] != 0) {
            (void)Stream::StageRead(vertex_buffers[i], vertex_offsets[i], vertex_sizes[i]);
        }
    }
    if (index_size != 0 && index_buffer) {
        (void)Stream::StageRead(index_buffer, index_offset, index_size);
    }
    // V4d: a barrier only when this draw reads what earlier work since the last barrier wrote (that ends the open pass; it begins again below), or its pass's attachments need one
    static const bool no_draw_barrier = [] { const char* e = std::getenv("TLG_VKB_NO_DRAW_BARRIER"); return e != nullptr && e[0] == '1'; }(); // R5 kill-experiment (note 32)
    if (!Stream::LegacyBarriersOn() && !no_draw_barrier) {
        Stream::SetHazardTag(ps_hash);
        (void)Stream::Hazard(cmd, std::span<const Stream::Use>{uses.data(), uses.size()});
    }
    if (ps_hash == Core::Vkb::Aa::MotionPassPs && Core::Vkb::Aa::FgInputsWanted()) [[unlikely]] { // F2b: frame generation needs it without an AA too // F1: the scene colour, the game's motion and the depth of this frame
        boost::container::small_vector<vk::Image, 9> images;
        for (const Stream::Use& u : attachment_uses) {
            images.push_back(vk::Image{reinterpret_cast<VkImage>(u.handle)});
        }
        Core::Vkb::Aa::NoteMotionPass(std::span<const vk::Image>{images.data(), images.size()}, pass.color_count, pass.depth ? true : false);
    }
    if (ps_hash == Core::Vkb::Aa::UpscalePs && pass.color_count == 1 && !attachment_uses.empty() && Core::Vkb::Aa::UpscaleSession()) [[unlikely]] {
        // issue 188: the game's enlarge pass (render size -> output, RenderDev_DebugTargetQuad 01c6ffa0 at RenderScene S25: the SMAA result into the display
        // target; the UI draws over that target after it). The chosen AA may upscale into its target instead (their OnEngineDraw / RunEngineUpscale: the draw
        // is then not made). The colour images the draw reads, its target aside, go to RunUpscale, which picks the finished frame among them (the render-size
        // 8-bit RGBA one, as their OnEngineDraw prefers the render-size RGBA8 image the draw samples): a lookup table or noise texture on the draw is no reason
        // to give up
        boost::container::small_vector<vk::Image, 4> reads;
        for (const Stream::Use& u : uses) {
            vk::Format f{};
            u32 iw = 0, ih = 0;
            bool is_depth = false;
            const vk::Image image{reinterpret_cast<VkImage>(u.handle)};
            if (!u.write && u.handle != attachment_uses[0].handle && std::find(reads.begin(), reads.end(), image) == reads.end() &&
                Core::Vkb::ImageFacts(image, f, iw, ih, is_depth) && !is_depth) {
                reads.push_back(image);
            }
        }
        if (Core::Vkb::Aa::RunUpscale(cmd, std::span<const vk::Image>{reads.data(), reads.size()},
                                      vk::Image{reinterpret_cast<VkImage>(attachment_uses[0].handle)})) {
            Core::Vkb::Aa::NoteFinalQuad(cmd, vk::Image{reinterpret_cast<VkImage>(attachment_uses[0].handle)}); // F2b G3: the frame before its interface
            return;
        }
    }
    if (hdr_out && !image_map.empty()) [[unlikely]] {
        // HDR output: the engine's HDR pass enlarges its render-size HDR result into the display buffer. The chosen AA upscales that result into our
        // output-size image and the pass samples it instead (same slot, same sampler): the engine's own HDR encode then runs on the full-size picture
        boost::container::small_vector<vk::Image, 4> reads;
        for (const auto& [index, image] : image_map) {
            if (std::find(reads.begin(), reads.end(), vk::Image{image}) == reads.end()) {
                reads.push_back(vk::Image{image});
            }
        }
        vk::Image source{};
        vk::ImageView upscaled{};
        if (Core::Vkb::Aa::RunUpscaleHdr(cmd, std::span<const vk::Image>{reads.data(), reads.size()}, source, upscaled)) {
            for (const auto& [index, image] : image_map) {
                if (vk::Image{image} == source && index < b.images.size()) {
                    b.images[index].imageView = upscaled;
                }
            }
        }
    }
    Stream::Pass ui_pass;
    boost::container::small_vector<Stream::Use, 9> ui_uses;
    const Stream::Pass* use_pass = &pass;
    std::span<const Stream::Use> use_attachments{attachment_uses.data(), attachment_uses.size()};
    if (color_format0 == static_cast<u32>(vk::Format::eB10G11R11UfloatPack32) && pass.color_count == 1 && !attachment_uses.empty() &&
        static_cast<float>(pass.extent.width) < fixed.viewports[0].width && Core::Vkb::Aa::HdrUiDraw(fixed.viewports[0].width, fixed.clip_disabled)) [[unlikely]] {
        // HDR output: the game's interface draws into the render-size float frame with an output-size viewport (only its top-left part fits; the HDR
        // output pass then blows it up: big, cut-off text). The frame is upscaled now (once a frame) and the interface draws into that output-size image
        // (and an output-size depth/stencil stand-in); the HDR output pass then samples it (RunUpscaleHdr), as the normal renderer's StartEngineHdrUi
        const vk::Image frame{reinterpret_cast<VkImage>(attachment_uses[0].handle)};
        const vk::Image depth_image = pass.depth && attachment_uses.size() >= 2 ? vk::Image{reinterpret_cast<VkImage>(attachment_uses.back().handle)} : vk::Image{};
        Core::Vkb::Aa::HdrUiTargets t;
        if (Core::Vkb::Aa::HdrUiTarget(cmd, frame, depth_image, t)) {
            ui_pass = pass;
            ui_pass.colors[0] = t.color;
            ui_pass.depth = t.depth;
            ui_pass.extent = t.extent;
            ui_pass.layers = 1;
            ui_uses.push_back(Stream::ImageUse(t.color_image, true));
            if (t.depth) {
                ui_uses.push_back(Stream::ImageUse(t.depth_image, true));
            }
            use_pass = &ui_pass;
            use_attachments = std::span<const Stream::Use>{ui_uses.data(), ui_uses.size()};
        }
    }
    if (Stream::UsePass(cmd, *use_pass, use_attachments)) {
        c_new_passes.fetch_add(1, std::memory_order_relaxed);
    }
    // note 60: what this recording already holds (a D3D11 driver's redundant-state filter): the pipeline, the dynamic state, the vertex input, the vertex and index
    // buffers are sent only when they differ from the previous draw's in the same command buffer. TLG_VKB_ALL_STATE=1 sends everything every draw, as before.
    DrawStateCache& state = t_draw_state;
    static const bool all_state = [] { const char* e = std::getenv("TLG_VKB_ALL_STATE"); return e != nullptr && e[0] == '1'; }();
    if (all_state || state.generation != Stream::RecordingGeneration() || state.cmd != static_cast<VkCommandBuffer>(cmd)) {
        state = {};
        state.generation = Stream::RecordingGeneration();
        state.cmd = static_cast<VkCommandBuffer>(cmd);
    }
    if (state.pipeline != static_cast<VkPipeline>(pipeline)) {
        cmd.bindPipeline(vk::PipelineBindPoint::eGraphics, pipeline);
        state.pipeline = static_cast<VkPipeline>(pipeline);
        c_state_pipelines.fetch_add(1, std::memory_order_relaxed);
    }
    // R3: a record-mode draw binds the global set (once while the command buffer's set 0 is it) and only pushes its row base
    if (record) {
        if (t_global_cmd != static_cast<VkCommandBuffer>(cmd) || t_global_generation != Stream::RecordingGeneration()) {
            cmd.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, layout, 0, Core::Vkb::Indexed::Set(), {});
            t_global_cmd = static_cast<VkCommandBuffer>(cmd), t_global_generation = Stream::RecordingGeneration();
        }
    }
    // A2 (note 46): the descriptor writes are made here, on the recording thread, in its own reused list (they were 4 KB of every draw's job)
    thread_local boost::container::small_vector<vk::WriteDescriptorSet, 64> writes;
    writes.clear();
    u32 binding = 0;
    for (u32 r = 0; r < ranges.size(); r += 3) {
        for (u32 k = 0; k < ranges[r].second; ++k) {
            writes.push_back({.dstBinding = binding++, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &b.buffers[ranges[r].first + k]});
        }
        for (u32 k = 0; k < ranges[r + 1].second; ++k) {
            writes.push_back({.dstBinding = binding++, .descriptorCount = 1,
                                .descriptorType = image_types[ranges[r + 1].first + k],
                                .pImageInfo = &b.images[ranges[r + 1].first + k]});
        }
        for (u32 k = 0; k < ranges[r + 2].second; ++k) {
            writes.push_back({.dstBinding = binding++, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampler, .pImageInfo = &b.samplers[ranges[r + 2].first + k]});
        }
    }
    if (!writes.empty() && push_descriptors) {
        cmd.pushDescriptorSetKHR(vk::PipelineBindPoint::eGraphics, layout, 0, writes);
        t_global_cmd = {}; // (set 0 is a push set now: the next record-mode draw binds the global set again)
    } else if (!writes.empty()) {
        // note 41: more bindings than push descriptors allow (the layout is a plain one, as the old path's): a descriptor set of ours, written now
        const vk::DescriptorSet set = BigDescriptorSet(set_layout);
        if (set) {
            for (auto& write : writes) {
                write.dstSet = set;
            }
            instance->GetDevice().updateDescriptorSets(writes, {});
            cmd.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, layout, 0, set, {});
            t_global_cmd = {};
        }
    }
    cmd.pushConstants(layout, VkbVulkan::Vkb::AllGraphicsStageBits, 0, sizeof(push), &push);
    // note 59 bound, kill experiment only (TLG_VKB_TEST_STATE_ONCE=1, the picture is wrong): the dynamic state sent once per command buffer, not every draw
    static const bool state_once = [] { const char* e = std::getenv("TLG_VKB_TEST_STATE_ONCE"); return e != nullptr && e[0] == '1'; }();
    thread_local VkCommandBuffer t_state_cmd{};
    const bool first_in_cmd = t_state_cmd != static_cast<VkCommandBuffer>(cmd);
    t_state_cmd = static_cast<VkCommandBuffer>(cmd);
    // note 60: the dynamic state comes from the interned fixed state, the pass's depth / stencil / colour count and the write masks (the two note 41 test switches
    // aside): when all of them equal the previous draw's in this recording, nothing is sent
    const u64 pass_key = (pass.depth ? 1ull : 0ull) | (pass.depth_has_stencil ? 2ull : 0ull) | static_cast<u64>(pass.color_count) << 2; // (the note 41 test switches need TLG_VKB_ALL_STATE=1)
    const bool same_state = state.fixed == fixed_state && state.pass_key == pass_key && state.masks == masks && state.jittered == jittered && state.jitter == jitter;
    const bool send_state = state_once ? first_in_cmd : (!same_state || !Stream::StampsLean());
    state.fixed = fixed_state, state.pass_key = pass_key, state.masks = masks, state.jittered = jittered, state.jitter = jitter;
    (same_state ? c_state_skipped : c_state_sent).fetch_add(1, std::memory_order_relaxed);
    if (send_state) {
        SendDynamicState(cmd, fixed, *use_pass, masks, jittered, jitter, ps_hash, color_format0);
    }
    const auto same_span = [](const auto& a, const auto& b) { return a.size() == b.size() && std::memcmp(a.data(), b.data(), a.size() * sizeof(a[0])) == 0; };
    if (!state.vertex_input || !same_span(state.bindings, input_bindings) || !same_span(state.attributes, input_attributes)) {
        cmd.setVertexInputEXT(input_bindings, input_attributes);
        state.bindings.assign(input_bindings.begin(), input_bindings.end());
        state.attributes.assign(input_attributes.begin(), input_attributes.end());
        state.vertex_input = true;
        c_state_vertex_inputs.fetch_add(1, std::memory_order_relaxed);
    }
    if (!vertex_buffers.empty() && (!same_span(state.vertex_buffers, vertex_buffers) || !same_span(state.vertex_offsets, vertex_offsets))) {
        cmd.bindVertexBuffers(0, vertex_buffers, vertex_offsets);
        state.vertex_buffers.assign(vertex_buffers.begin(), vertex_buffers.end());
        state.vertex_offsets.assign(vertex_offsets.begin(), vertex_offsets.end());
    }
    static const bool no_draw = [] { const char* e = std::getenv("TLG_VKB_NO_DRAW"); return e != nullptr && *e == '1'; }(); // kill experiment: everything but the draw
    if (no_draw || render::NoDraws(Stream::InQuery())) {
    } else if (vs_hash == Core::Vkb::Aa::SmaaVs && Core::Vkb::Aa::ClearGameSmaa()) [[unlikely]] {
        // F1: the native AA replaces the game's SMAA, and the anti-aliasing row's Off has none: its edge weights are cleared instead of drawn (their SkipGameSmaa)
        const vk::ClearAttachment clear{vk::ImageAspectFlagBits::eColor, 0, vk::ClearColorValue{std::array{0.0f, 0.0f, 0.0f, 0.0f}}};
        cmd.clearAttachments(clear, vk::ClearRect{vk::Rect2D{{0, 0}, pass.extent}, 0, 1});
    } else if (kind == 0) {
        if (state.index_buffer != static_cast<VkBuffer>(index_buffer) || state.index_offset != index_offset || state.index_type != index_type) {
            cmd.bindIndexBuffer(index_buffer, index_offset, index_type);
            state.index_buffer = static_cast<VkBuffer>(index_buffer), state.index_offset = index_offset, state.index_type = index_type;
        }
        if (record && Core::SceneCapture::IndexedTap::Path()) [[unlikely]]
            Core::SceneCapture::IndexedTap::Draw(pipeline, *use_pass, push.row_base, false, static_cast<u32>(a2), static_cast<u32>(a1));
        cmd.drawIndexed(static_cast<u32>(a1), instances, static_cast<u32>(a2), static_cast<s32>(first_vertex), 0);
    } else if (kind == 2) {
        if (state.index_buffer != static_cast<VkBuffer>(index_buffer) || state.index_offset != index_offset || state.index_type != index_type) {
            cmd.bindIndexBuffer(index_buffer, index_offset, index_type);
            state.index_buffer = static_cast<VkBuffer>(index_buffer), state.index_offset = index_offset, state.index_type = index_type;
        }
        if (record && Core::SceneCapture::IndexedTap::Path()) [[unlikely]]
            Core::SceneCapture::IndexedTap::Draw(pipeline, *use_pass, push.row_base, true, args_offset, 0);
        cmd.drawIndexedIndirect(args_buffer, args_offset, 1, 20);
    } else {
        cmd.draw(static_cast<u32>(a1), instances, first_vertex, 0);
    }
    if (ps_hash == Core::Vkb::Aa::UpscalePs && pass.color_count == 1 && !attachment_uses.empty()) [[unlikely]] {
        // F2b G3: the game's final quad (S25) drew the finished frame into the display target; the interface draws over it next
        Core::Vkb::Aa::NoteFinalQuad(cmd, vk::Image{reinterpret_cast<VkImage>(attachment_uses[0].handle)});
    }
    if (Stream::Costing() > 1) [[unlikely]] {
        Stream::CostStamp(cmd, Core::Vkb::GpuCosts::Draw, MeshOf(index_buffer, index_offset, kind == 0 ? static_cast<u32>(a2) : 0), ps_hash != 0 ? ps_hash : vs_hash, kind == 2 ? 0u : static_cast<u32>(a1) * instances);
    }
    if (debug_id != 0) [[unlikely]] { // note 91: the draw's GPU time, and its row in the frame capture
        Stream::StampDraw(debug_id, vs_hash, ps_hash, kind == 2 ? 0u : static_cast<u32>(a1), instances);
        if (capture) {
            nlohmann::json images = nlohmann::json::array();
            for (const auto& im : b.images) {
                images.push_back(fmt::format("{:#x}", reinterpret_cast<u64>(static_cast<VkImageView>(im.imageView))));
            }
            std::string push_hex;
            const auto* pb = reinterpret_cast<const u8*>(&push);
            for (size_t i = 0; i < sizeof(push); ++i) {
                push_hex += fmt::format("{:02x}", pb[i]);
            }
            nlohmann::json row{{"id", debug_id}, {"vs", fmt::format("{:016x}", vs_hash)}, {"ps", fmt::format("{:016x}", ps_hash)},
                               {"kind", kind == 0 ? "indexed" : kind == 1 ? "auto" : "indirect"}, {"count", a1}, {"first", a2}, {"instances", instances},
                               {"targets", pass.color_count}, {"size", fmt::format("{}x{}", pass.extent.width, pass.extent.height)}, {"depth", pass.depth ? true : false},
                               {"images", images}, {"push_data_hex", push_hex}};
            (void)Stream::NoteCapturedDraw(std::move(row), std::span<const vk::DescriptorBufferInfo>{b.buffers.data(), b.buffers.size()});
        }
    }
    if (!dump_views.empty() || dump_buffers) {
        Stream::BreakPass(cmd);
        for (const auto& [id, name] : dump_views) {
            Core::Vkb::DumpView(cmd, id, name);
        }
        for (u32 i = 0; dump_buffers && i < b.buffers.size(); ++i) {
            if (b.buffers[i].range != VK_WHOLE_SIZE) {
                Core::Vkb::DumpBuffer(cmd, b.buffers[i].buffer, b.buffers[i].offset, b.buffers[i].range, fmt::format("{}g{}", dump_prefix, i));
            }
        }
        if (dump_buffers && !dump_prefix.empty() && kind == 0 && index_buffer) { // debug: the index buffer as bound (first index + count indices)
            const u64 index_bytes = index_type == vk::IndexType::eUint32 ? 4 : 2;
            Core::Vkb::DumpBuffer(cmd, index_buffer, index_offset, (static_cast<u64>(a2) + a1) * index_bytes, fmt::format("{}index_{}", dump_prefix, index_bytes == 4 ? "u32" : "u16"));
        }
        for (u32 i = 0; dump_buffers && !dump_prefix.empty() && i < b.images.size(); ++i) { // debug: the images as bound (by their view handles)
            if (b.images[i].imageView) {
                Core::Vkb::DumpBoundView(cmd, b.images[i].imageView, fmt::format("{}bound{}", dump_prefix, i));
            }
        }
        if (dump_buffers && kind == 2 && args_buffer) { // an indirect draw's arguments (index count, instances, first index, base vertex, first instance)
            Core::Vkb::DumpBuffer(cmd, args_buffer, args_offset, 20, dump_prefix + "args");
        }
        if (!dump_prefix.empty()) { // note 90: what the draw was and how it bound its buffers (binding order = the shader's buffer bindings, vertex stage first)
            nlohmann::json bufs = nlohmann::json::array();
            for (u32 i = 0; i < b.buffers.size(); ++i) {
                const auto guest = i < b.guest.size() ? b.guest[i] : std::pair<u64, u64>{};
                bufs.push_back({{"index", i}, {"offset", b.buffers[i].offset}, {"range", b.buffers[i].range == VK_WHOLE_SIZE ? -1.0 : static_cast<double>(b.buffers[i].range)},
                                {"guest_address", fmt::format("{:#x}", guest.first)}, {"guest_size", guest.second}});
            }
            std::string push_hex;
            const auto* pb = reinterpret_cast<const u8*>(&push);
            for (size_t i = 0; i < sizeof(push); ++i) {
                push_hex += fmt::format("{:02x}", pb[i]);
            }
            const nlohmann::json meta{{"ps", fmt::format("{:016x}", ps_hash)}, {"kind", kind}, {"a1", a1}, {"a2", a2}, {"instances", instances}, {"buffers", bufs},
                                      {"push_data_hex", push_hex},
                                      {"note", "debugger mode slow-pass draw (note 90): ps_/vs_inN = input images, outN = colour targets, depth; gN_*.gpu = buffer N as the GPU "
                                               "had it right after the draw, gN_<address>_*.raw = the guest bytes at the draw call; images as raw texels (vkb_dump_png.py)"}};
            const auto path = Common::FS::GetUserPath(Common::FS::PathType::LogDir) / "vkb_image_dump" / dump_prefix / "draw.json";
            std::error_code ec;
            std::filesystem::create_directories(path.parent_path(), ec);
            if (FILE* f = std::fopen(path.string().c_str(), "wb")) {
                const std::string text = meta.dump(1);
                std::fwrite(text.data(), 1, text.size(), f);
                std::fclose(f);
            }
        }
    }
}

} // namespace


/// GPU-driven research census (debug, TLG_VKB_GD_CENSUS=1, every draw): (1) could the draw's shaders take resources from a GPU-written row (the record-mode rules),
/// by the first reason they cannot; (2) what its resources are (constant buffers in the frame ring / copied at the draw, views, samplers, fixed-function vertex
/// input); (3) do the engine object fields a GPU translation would read still hold at the next graphics submit (when the GPU starts), and do the bytes of constant
/// buffers that are copied at the draw.
bool GdCensusOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_GD_CENSUS"); return e != nullptr && e[0] == '1'; }();
    return on;
}
u32 GdWhy(const Stage& st) {
    using BT = VkbShader::BufferType;
    for (const auto& b : st.info->buffers) {
        if (b.buffer_type == BT::Flatbuf) return 0;
        if (b.buffer_type == BT::BdaPagetable || b.buffer_type == BT::FaultBuffer) return 3;
        if (!VkbShader::Indexed::IsIndexedBufferType(b.buffer_type)) return 2;
        if (b.buffer_type == BT::Guest && b.is_written) return 1;
        if (b.buffer_type == BT::SharedMemory) return 7;
    }
    for (const auto& image : st.info->images) {
        if (!VkbShader::Indexed::IsIndexedImage(image) || image.mip_fallback_mode == VkbShader::MipStorageFallbackMode::DynamicIndex) return 4;
    }
    return 8;
}
std::atomic<u64> gd_draws{0}, gd_why[9]{}, gd_depth_n{0}, gd_depth_ok{0}, gd_kind_n[3]{}, gd_kind_ok[3]{}, gd_attr{0}, gd_attr_ok{0}, gd_cb_ring{0}, gd_cb_copy{0},
    gd_cb_other{0}, gd_res{0}, gd_samplers{0}, gd_special{0}, gd_progconst{0}, gd_unmapped{0}, gd_snap_n{0}, gd_snap_changed{0}, gd_cb_hash_n{0}, gd_cb_hash_changed{0},
    gd_checks{0}, gd_variants{0};
std::mutex gd_mutex;
std::unordered_map<const void*, u32> gd_variant_why;
struct GdSnap {
    u64 object, word, address;
    u32 size;
    u64 hash;
};
thread_local std::vector<GdSnap> t_gd_snaps;
thread_local u64 t_gd_submit = 0;
u64 GdWord(u32 kind, u64 object) {
    if (kind == 3) {
        return Rd<u64>(object, 0x60) ^ (u64{Rd<u32>(object, 0x180)} << 40);
    }
    const u64 r = Rd<u64>(object, 0x30);
    return r ^ (u64{Rd<u32>(object, 0x44)} << 56) ^ (r != 0 && IsHeapPointer(r) ? Rd<u64>(r, 0x30) * 0x9e3779b97f4a7c15ull : 0);
}
u64 GdHash(u64 address, u32 size) {
    std::array<u8, 256> bytes{};
    const u32 n = std::min<u32>(size, 256);
    if (!runtime_memory_read_backing(address, bytes.data(), n)) {
        return 0;
    }
    u64 h = 0xcbf29ce484222325ull;
    for (u32 i = 0; i < n; ++i) {
        h = (h ^ bytes[i]) * 0x100000001b3ull;
    }
    return h;
}
void GdSources(u64 ctx, const Stage& st) {
    for (const auto* list : {&st.buffers, &st.images, &st.samplers}) {
        for (const Source& src : *list) {
            if (src.cls == Source::Class::Special) {
                gd_special.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            if (src.cls == Source::Class::ProgramConstant) {
                gd_progconst.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            if (src.cls == Source::Class::Unmapped) {
                gd_unmapped.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            if (src.kind == 2) {
                gd_samplers.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            const u64 object = SlotObject(ctx, st.index, src.kind, src.slot);
            if (object == 0) {
                continue;
            }
            GdSnap s{object, GdWord(src.kind == 3 ? 3 : 1, object), 0, 0, 0};
            if (src.kind == 3) {
                const u64 address = static_cast<u64>(Rd<u32>(object, 0x60)) | static_cast<u64>(Rd<u32>(object, 0x64) & 0xffu) << 32;
                const u32 size = Rd<u32>(object, 0x180);
                Core::Vkb::BufferWindow w;
                if (address == 0 || size == 0) {
                    gd_cb_other.fetch_add(1, std::memory_order_relaxed);
                } else if (Core::Vkb::ConstantInRing(address, size, w)) {
                    gd_cb_ring.fetch_add(1, std::memory_order_relaxed);
                } else {
                    gd_cb_copy.fetch_add(1, std::memory_order_relaxed);
                    s.address = address, s.size = size, s.hash = GdHash(address, size);
                }
            } else {
                gd_res.fetch_add(1, std::memory_order_relaxed);
            }
            if (t_gd_snaps.size() < 65536) {
                t_gd_snaps.push_back(s);
            }
        }
    }
}
void GdCensus(u64 ctx, const Variant& v, u32 kind) {
    const u64 submit = Core::Vkb::GraphicsSubmits();
    if (submit != t_gd_submit) { // the GPU has started the work these draws went with: do the objects still say the same?
        for (const GdSnap& s : t_gd_snaps) {
            gd_snap_n.fetch_add(1, std::memory_order_relaxed);
            if (GdWord(s.address != 0 ? 3 : 1, s.object) != s.word) {
                gd_snap_changed.fetch_add(1, std::memory_order_relaxed);
            }
            if (s.address != 0) {
                gd_cb_hash_n.fetch_add(1, std::memory_order_relaxed);
                if (GdHash(s.address, s.size) != s.hash) {
                    gd_cb_hash_changed.fetch_add(1, std::memory_order_relaxed);
                }
            }
        }
        gd_checks.fetch_add(1, std::memory_order_relaxed);
        t_gd_snaps.clear();
        t_gd_submit = submit;
    }
    u32 why = 8;
    {
        std::scoped_lock lock{gd_mutex};
        auto [it, fresh] = gd_variant_why.try_emplace(&v, 8u);
        if (fresh) {
            gd_variants.fetch_add(1, std::memory_order_relaxed);
            it->second = GdWhy(v.vs);
            if (it->second == 8 && v.has_ps) {
                it->second = GdWhy(v.ps);
            }
        }
        why = it->second;
    }
    const bool ok = why == 8;
    gd_draws.fetch_add(1, std::memory_order_relaxed);
    gd_why[why].fetch_add(1, std::memory_order_relaxed);
    gd_kind_n[std::min<u32>(kind, 2)].fetch_add(1, std::memory_order_relaxed);
    gd_kind_ok[std::min<u32>(kind, 2)].fetch_add(ok ? 1 : 0, std::memory_order_relaxed);
    if (t_depth_pass) {
        gd_depth_n.fetch_add(1, std::memory_order_relaxed);
        gd_depth_ok.fetch_add(ok ? 1 : 0, std::memory_order_relaxed);
    }
    if (!v.attributes.empty()) {
        gd_attr.fetch_add(1, std::memory_order_relaxed);
        gd_attr_ok.fetch_add(ok ? 1 : 0, std::memory_order_relaxed);
    }
    GdSources(ctx, v.vs);
    if (v.has_ps) {
        GdSources(ctx, v.ps);
    }
}
nlohmann::json GdReport() {
    nlohmann::json by = nlohmann::json::object();
    for (u32 i = 0; i < 8; ++i) {
        by[RecRefusedNames[i]] = gd_why[i].load();
    }
    by["eligible"] = gd_why[8].load();
    return {{"draws", gd_draws.load()}, {"variants", gd_variants.load()}, {"by_why", by},
            {"depth_pass_n_ok", {gd_depth_n.load(), gd_depth_ok.load()}},
            {"kind_n_ok", {gd_kind_n[0].load(), gd_kind_ok[0].load(), gd_kind_n[1].load(), gd_kind_ok[1].load(), gd_kind_n[2].load(), gd_kind_ok[2].load()}},
            {"vertex_attributes_n_ok", {gd_attr.load(), gd_attr_ok.load()}}, {"cb_ring_copy_other", {gd_cb_ring.load(), gd_cb_copy.load(), gd_cb_other.load()}},
            {"resources_samplers_special_progconst_unmapped", {gd_res.load(), gd_samplers.load(), gd_special.load(), gd_progconst.load(), gd_unmapped.load()}},
            {"object_words_checked_changed", {gd_snap_n.load(), gd_snap_changed.load()}},
            {"copied_cb_bytes_checked_changed", {gd_cb_hash_n.load(), gd_cb_hash_changed.load()}}, {"submit_checks", gd_checks.load()}};
}
void DrawImpl(u64 ctx, u32 kind, u64 a1, u64 a2, u64 a3);
/// R7 step B: the generator's hint and the per-thread pipeline cache of record-mode draws. Its key holds every context word the fixed state and the variant key read
/// in a cascade pass (shaders, input layout, state objects, depth target, viewport, the batch's views, the material and its render object), so a hit is exactly the slow
/// path's answer; TLG_VKB_R7_VERIFY=1 computes the slow path too and counts disagreements.
struct StepHint {
    u64 batch{}, material{};
    bool valid{};
};
thread_local StepHint t_hint;
std::atomic<u64> c_pipe_hits{0}, c_pipe_misses{0}, c_pipe_verify{0}, c_pipe_verify_diff{0};
void SetStepHint(u64 batch, u64 material) {
    t_hint = {batch, material, true};
}
void ClearStepHint() {
    t_hint.valid = false;
}
/// R7 step D: the context words the fixed state (Fixed::Build's key) and the variant key (VariantKeyFast) read
inline u64 IdOf(u64 object) {
    return object != 0 ? Rd<u64>(object, 0x10) : 0;
}
void LeanWords(u64 ctx, u32 kind, u64 vs, u64 ps, std::array<u64, 24>& w) {
    const u64 blend = Rd<u64>(ctx, 0x46f0), raster = Rd<u64>(ctx, 0x46c8), ds = Rd<u64>(ctx, 0x46e0), dsv = Rd<u64>(ctx, CtxDepthStencilView), il = Rd<u64>(ctx, CtxInputLayout);
    w[0] = vs, w[1] = IdOf(vs), w[2] = ps, w[3] = ps != 0 ? IdOf(ps) : 0;
    w[4] = il, w[5] = il != 0 ? Rd<u64>(vs + 0x30, 0xe0) : 0; // the input layout and the fetch object
    w[6] = blend, w[7] = IdOf(blend), w[8] = raster, w[9] = IdOf(raster), w[10] = ds, w[11] = IdOf(ds);
    w[12] = dsv, w[13] = IdOf(dsv);
    w[14] = Rd<u64>(ctx, 0x46e8) | u64{Rd<u32>(ctx, 0x4480)} << 8 | u64{kind} << 40 | u64{Rd<u64>(ctx, 0x130e0) != 0} << 44;
    w[15] = Rd<u64>(ctx, 0x46f8), w[16] = Rd<u64>(ctx, 0x4700); // blend factor
    w[17] = Rd<u64>(ctx, 0x44ec), w[18] = Rd<u64>(ctx, 0x44f4), w[19] = Rd<u64>(ctx, 0x44fc); // viewport
    u64 t = 0;
    for (u32 cb = 0; cb < 8; ++cb) {
        t = (t ^ Rd<u64>(ctx, CtxRenderTargets + cb * 8)) * 0x100000001b3ull;
    }
    w[20] = t;
    for (u32 stage = 0; stage < 2; ++stage) { // the objects in the shader slots each stage uses (the variant key's object classes)
        const u64 shader = stage == 0 ? vs : ps;
        u64 h = 0x84222325ull + stage;
        if (shader != 0) {
            const u64 masks[2] = {Rd<u64>(shader, 0x30 + 0xc0), Rd<u64>(shader, 0x30 + 0xc8)};
            for (u32 half = 0; half < 2; ++half) {
                for (u64 bits = masks[half]; bits != 0; bits &= bits - 1) {
                    const u32 slot = half * 64 + static_cast<u32>(std::countr_zero(bits));
                    const u64 object = Rd<u64>(ctx, SrvTable(stage) + slot * 8);
                    h = (h ^ object ^ (u64{slot} << 56)) * 0x100000001b3ull;
                    h = (h ^ (object == 0 ? 0 : RowByPointer() ? u64{Core::Vkb::ObjectPointerGen(object)} | (1ull << 40) : Rd<u64>(object, 0x10))) * 0x100000001b3ull; // G3: no read of the object
                }
            }
        }
        w[21 + stage] = h;
    }
    w[23] = ps != 0 ? Rd<u64>(ps, 0x120) : 0; // (the pixel shader's Gnm block: the export mask the fixed state reads)
}
/// GPU-driven bound, kill experiment only (TLG_VKB_TEST_RAW_ONLY=1, nothing is drawn): every draw does only what stays on the CPU in "raw capture, GPU
/// translation": the pipeline found by a per-thread cache keyed by the context words (LeanWords: shaders, state objects, targets, viewport, the slot objects' ids),
/// then a raw record written (per source of both stages: the slot's object, for a constant buffer its current address and size; the draw's arguments and index view),
/// then the draw is dropped. Against TLG_VKB_TEST_NO_CAPTURE=1 (nothing at all): the cost of the CPU part of the design.
struct RawPipe {
    u64 hash{};
    std::array<u64, 24> words{};
    const Variant* v{};
};
struct RawState {
    std::vector<RawPipe> pipes = std::vector<RawPipe>(65536);
    u64 draws = 0;
    std::vector<u64> ring = std::vector<u64>(1u << 17);
    u32 at = 0;
};
thread_local RawState* t_raw = nullptr;
std::atomic<u64> c_raw_draws{0}, c_raw_hits{0}, c_raw_misses{0}, c_raw_words{0};
void RawOnly(u64 ctx, u32 kind, u64 a1, u64 a2, u64 a3) {
    if (t_raw == nullptr) {
        t_raw = new RawState();
    }
    RawState& r = *t_raw;
    const u64 vs = Rd<u64>(ctx, CtxVertexShader);
    const u64 ps = Rd<u64>(ctx, CtxPixelShader);
    if (vs == 0) {
        return;
    }
    std::array<u64, 24> words;
    LeanWords(ctx, kind, vs, ps, words);
    u64 h = 0xcbf29ce484222325ull;
    for (const u64 w : words) {
        h = (h ^ w) * 0x100000001b3ull;
    }
    RawPipe& slot = r.pipes[static_cast<u32>(h >> 48) & 65535];
    if ((++r.draws & 1023) == 0) {
        c_raw_draws.fetch_add(1024, std::memory_order_relaxed);
    }
    const Variant* v = nullptr;
    if (slot.hash == h && slot.words == words) {
        v = slot.v;
        ++r.at; // (a local counter: no shared atomic on the hot path)
    } else {
        c_raw_misses.fetch_add(1, std::memory_order_relaxed);
        const VkbVulkan::FixedState* fixed = Nd::FixedStateOf(ctx);
        if (fixed == nullptr) {
            return;
        }
        const u64 fetch = Nd::FetchObjectOf(ctx, vs);
        const u64 key = VariantKey(ctx, vs, ps, fetch, fixed, kind == 2);
        std::scoped_lock lock{mutex};
        if (!Ready()) {
            return;
        }
        auto [it, fresh] = variants.try_emplace(key);
        if (fresh) {
            it->second = std::make_unique<Variant>();
            Compile(ctx, vs, ps, fetch, *fixed, *it->second, kind == 2);
        }
        if (!it->second->ok) {
            c_skip_not_compiled.fetch_add(1, std::memory_order_relaxed); // (counted like the recorded path's skip)
            return;
        }
        v = it->second.get();
        slot.hash = h, slot.words = words, slot.v = v;
    }
    // the raw record
    u64* out = r.ring.data();
    u32 at = r.at & ((1u << 17) - 1);
    if (at + 512 > r.ring.size()) {
        at = 0;
    }
    u32 n = 0;
    out[at + n++] = reinterpret_cast<u64>(v);
    out[at + n++] = a1, out[at + n++] = a2, out[at + n++] = a3;
    out[at + n++] = Rd<u64>(ctx, 0x58), out[at + n++] = Rd<u64>(ctx, 0x60), out[at + n++] = Rd<u32>(ctx, 0x4724);
    const auto stage = [&](const Stage& st) {
        for (const auto* list : {&st.buffers, &st.images, &st.samplers}) {
            for (const Source& src : *list) {
                if (src.cls != Source::Class::Slot || n > 480) {
                    continue;
                }
                const u64 object = SlotObject(ctx, st.index, src.kind, src.slot);
                out[at + n++] = object;
                if (src.kind == 3 && object != 0) {
                    out[at + n++] = static_cast<u64>(Rd<u32>(object, 0x60)) | static_cast<u64>(Rd<u32>(object, 0x64) & 0xffu) << 32 | u64{Rd<u32>(object, 0x180)} << 40;
                }
            }
        }
    };
    stage(v->vs);
    if (v->has_ps) {
        stage(v->ps);
    }
    for (const Source& src : v->attributes) { // the vertex buffers of a fixed-function vertex input
        if (src.cls == Source::Class::Slot && n < 500) {
            out[at + n++] = SlotObject(ctx, 0, src.kind, src.slot);
        }
    }
    r.at = at + n;
}
void SetDepthPass(bool on) {
    t_depth_pass = on;
}
void FlushBatch() {
    t_flush_reason = 2;
    FlushBatchHere();
}
void Draw(u64 ctx, u32 kind, u64 a1, u64 a2, u64 a3) {
    // GPU-driven bound, kill experiment only (TLG_VKB_TEST_NO_CAPTURE=1, nothing is drawn): every draw returns before our capture, so the render thread runs the
    // engine alone: the fps ceiling of moving all per-draw work off the CPU
    static const bool no_capture = [] { const char* e = std::getenv("TLG_VKB_TEST_NO_CAPTURE"); return e != nullptr && e[0] == '1'; }();
    if (no_capture || Core::TestDelay::NoCapture()) { // (K2: also live through /test_delay?no_capture=1)
        c_draws.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    static const bool raw_only = [] { const char* e = std::getenv("TLG_VKB_TEST_RAW_ONLY"); return e != nullptr && e[0] == '1'; }();
    if (raw_only) {
        RawOnly(ctx, kind, a1, a2, a3);
        return;
    }
    if (t_depth_pass && DepthCensusOn()) {
        const u64 t0 = NowNs();
        DrawImpl(ctx, kind, a1, a2, a3);
        c_dc_draw_ns.fetch_add(NowNs() - t0, std::memory_order_relaxed);
        return;
    }
    // Both snapshots surround the actual draw outside the graphics
    // mutex. Leave the game's normal draw and its side effects intact.
    const bool hdr=kind==1 && a1==3 && !a2 && Core::SceneCapture::g_tapping.load(std::memory_order_relaxed)
        && Core::GeometryCapture::BeginHdr(ctx);
    DrawImpl(ctx, kind, a1, a2, a3);
    if(hdr)Core::GeometryCapture::EndHdr();
}
void DrawImplBody(u64 ctx, u32 kind, u64 a1, u64 a2, u64 a3);
void DrawImpl(u64 ctx, u32 kind, u64 a1, u64 a2, u64 a3) {
    if (Core::G0Census::On()) [[unlikely]] { // G0 census: capture time by the class of the bound targets; jobs made meanwhile take the class
        const u8 cls = Core::G0Census::ClassOfCtx(ctx);
        Core::G0Census::SetCurrent(cls);
        const u64 t0 = NowNs();
        DrawImplBody(ctx, kind, a1, a2, a3);
        Core::G0Census::NoteCapture(cls, NowNs() - t0);
        Core::G0Census::SetCurrent(0xff);
        return;
    }
    DrawImplBody(ctx, kind, a1, a2, a3);
}
void DrawImplBody(u64 ctx, u32 kind, u64 a1, u64 a2, u64 a3) {
    c_draws.fetch_add(1, std::memory_order_relaxed);
    // sensitivity experiment: TLG_VKB_SPIN_NS=N spends N ns more per draw on the render thread (how much of its time is on the frame's critical path)
    static const u64 spin_ns = [] { const char* e = std::getenv("TLG_VKB_SPIN_NS"); return e != nullptr ? std::strtoull(e, nullptr, 10) : 0ull; }();
    if (spin_ns != 0) {
        const u64 until = NowNs() + spin_ns;
        while (NowNs() < until) {
        }
    }
    c_by_kind[std::min<u32>(kind, 2)].fetch_add(1, std::memory_order_relaxed);
    const u64 vs = Rd<u64>(ctx, CtxVertexShader);
    const u64 ps = Rd<u64>(ctx, CtxPixelShader);
    if (vs == 0 || !IsHeapPointer(vs) || Rd<u64>(vs, 0x120) == 0 || (ps != 0 && (!IsHeapPointer(ps) || Rd<u64>(ps, 0x120) == 0))) {
        c_no_vs.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    // a vertex shader variant, a hull / domain or geometry stage, a dispatch draw: the pipeline is vertex plus pixel only (counted)
    if (Rd<u64>(vs, 0x420) != 0 || Rd<u64>(ctx, 0x4680) != 0 || Rd<u64>(ctx, 0x4688) != 0 || Rd<u32>(ctx, 0x130c8) == 0x200) {
        c_special.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (t_census_tag != 0) [[unlikely]] { // C8d stage 0 census
        CensusCount(CensusKey::Draws);
        CensusCount(kind == 0 ? CensusKey::Indexed : kind == 2 ? CensusKey::Indirect : CensusKey::Auto);
        if (Rd<u64>(ctx, 0x68) != 0 && Nd::FetchObjectOf(ctx, vs) == 0) {
            CensusCount(CensusKey::LayoutNoFetch);
        }
    }
    // R7 step D: a record-mode draw of a cascade finds its pipeline and fixed state in the per-thread cache, keyed by every context word the fixed state and
    // the variant key read (state objects and their ids, shaders, input layout, targets, viewport, blend factor, stencil reference, topology, the objects in the
    // shader slots the stages use); a hit is the slow path's answer by construction (TLG_VKB_R7_VERIFY=1 checks it)
    t_pipe_pending = false;
    // C8c (G6): with a reference sink on this thread the lean slot is passed by, so that Record notes the draw (the twin still records it: the reference keeps
    // its GPU path). The sink test sits after the cheap tests, so a thread with no sink only adds one thread-local read to a lean candidate.
    if ((t_depth_pass || RecordAll()) && RecordOn() && (kind == 0 || kind == 2) && t_reference_sink == nullptr && Core::SceneCapture::t_draws == nullptr && BatchMatches(ctx) && Ready()) {
        static const bool lean_times = [] { const char* e = std::getenv("TLG_VKB_LEAN_TIMES"); return e != nullptr && e[0] == '1'; }();
        const u64 lt0 = lean_times ? NowNs() : 0;
        struct LeanTimer {
            u64 t0;
            ~LeanTimer() {
                if (t0 != 0) {
                    c_lean_ns.fetch_add(NowNs() - t0, std::memory_order_relaxed);
                    c_lean_n.fetch_add(1, std::memory_order_relaxed);
                }
            }
        } lean_timer{lt0};
        std::array<u64, 24> words{};
        LeanWords(ctx, kind, vs, ps, words);
        if (lean_times) {
            c_lean_words_ns.fetch_add(NowNs() - lt0, std::memory_order_relaxed);
        }
        u64 h = 0xcbf29ce484222325ull;
        for (const u64 w : words) {
            h = (h ^ w) * 0x100000001b3ull;
        }
        PipeSlotLean& slot = Lean().pipes[static_cast<u32>(h >> 52) & 4095];
        if (slot.hash == h && slot.words == words && slot.v != nullptr) {
            c_pipe_hits.fetch_add(1, std::memory_order_relaxed);
            Variant& cv = *static_cast<Variant*>(slot.v);
            static const bool verify = [] { const char* e = std::getenv("TLG_VKB_R7_VERIFY"); return e != nullptr && e[0] == '1'; }();
            if (verify) {
                const VkbVulkan::FixedState* f = Nd::FixedStateOf(ctx);
                const u64 k = f != nullptr ? VariantKey(ctx, vs, ps, Nd::FetchObjectOf(ctx, vs), f, kind == 2) : 0;
                std::scoped_lock lock{mutex};
                const auto r = record_variants.find(k);
                c_pipe_verify.fetch_add(1, std::memory_order_relaxed);
                if (f != slot.fixed || r == record_variants.end() || r->second.get() != &cv) {
                    c_pipe_verify_diff.fetch_add(1, std::memory_order_relaxed);
                }
            }
            if (LeanAppend(ctx, cv, *slot.fixed, kind, a1, a2, a3)) {
                if (display_stage::observing) [[unlikely]]
                    display_stage::observing->Draw(ctx,Rd<u64>(ctx,CtxRenderTargets),static_cast<u32>(cv.color_formats[0]));
                if (t_census_tag != 0) [[unlikely]] {
                    CensusCount(CensusKey::Lean);
                }
                return;
            }
            c_lean_refused.fetch_add(1, std::memory_order_relaxed);
        } else {
            c_pipe_misses.fetch_add(1, std::memory_order_relaxed);
            t_pipe_words16 = words, t_pipe_hash = h, t_pipe_pending = true; // filled below, when the slow path has the answer
        }
    }
    const u64 fs0 = TimesOn() ? NowNs() : 0;
    const VkbVulkan::FixedState* fixed = Nd::FixedStateOf(ctx);
    if (TimesOn()) {
        c_fixed_ns.fetch_add(NowNs() - fs0, std::memory_order_relaxed);
    }
    if (fixed == nullptr) {
        c_no_fixed.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const u64 fetch = Nd::FetchObjectOf(ctx, vs);
    const u64 k0 = TimesOn() ? NowNs() : 0;
    const u64 key = VariantKey(ctx, vs, ps, fetch, fixed, kind == 2);
    // O2 bound (debug, TLG_VKB_O2_TWICE=1): the fixed state and the variant key computed a second time and thrown away: the fps drop is their cost (L-KEY's ceiling,
    // note 96), measured without timers and without a wrong pipeline
    static const bool o2_twice = [] { const char* e = std::getenv("TLG_VKB_O2_TWICE"); return e != nullptr && e[0] == '1'; }();
    if (o2_twice) {
        const VkbVulkan::FixedState* again = Nd::FixedStateOf(ctx);
        volatile u64 sink = again != nullptr ? VariantKey(ctx, vs, ps, Nd::FetchObjectOf(ctx, vs), again, kind == 2) : 0;
        (void)sink;
    }
    if (TimesOn()) {
        c_key_ns.fetch_add(NowNs() - k0, std::memory_order_relaxed);
    }
    const u64 vl0 = TimesOn() ? NowNs() : 0;
    std::scoped_lock lock{mutex};
    if (!Ready()) {
        return;
    }
    auto [it, fresh] = variants.try_emplace(key);
    if (TimesOn()) {
        c_variant_find_ns.fetch_add(NowNs() - vl0, std::memory_order_relaxed);
    }
    if (!fresh) {
        c_found.fetch_add(1, std::memory_order_relaxed);
    } else {
        it->second = std::make_unique<Variant>();
        Compile(ctx, vs, ps, fetch, *fixed, *it->second, kind == 2);
    }
    if (!it->second->ok) {
        c_skip_not_compiled.fetch_add(1, std::memory_order_relaxed);
        if (t_census_tag != 0) [[unlikely]] {
            CensusCount(CensusKey::NotCompiled);
        }
        return;
    }
    if (t_census_tag != 0) [[unlikely]] { // C8d stage 0 census: what CanDrawNative would say of this variant (the plain one; graphics mutex held)
        const Variant& cv = *it->second;
        const auto flat = [](const Stage& st) {
            return st.has_flat || (st.info && std::any_of(st.info->buffers.begin(), st.info->buffers.end(),
                                                          [](const auto& b) { return b.buffer_type == VkbShader::BufferType::Flatbuf; }));
        };
        if (flat(cv.vs) || (cv.has_ps && flat(cv.ps))) {
            CensusCount(CensusKey::FlatStage);
        }
        if (!cv.attributes.empty()) {
            CensusCount(CensusKey::Attributes);
            if (Rd<u64>(ctx, 0x68) == 0) {
                CensusCount(CensusKey::AttributesNoLayout);
            }
        }
        if (!cv.has_ps) {
            CensusCount(CensusKey::NoPs);
        }
        if (cv.record) {
            CensusCount(CensusKey::RecordStage);
        }
        if (auto& seen = census_variants[t_census_tag & 15]; seen.size() < 65536) {
            seen.insert(key);
        }
    }
    if (GdCensusOn()) {
        GdCensus(ctx, *it->second, kind);
    }
    if (Core::Vkb::Compute::LanternCensusActive()) { // lantern census: does this draw read the lantern particle state?
        const Variant& lv = *it->second;
        for (const Stage* st : {&lv.vs, &lv.ps}) {
            if (st == &lv.ps && !lv.has_ps) {
                continue;
            }
            for (const Source& src : st->buffers) {
                const u64 object = src.cls == Source::Class::Slot && src.kind == 1 ? SlotObject(ctx, st->index, 1, src.slot) : 0;
                if (object == 0 || (Rd<u32>(object, 0x44) != 1 && Rd<u32>(object, 0x44) != 0xb)) {
                    continue;
                }
                const u64 buffer = Rd<u64>(object, 0x30);
                const u64 bytes = buffer != 0 ? Rd<u32>(buffer, 0x180) : 0;
                u64 offset = 0, size = bytes;
                ViewRangeP(object, true, buffer, bytes, offset, size);
                if (bytes != 0) {
                    Core::Vkb::Compute::LanternDrawRead(Rd<u64>(buffer, 0x30) + offset, size, lv.vs.info ? lv.vs.info->pgm_hash : 0, lv.has_ps && lv.ps.info ? lv.ps.info->pgm_hash : 0, st->index, src.slot);
                }
            }
        }
    }
    if (t_depth_pass && Core::NativeZPassGen::R7CensusOn()) { // R7 research census: the prediction of this draw, and our pipeline for it
        static const bool sized = [] { Core::NativeZPassGen::R7SetFixedBytes(sizeof(VkbVulkan::FixedState)); return true; }();
        (void)sized;
        Core::NativeZPassGen::R7Check(ctx, kind, a1, a2, it->second.get(), fixed);
    }
    // A non-indexed S21 fallback can teach the same record twin used by
    // NativeRow. Leave Record(ctx,...) below on its original plain variant.
    if (kind==1 && frame_passes::transparency::learn_rows && RecordAll() && RecordOn() &&
        FastRowOn() && Core::Vkb::Indexed::On() && !Core::SceneCapture::t_draws) {
        auto [row,create]=record_variants.try_emplace(key);
        if (create) {
            row->second=std::make_unique<Variant>();
            Compile(ctx,vs,ps,fetch,*fixed,*row->second,false,true);
            c_record_twins_made.fetch_add(1,std::memory_order_relaxed);
        }
    }
    if ((t_depth_pass || RecordAll()) && RecordOn() && (kind == 0 || kind == 2) && Core::Vkb::Indexed::On() && Core::SceneCapture::t_draws == nullptr) { // R2 / R3: the cascades' indexed draws through their record-mode twin when it exists
        auto [rit, rfresh] = record_variants.try_emplace(key);
        if (rfresh) {
            rit->second = std::make_unique<Variant>();
            Compile(ctx, vs, ps, fetch, *fixed, *rit->second, kind == 2, true);
            c_record_twins_made.fetch_add(1, std::memory_order_relaxed); // C8d (P-A5): a native cache entry with no twin looks again
        }
        if (rit->second->ok && kind == 0 && Core::Vkb::Indirect::On() && !rit->second->row_twin_tried) { // G1: the draw-row twin, for indirect groups
            rit->second->row_twin_tried = true;
            auto& twin = row_variants[key];
            twin = std::make_unique<Variant>();
            Compile(ctx, vs, ps, fetch, *fixed, *twin, false, true, true);
            if (twin->ok) {
                rit->second->row_twin = twin.get();
            }
        }
        if (rit->second->ok) {
            if (t_pipe_pending) { // R7 step D: the cache learns the slow path's answer
                PipeSlotLean& slot = Lean().pipes[static_cast<u32>(t_pipe_hash >> 52) & 4095];
                slot.hash = t_pipe_hash, slot.words = t_pipe_words16, slot.v = rit->second.get(), slot.fixed = fixed;
                t_pipe_pending = false;
            }
            t_row_failed = false;
            Record(ctx, *rit->second, *fixed, kind, a1, a2, a3);
            if (!t_row_failed) {
                return;
            }
        }
        c_rec_fallback.fetch_add(1, std::memory_order_relaxed);
    }
    if (Core::FrameWalk::DebuggerMode()) [[unlikely]] { // note 89: the shaders of the scene for the freeze
        Core::Vkb::ShaderDump::NoteDraw(it->second->vs.info ? it->second->vs.info->pgm_hash : 0, it->second->has_ps && it->second->ps.info ? it->second->ps.info->pgm_hash : 0);
    }
    static const bool no_draw_record = [] { const char* e = std::getenv("TLG_VKB_NO_DRAW_RECORD"); return e != nullptr && *e == '1'; }(); // kill experiment: variant found, nothing recorded
    // note 62 bound: TLG_VKB_NO_DRAW_RECORD_AFTER=N: the same kill experiment from graphics submit N on (after the load, which the plain switch does not survive)
    static const u64 no_record_after = [] { const char* e = std::getenv("TLG_VKB_NO_DRAW_RECORD_AFTER"); return e != nullptr ? std::strtoull(e, nullptr, 10) : 0ull; }();
    if (t_depth_pass && DepthCensusOn()) {
        DcCensus(ctx, *it->second, fixed, kind);
    }
    if (!no_draw_record && !(no_record_after != 0 && Core::Vkb::GraphicsSubmits() >= no_record_after)) {
        Record(ctx, *it->second, *fixed, kind, a1, a2, a3);
    }
}

// ---- C8b: the typed entry (native plan/c8/c8b-vkb-typed-entry.md, section 5) -------------------------------------------------------------------------------
namespace {
/// The variant key's words from a description (VariantKeyCore: the same value VariantKeyFast gives for a context holding the same objects)
/// C8 rev3 r3g6 (UnitValidation): what one unit's window remembers on this thread. Entries carry the window's epoch (a new window forgets them all).
enum class MemoKind : u8 { Fresh, Shader, Fetch, Key, Count };
constexpr const char* MemoKindNames[] = {"fresh", "shader", "fetch", "key"};
std::array<std::atomic<u64>, static_cast<size_t>(MemoKind::Count)> c_memo_hit{}, c_memo_miss{};
std::atomic<u64> c_memo_units{0}, c_memo_key_evict{0};
bool UnitMemoOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_C8_UNIT_MEMO"); return e == nullptr || e[0] != '0'; }();
    return on;
}
struct UnitMemo {
    u32 depth{};
    u64 epoch{};
    struct Obj {
        u64 object{}, id{}, epoch{};
        u32 gen{};
        u8 flags{}; ///< 1 id validated; 2 shader bits known; 4 +0x120 != 0; 8 +0x420 != 0
    };
    std::array<Obj, 1024> objs{};
    struct Fetch {
        u64 layout{}, vs{}, fetch{}, epoch{};
        u32 layout_gen{}, vs_gen{};
    };
    std::array<Fetch, 64> fetch{};
    struct Key {
        u64 hash{}, key{}, epoch{};
        std::vector<u64> words;
    };
    std::array<Key, 256> keys{};
    Obj* Find(u64 object) {
        Obj& e = objs[((object >> 4) ^ (object >> 14)) & (objs.size() - 1)];
        return &e;
    }
};
thread_local std::unique_ptr<UnitMemo> t_unit_memo_store;
thread_local UnitMemo* t_unit_memo = nullptr; ///< non-null inside a window
inline void MemoCount(MemoKind k, bool hit) {
    (hit ? c_memo_hit : c_memo_miss)[static_cast<size_t>(k)].fetch_add(1, std::memory_order_relaxed);
}
struct DescKeySource {
    const DrawDesc& in;
    u64 InputLayout() const {
        return in.input_layout;
    }
    std::array<u64, 8> Views() const {
        return ViewsOf(in);
    }
    u64 Dsv() const {
        return in.dsv.object;
    }
    u64 Srv(u32 stage, u32 slot) const {
        const SlotBinding* s = FindSlot(in, stage, 1, slot);
        return s != nullptr ? s->object.object : 0;
    }
};
u64 VariantKeyFromRead(const DrawDesc& in) {
    return VariantKeyCore(DescKeySource{in}, in.vs.object, in.ps.object, in.fetch, in.fixed, in.kind == 2); // (C8c G5: as VariantKey(ctx, ..., kind == 2))
}
inline u64 KeyRefWord(const ObjectRef& r) { // (RefWord, defined with the lean cache below)
    return r.id != 0 ? r.id * 0x9e3779b97f4a7c15ull : u64{r.pointer_gen} | 1ull << 63;
}
/// r3g6: inside a unit window the key of the same description words (every object the key reads, by pointer, id and generation; the interned fixed state;
/// the kind) is computed once. Called after CheckDescNative accepted the description (every reference fresh), so equal words name the same objects.
u64 VariantKeyFrom(const DrawDesc& in) {
    UnitMemo* const memo = t_unit_memo;
    if (memo == nullptr) {
        return VariantKeyFromRead(in);
    }
    thread_local std::vector<u64> w;
    w.clear();
    const auto ref = [&](const ObjectRef& r) { w.push_back(r.object), w.push_back(KeyRefWord(r)); };
    ref(in.vs), ref(in.ps);
    w.push_back(in.fetch), w.push_back(in.input_layout), w.push_back(reinterpret_cast<u64>(in.fixed)), w.push_back(in.kind == 2 ? 1 : 0);
    for (const ObjectRef& r : in.rtv) {
        ref(r);
    }
    ref(in.dsv);
    if (in.slot_set) { // r3g10: a shared slot set is immutable: its identity stands for its words
        w.push_back(reinterpret_cast<u64>(in.slot_set.get())), w.push_back(in.slot_set->hash);
    } else {
        for (const SlotBinding& b : SlotsOf(in)) {
            if (b.kind == 1) {
                w.push_back(u64{b.stage} << 16 | b.slot);
                ref(b.object);
            }
        }
    }
    u64 h = 0xcbf29ce484222325ull;
    for (const u64 x : w) {
        h = (h ^ x) * 0x100000001b3ull;
    }
    UnitMemo::Key& k = memo->keys[(h >> 56) & (memo->keys.size() - 1)];
    if (k.epoch == memo->epoch && k.hash == h && k.words == w) {
        MemoCount(MemoKind::Key, true);
        return k.key;
    }
    MemoCount(MemoKind::Key, false);
    if (k.epoch == memo->epoch) {
        c_memo_key_evict.fetch_add(1, std::memory_order_relaxed);
    }
    k.hash = h, k.epoch = memo->epoch, k.words = w, k.key = VariantKeyFromRead(in);
    return k.key;
}
/// Package 4 (L1): the object named is still the one the producer took (its pointer's generation, and its id when given)
/// C8c: which reference of a description was stale, and how (native.stale_by). ObjectPointerGen is a hashed table (65,536 slots) bumped by every engine object
/// creation or deletion whose pointer hashes to the slot, so a changed generation with the id still in place may be another object's churn (gen_only), not
/// this object's deletion; the counts tell the two apart for the producer.
enum class StaleRef : u8 { Vs, Ps, Dsv, Rtv, Index, Args, Vertex, Srv, Sampler, Cb, Count };
enum class StaleHow : u8 { GenOnly, GenAndId, IdOnly, NotHeap, Count };
constexpr const char* StaleRefNames[] = {"vs", "ps", "dsv", "rtv", "index", "args", "vertex", "srv", "sampler", "cb"};
constexpr const char* StaleHowNames[] = {"gen_only", "gen_and_id", "id_only", "not_heap"};
static_assert(std::size(StaleRefNames) == static_cast<size_t>(StaleRef::Count) && std::size(StaleHowNames) == static_cast<size_t>(StaleHow::Count));
std::array<std::array<std::atomic<u64>, static_cast<size_t>(StaleHow::Count)>, static_cast<size_t>(StaleRef::Count)> c_native_stale{};


thread_local bool t_fresh_by_copy = false; ///< r3g12: PortResolver decides freshness from its copies (ids, generations): CheckDescNative's Fresh passes
std::atomic<u64> c_port_sampler_gen_only{0}, c_port_variant_hits{0}, c_port_variant_misses{0};
bool Fresh(const ObjectRef& r, StaleRef what) {
    if (r.object == 0 || t_fresh_by_copy) {
        return true;
    }
    const bool gen_same = Core::Vkb::ObjectPointerGen(r.object) == r.pointer_gen;
    UnitMemo* const memo = t_unit_memo;
    UnitMemo::Obj* e = nullptr;
    if (memo != nullptr && gen_same) { // r3g6: validated earlier in this unit with the same id and generation, and the generation still holds: no read
        e = memo->Find(r.object);
        if (e->epoch == memo->epoch && e->object == r.object && e->id == r.id && e->gen == r.pointer_gen && (e->flags & 1) != 0) {
            MemoCount(MemoKind::Fresh, true);
            return true;
        }
        MemoCount(MemoKind::Fresh, false);
    }
    const bool heap = IsHeapPointer(r.object); // (the id is read only from a heap object)
    const bool id_same = r.id == 0 || (heap && Rd<u64>(r.object, 0x10) == r.id);
    if (gen_same && id_same) {
        if (e != nullptr) {
            if (!(e->epoch == memo->epoch && e->object == r.object && e->id == r.id && e->gen == r.pointer_gen)) {
                *e = {r.object, r.id, memo->epoch, r.pointer_gen, 0};
            }
            e->flags |= 1;
        }
        return true;
    }
    const StaleHow how = r.id != 0 && !heap ? StaleHow::NotHeap : !gen_same && id_same ? StaleHow::GenOnly : !gen_same ? StaleHow::GenAndId : StaleHow::IdOnly;
    c_native_stale[static_cast<size_t>(what)][static_cast<size_t>(how)].fetch_add(1, std::memory_order_relaxed);
    return false;
}
/// r3g6: a fresh shader object's words the checks below read (+0x120 its Gnm block, +0x420 a vertex shader variant), once per unit window (the object was
/// just validated by Fresh with this id and generation; a shader object's words do not change for its life)
u8 ShaderBits(const ObjectRef& r) {
    UnitMemo* const memo = t_unit_memo;
    if (memo != nullptr) {
        UnitMemo::Obj* e = memo->Find(r.object);
        if (e->epoch == memo->epoch && e->object == r.object && e->id == r.id && e->gen == r.pointer_gen && (e->flags & 2) != 0) {
            MemoCount(MemoKind::Shader, true);
            return e->flags;
        }
        MemoCount(MemoKind::Shader, false);
        const u8 bits = static_cast<u8>(2 | (Rd<u64>(r.object, 0x120) != 0 ? 4 : 0) | (Rd<u64>(r.object, 0x420) != 0 ? 8 : 0));
        if (!(e->epoch == memo->epoch && e->object == r.object && e->id == r.id && e->gen == r.pointer_gen)) {
            *e = {r.object, r.id, memo->epoch, r.pointer_gen, 0};
        }
        e->flags |= bits;
        return e->flags;
    }
    return 0;
}
bool ShaderBlock(const ObjectRef& r) {
    return t_unit_memo != nullptr ? (ShaderBits(r) & 4) != 0 : Rd<u64>(r.object, 0x120) != 0;
}
bool ShaderVariant(const ObjectRef& r) {
    return t_unit_memo != nullptr ? (ShaderBits(r) & 8) != 0 : Rd<u64>(r.object, 0x420) != 0;
}
/// r3g6: FetchObjectFor once per unit window for the same layout and vertex shader (both pointer generations unchanged)
u64 FetchFor(u64 layout, u64 vs) {
    UnitMemo* const memo = t_unit_memo;
    if (memo == nullptr) {
        return Nd::FetchObjectFor(layout, vs);
    }
    const u32 lg = Core::Vkb::ObjectPointerGen(layout), vg = Core::Vkb::ObjectPointerGen(vs);
    UnitMemo::Fetch& f = memo->fetch[((layout >> 4) ^ (vs >> 4) ^ (vs >> 12)) & (memo->fetch.size() - 1)];
    if (f.epoch == memo->epoch && f.layout == layout && f.vs == vs && f.layout_gen == lg && f.vs_gen == vg) {
        MemoCount(MemoKind::Fetch, true);
        return f.fetch;
    }
    MemoCount(MemoKind::Fetch, false);
    f = {layout, vs, Nd::FetchObjectFor(layout, vs), memo->epoch, lg, vg};
    return f.fetch;
}
/// The description's own checks (no variant; no lock needed: engine objects and the pointer generations only). C8d (P-A5): run per draw by the native lean
/// lookup too, so its answers stay CanDrawNativeLocked's.
bool CheckDescNative(const DrawDesc& in, NativeWhy& why) {
    const ReadSite read_site{RS::CheckDesc}; // r3g5 H1
    const auto refuse = [&](NativeWhy w) {
        why = w;
        return false;
    };
    if (instance == nullptr) { // (Ready() made the device's objects: no variant exists before it)
        return refuse(NativeWhy::NotReady);
    }
    // C8c: auto, indexed and indirect draws; the indexed kinds with an index view in the one format a captured draw takes, the indirect one with its
    // argument buffer; vertex input only with an input layout and at most two vertex buffer slots
    const bool indexed = in.kind == 0 || in.kind == 2;
    if (in.kind > 2 || (indexed && (in.index.view.object == 0 || in.index.format != 0x39 || in.index.type > 1)) || (in.kind == 2 && (in.args.object == 0 || (in.args_offset & 3) != 0)) ||
        static_cast<size_t>(in.vertex_count) > in.vertex.size() || (in.input_layout == 0 && in.vertex_count != 0)) {
        return refuse(NativeWhy::Kind);
    }
    if (in.input_layout != 0 && (in.fetch == 0 || in.fetch != FetchFor(in.input_layout, in.vs.object))) {
        return refuse(NativeWhy::FetchMissing); // C8d (P-A7): TakeDrawWorker's fetch gate; a stale fetch object would key another variant
    }
    if (in.fixed == nullptr) {
        return refuse(NativeWhy::NoFixed);
    }
    bool fresh = Fresh(in.vs, StaleRef::Vs) && Fresh(in.ps, StaleRef::Ps) && Fresh(in.dsv, StaleRef::Dsv) && Fresh(in.index.view, StaleRef::Index) &&
                 Fresh(in.args, StaleRef::Args);
    for (u32 i = 0; fresh && i < static_cast<u32>(in.vertex_count); ++i) {
        fresh = Fresh(in.vertex[i].buffer, StaleRef::Vertex);
    }
    for (u32 cb = 0; fresh && cb < 8; ++cb) {
        fresh = (cb < 7 && cb >= in.rtv_count) || Fresh(in.rtv[cb], StaleRef::Rtv);
    }
    for (const SlotBinding& s : SlotsOf(in)) {
        fresh = fresh && (s.kind == 3 ? s.cb.kind != ConstRange::Kind::Engine || Fresh(s.cb.buffer, StaleRef::Cb)
                                      : Fresh(s.object, s.kind == 2 ? StaleRef::Sampler : StaleRef::Srv));
    }
    if (!fresh) {
        return refuse(NativeWhy::ObjectStale);
    }
    // the captured path's checks (DrawImplBody): a vertex shader with its Gnm block, no vertex shader variant, a pixel shader with its block or none
    const u64 vs = in.vs.object, ps = in.ps.object;
    if (vs == 0 || !IsHeapPointer(vs) || !ShaderBlock(in.vs) || (ps != 0 && (!IsHeapPointer(ps) || !ShaderBlock(in.ps))) || ShaderVariant(in.vs)) {
        return refuse(NativeWhy::Unsupported);
    }
    return true;
}
/// What DrawNative checks before it decodes (graphics mutex held): no side effect. `out`: the variant; `key`: its key.
bool CanDrawNativeLocked(const DrawDesc& in, Variant*& out, u64& key, NativeWhy& why) {
    const ReadSite read_site{RS::CanDraw}; // r3g5 H1
    const auto refuse = [&](NativeWhy w) {
        why = w;
        return false;
    };
    if (!CheckDescNative(in, why)) {
        return false;
    }
    key = VariantKeyFrom(in);
    const auto it = variants.find(key);
    if (it == variants.end() || !it->second || !it->second->ok) { // no Compile here: it reads a device context (L6)
        return refuse(NativeWhy::VariantMissing);
    }
    Variant& v = *it->second;
    if (v.record) {
        return refuse(NativeWhy::RecordStage);
    }
    // (C8i: a flat stage is no longer refused here: DecodeFromDesc checks that the description names what its layout reads, BindStage builds it)
    if (!v.attributes.empty() && in.input_layout == 0) { // (C8c P-A6: the attributes are decoded from the description's input layout and vertex slots)
        return refuse(NativeWhy::Attributes);
    }
    // C8l: the draws that hand work to the AA, frame generation or the HDR output (the HDR output pass, the motion pass, the final enlarge quad, the game's
    // SMAA) are no longer refused. Every hand-over is made from the job's own fields, the same for a captured and a native draw: Submit sets the HDR pass's
    // image map (BindStage, from the decoded objects), the final quad's no-prerecord and the AA jitter (from the decoded description); DrawJob::Run notes the
    // motion pass, runs the AA upscale in place of the final quad, upscales for the HDR pass and clears the SMAA edge weights instead of drawing them (by the
    // pixel / vertex shader hashes); JoinBatch and both lean paths send them alone, as for a captured draw. A native one must be issued in game order on the
    // thread the captured one would be (the AA decisions are made in that order). TLG_C8_NATIVE_HANDOVER=0: the old refusal (HandOver), to bisect.
    static const bool handover = [] { const char* e = std::getenv("TLG_C8_NATIVE_HANDOVER"); return e == nullptr || e[0] != '0'; }();
    const u64 ps_hash = v.has_ps && v.ps.info ? v.ps.info->pgm_hash : 0ull;
    if (!handover &&
        (v.hdr_out || ps_hash == Core::Vkb::Aa::MotionPassPs || ps_hash == Core::Vkb::Aa::UpscalePs || (v.vs.info && v.vs.info->pgm_hash == Core::Vkb::Aa::SmaaVs))) {
        return refuse(NativeWhy::HandOver);
    }
    if (LateImagesOn()) { // (a debug path: not in C8b)
        return refuse(NativeWhy::Unsupported);
    }
    out = &v;
    return true;
}
thread_local Decoded t_probe; ///< CanDrawNative / DescribeNative (capacity reused)
/// C8b: a decoded native draw forgets its description: the owned spans and the pointer into the caller's DrawDesc (no later Record or probe may see them).
/// RAII, so every exit of DrawNative / CanDrawNative / DescribeNative clears them.
struct ForgetNative {
    Decoded& d;
    ~ForgetNative() {
        d.native = nullptr;
        d.stage[0].owned.clear(), d.stage[1].owned.clear();
        d.stage[0].owned_hash.clear(), d.stage[1].owned_hash.clear();
        d.srv.clear();
    }
};

/// C8d (P-A5): CanDrawNativeLocked's variant answer per thread, keyed by the description words the variant key and the variant checks read (CheckDescNative
/// still runs per draw): the shaders, the fetch object, the input layout, the interned fixed state, the kind, the depth view, the targets, and every shader
/// resource view slot of the description (a superset of the slots the masks name). Each reference word mixes its id and pointer generation, so an object
/// replaced at the same pointer misses. A hit is an answer the locked check gave for the same words (variants are never removed); a miss takes the graphics
/// mutex once. An entry with no record-mode twin is looked up again when a twin has been made since. TLG_C8_NATIVE_LEAN_VERIFY=1: every hit is checked
/// against the locked answer (graphics report native.lean.cache_verify_diff, must stay 0).
struct NativeSlot {
    u64 hash{};
    std::array<u64, 12> words{};
    u64 key{};
    Variant* plain{};
    Variant* twin{};
    u64 twins_made{};
    bool plain_flat{}, twin_flat{}; ///< W2: a stage of the variant has flat user data (BindStage writes its shared st.live: Submit keeps the graphics mutex)
};
struct NativeSlots {
    std::array<NativeSlot, 1024> slots{};
};
thread_local NativeSlots* t_native_slots = nullptr;
/// W2 counters: graphics mutex acquisitions on the native path, inside DrawNative (per native draw) and in the probes (CanDrawNative, DescribeNative)
std::atomic<u64> c_native_locks_draw{0}, c_native_locks_probe{0};
thread_local bool t_native_in_draw = false; ///< W2: set by DrawNative (its locks count as draw locks)
inline void NoteNativeLock() {
    (t_native_in_draw ? c_native_locks_draw : c_native_locks_probe).fetch_add(1, std::memory_order_relaxed);
}
/// W2: does Submit of this variant write state shared by the variant (the flat user data of a stage: st.live, st.info's flat buffer)? Then it keeps the mutex.
bool VariantWritesShared(const Variant& v) {
    return FlatStage(v.vs) || (v.has_ps && FlatStage(v.ps));
}
/// r3m4 (TLG_C8_PORT_LOCKFREE=1, default off). Audit of a port draw with a non-flat variant: Submit / DecodeFromDesc touch only thread-local memos
/// (t_targets, t_decoded, t_probe), atomics, the host ring (its own lock, per-thread pins, generation checks), Stream::Enqueue (already called without the
/// mutex by W2), the variant (immutable after creation; its stage Info is owned per variant and written only by a flat stage) and the PortDraw (immutable).
bool PortLockFreeOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_C8_PORT_LOCKFREE"); return e != nullptr && e[0] == '1'; }();
    return on;
}
std::atomic<u64> c_port_probe_lock_free{0};
std::atomic<u64> c_native_cache_hits{0}, c_native_cache_misses{0}, c_native_cache_verify{0}, c_native_cache_verify_diff{0};
bool NativeLeanVerify() {
    static const bool on = [] { const char* e = std::getenv("TLG_C8_NATIVE_LEAN_VERIFY"); return e != nullptr && e[0] == '1'; }();
    return on;
}
/// A reference's identity: its id (never reused; CheckDescNative compares it and the generation per draw), or without one its pointer generation
inline u64 RefWord(const ObjectRef& r) {
    return r.id != 0 ? r.id * 0x9e3779b97f4a7c15ull : u64{r.pointer_gen} | 1ull << 63;
}
void NativeWords(const DrawDesc& in, std::array<u64, 12>& w) {
    w[0] = in.vs.object, w[1] = RefWord(in.vs), w[2] = in.ps.object, w[3] = RefWord(in.ps);
    w[4] = in.fetch, w[5] = in.input_layout, w[6] = reinterpret_cast<u64>(in.fixed);
    w[7] = u64{in.kind} | u64{in.rtv_count} << 8;
    w[8] = in.dsv.object, w[9] = RefWord(in.dsv);
    u64 t = 0xcbf29ce484222325ull;
    for (const ObjectRef& r : in.rtv) {
        t = (t ^ r.object) * 0x100000001b3ull;
        t = (t ^ RefWord(r)) * 0x100000001b3ull;
    }
    w[10] = t;
    // the shader resource views by class only (VariantKeyCore reads ObjectClassMemo of each one; a texture of the same class keeps the variant), by slot
    u64 v = 0x84222325ull;
    for (const SlotBinding& b : SlotsOf(in)) {
        if (b.kind == 1) {
            v = (v ^ (u64{b.stage} << 16 | b.slot)) * 0x100000001b3ull;
            v = (v ^ ObjectClassMemo(b.object.object)) * 0x100000001b3ull;
        }
    }
    w[11] = v;
}
/// (graphics mutex held) the record-mode twin of a variant key, compiled (null: none)
Variant* RecordTwinLocked(u64 key) {
    const auto r = record_variants.find(key);
    return r != record_variants.end() && r->second && r->second->ok ? r->second.get() : nullptr;
}
/// The slot of an accepted description (its plain variant, key and twin); null: refused (`why` set, as CanDrawNativeLocked sets it)
const NativeSlot* NativeLookup(const DrawDesc& in, NativeWhy& why) {
    const ReadSite read_site{RS::Lookup}; // r3g5 H1
    if (!CheckDescNative(in, why)) {
        return nullptr;
    }
    std::array<u64, 12> words;
    NativeWords(in, words);
    u64 h = 0xcbf29ce484222325ull;
    for (const u64 w : words) {
        h = (h ^ w) * 0x100000001b3ull;
    }
    if (t_native_slots == nullptr) {
        t_native_slots = new NativeSlots;
    }
    NativeSlot& s = t_native_slots->slots[static_cast<u32>(h >> 54) & 1023];
    const u64 made = c_record_twins_made.load(std::memory_order_relaxed);
    if (s.plain != nullptr && s.hash == h && s.words == words && (s.twin != nullptr || s.twins_made == made)) {
        c_native_cache_hits.fetch_add(1, std::memory_order_relaxed);
        if (NativeLeanVerify()) [[unlikely]] {
            std::scoped_lock lock{mutex};
            NoteNativeLock();
            Variant* v = nullptr;
            u64 key = 0;
            NativeWhy w = NativeWhy::Unsupported;
            const bool ok = CanDrawNativeLocked(in, v, key, w);
            c_native_cache_verify.fetch_add(1, std::memory_order_relaxed);
            if (!ok || v != s.plain || key != s.key || RecordTwinLocked(key) != s.twin) {
                c_native_cache_verify_diff.fetch_add(1, std::memory_order_relaxed);
                static std::atomic<u32> logged{0};
                if (logged.fetch_add(1, std::memory_order_relaxed) < 8) {
                    LOG_WARNING(Render_Vulkan, "native lean cache differs: locked {} ({}) key {:#x} / cached key {:#x} (vs id {} ps id {})", ok ? "accepted" : "refused",
                                NativeWhyNames[static_cast<size_t>(w)], key, s.key, in.vs.id, in.ps.id);
                }
            }
        }
        return &s;
    }
    c_native_cache_misses.fetch_add(1, std::memory_order_relaxed);
    std::scoped_lock lock{mutex};
    NoteNativeLock();
    Variant* v = nullptr;
    u64 key = 0;
    if (!CanDrawNativeLocked(in, v, key, why)) {
        return nullptr;
    }
    s.hash = h, s.words = words, s.key = key, s.plain = v, s.twin = RecordTwinLocked(key), s.twins_made = made;
    s.plain_flat = VariantWritesShared(*v), s.twin_flat = s.twin != nullptr && VariantWritesShared(*s.twin);
    return &s;
}
} // namespace

namespace {
std::array<std::atomic<u64>, static_cast<size_t>(SubmitWhy::Count)> c_native_submit_failed_by{};
thread_local SubmitWhy t_last_drop = SubmitWhy::None; ///< C8d (P-A8): the last DrawNative's Submit exit on this thread
/// C8c: a native draw Submit dropped, by reason; the first 8 logged (reason, kind, variant key, thread, whether its jobs go into a placeholder of a pass made on
/// another thread, the shaders, the first image or buffer it names when that was the reason's object)
void NoteSubmitFailed(const DrawDesc& desc, u64 key, Site site) {
    const SubmitWhy why = t_submit_why;
    c_native_submit_failed_by[std::min<size_t>(static_cast<size_t>(why), c_native_submit_failed_by.size() - 1)].fetch_add(1, std::memory_order_relaxed);
    static std::atomic<u32> logged{0};
    if (logged.fetch_add(1, std::memory_order_relaxed) >= 8) {
        return;
    }
    LOG_WARNING(Render_Vulkan,
                "vkb native draw dropped by Submit: {} (kind {}, count {}, variant key {:#x}, family {}, thread '{}', splice {}, vs id {} ps id {}, dsv id {}, rtvs {}, "
                "index view id {}, args id {} offset {})",
                SubmitWhyNames[static_cast<size_t>(why)], desc.kind, desc.count, key, site.family, Common::GetCurrentThreadName(), Stream::SinkOpenSerial() != 0,
                desc.vs.id, desc.ps.id, desc.dsv.id, desc.rtv_count, desc.index.view.id, desc.args.id, desc.args_offset);
}

std::atomic<u64> c_native_lean_opened{0}, c_native_lean_not_eligible{0}, c_native_lean_no_twin{0}, c_native_lean_decode{0}, c_native_lean_row_fallback{0},
    c_native_lean_engine_cb{0};
/// W2: the path a native draw took (issued, or dropped by Submit as the captured path drops it): appended as a lean row; a lean batch opened through Submit with
/// the twin, under the graphics mutex or (TLG_C8_NATIVE_LEAN_RT=1) without it; the RT path's Submit with the plain variant without the mutex or, for a variant
/// with flat user data, with it; the plain path (the mutex for the whole draw)
enum class NativePath : u32 { LeanAppend, LeanOpenLocked, LeanOpenFree, RtFree, RtLocked, Plain, Count };
constexpr std::array<const char*, static_cast<size_t>(NativePath::Count)> NativePathNames{"lean_append", "lean_open_locked", "lean_open_free", "rt_free", "rt_locked", "plain"};
std::array<std::atomic<u64>, static_cast<size_t>(NativePath::Count)> c_native_path{};
std::array<std::atomic<u64>, static_cast<size_t>(NativePath::Count)> c_native_path_worker{}; ///< C8 rev. 3 §4: the same, on the par workers (vkb:Pass*)
/// C8 rev. 3 §4: this thread is a par worker (its name starts with vkb:Pass; looked at once per thread)
bool OnParWorker() {
    thread_local const s8 worker = Common::GetCurrentThreadName().rfind("vkb:Pass", 0) == 0 ? 1 : 0;
    return worker != 0;
}
inline void NotePath(NativePath p) {
    c_native_path[static_cast<size_t>(p)].fetch_add(1, std::memory_order_relaxed);
    if (OnParWorker()) {
        c_native_path_worker[static_cast<size_t>(p)].fetch_add(1, std::memory_order_relaxed);
    }
}
std::atomic<u64> c_native_rt_not_eligible{0}, c_native_rt_refused{0};
/// C8d (P-A5): a native draw as a lean row. Taken where a captured draw would take its record-mode twin (a record pass, an indexed or indirect draw, no
/// reference sink on this thread, the G1 row tables on), when the variant has a twin: appended to the open batch of its targets without the graphics mutex,
/// or, for the first draw of a batch (or one LeanAppend's tests refuse), issued through Submit with the twin under the mutex, which opens the batch as a
/// captured record-mode draw does. True: taken (appended, issued, or dropped by Submit as the current path drops it, counted the same way). False: nothing
/// was enqueued; the current path runs (a refusal, no twin, a decode the twin refuses, or a row that cannot be built: drawn the plain way, as Record does).
bool DrawNativeLean(const DrawDesc& desc, Site site) {
    // S21 is ordered, direct and non-indexed. Reuse the GPU resource table
    // and record twin, never the indexed batcher or the unlocked submit.
    const bool particle_row=site.particle_rows && desc.kind==1;
    if (!(t_depth_pass || RecordAll()) || !RecordOn() || !Core::Vkb::Indexed::On() || (!particle_row && desc.kind != 0 && desc.kind != 2) || t_reference_sink != nullptr ||
        !FastRowOn() || FastRowVerify()) {
        c_native_lean_not_eligible.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    NativeWhy why = NativeWhy::Unsupported;
    const NativeSlot* s = NativeLookup(desc, why);
    if (s == nullptr) {
        return false; // (the current path refuses it again and counts the reason)
    }
    if (s->twin == nullptr) {
        c_native_lean_no_twin.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    Variant& twin = *s->twin;
    const ForgetNative forget{t_decoded};
    if (!DecodeFromDesc(desc, twin, t_decoded, why)) {
        c_native_lean_decode.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    // bisect lever (TLG_C8_NATIVE_LEAN_ENGINE_CB=0): a draw that binds an engine constant buffer takes the current path. The lean row copies a pool constant
    // buffer (a material) at the native draw (FastRow's R7 copy); the plain path reads it in place at execution (note 98)
    static const bool engine_cb = [] { const char* e = std::getenv("TLG_C8_NATIVE_LEAN_ENGINE_CB"); return e == nullptr || e[0] != '0'; }();
    if (!engine_cb && t_decoded.engine_cbs != 0) {
        c_native_lean_engine_cb.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    if (!particle_row && NativeLeanAppend(t_decoded, twin, *desc.fixed)) {
        c_native_engine_constants.fetch_add(t_decoded.engine_cbs, std::memory_order_relaxed);
        c_native_draws.fetch_add(1, std::memory_order_relaxed);
        NotePath(NativePath::LeanAppend);
        return true;
    }
    c_native_lean_refused.fetch_add(1, std::memory_order_relaxed);
    // W2 (TLG_C8_NATIVE_LEAN_RT=1): the twin has no flat stage (RecordEligibleStage), so its Submit writes no variant-shared state: no mutex
    const bool lock_free = !particle_row && NativeLeanRtOn() && !s->twin_flat;
    std::unique_lock<decltype(mutex)> lock{mutex, std::defer_lock};
    if (!lock_free) {
        lock.lock(); // (as the current path's Submit; once per batch)
        NoteNativeLock();
    }
    t_submit_why = SubmitWhy::None;
    t_row_failed = false;
    const bool ok = Submit(t_decoded, twin, *desc.fixed, particle_row);
    if (!ok && t_row_failed) { // nothing was enqueued (ring slices may be pinned): drawn the plain way
        t_row_failed = false;
        c_native_lean_row_fallback.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    c_native_engine_constants.fetch_add(t_decoded.engine_cbs, std::memory_order_relaxed);
    if (!ok) {
        c_native_submit_failed.fetch_add(1, std::memory_order_relaxed);
        NoteSubmitFailed(desc, s->key, site);
        t_last_drop = t_submit_why;
        return true;
    }
    if (particle_row) site.particle_rows->fetch_add(1,std::memory_order_relaxed);
    c_native_lean_opened.fetch_add(1, std::memory_order_relaxed);
    c_native_draws.fetch_add(1, std::memory_order_relaxed);
    NotePath(lock_free ? NativePath::LeanOpenFree : NativePath::LeanOpenLocked);
    return true;
}

/// W2 (TLG_C8_NATIVE_LEAN_RT=1): a native draw the lean row did not take (an auto draw, a variant with no record-mode twin, a pass out of record mode: the
/// render-thread families) issued through Submit with its plain variant, as the plain path issues it, but with the variant from the per-thread cache
/// (NativeLookup: the mutex only on a miss) and without the graphics mutex around Submit unless a stage has flat user data (BindStage writes st.live). The
/// captured draw it replaces takes the same Submit (JoinBatch batches it when it would batch: a record-mode twin only, which the lean row handles), so the
/// recorded work is the same. True: issued or dropped by Submit (counted as the plain path counts). False: refused here; the plain path runs.
bool DrawNativeRt(const DrawDesc& desc, Site site) {
    if (t_reference_sink != nullptr) {
        c_native_rt_not_eligible.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    NativeWhy why = NativeWhy::Unsupported;
    const NativeSlot* s = NativeLookup(desc, why);
    if (s == nullptr) {
        c_native_rt_refused.fetch_add(1, std::memory_order_relaxed);
        return false; // (the plain path refuses it again and counts the reason)
    }
    Variant& v = *s->plain;
    const ForgetNative forget{t_decoded};
    if (!DecodeFromDesc(desc, v, t_decoded, why)) {
        c_native_rt_refused.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    const bool locked = s->plain_flat;
    std::unique_lock<decltype(mutex)> lock{mutex, std::defer_lock};
    if (locked) {
        lock.lock();
        NoteNativeLock();
    }
    c_native_engine_constants.fetch_add(t_decoded.engine_cbs, std::memory_order_relaxed);
    t_submit_why = SubmitWhy::None;
    if (!Submit(t_decoded, v, *desc.fixed)) {
        c_native_submit_failed.fetch_add(1, std::memory_order_relaxed);
        NoteSubmitFailed(desc, s->key, site);
        t_last_drop = t_submit_why;
        return true;
    }
    c_native_draws.fetch_add(1, std::memory_order_relaxed);
    NotePath(locked ? NativePath::RtLocked : NativePath::RtFree);
    return true;
}
} // namespace

UnitTimer::~UnitTimer() {
    if (t0 != 0) {
        Core::C8::Bench::Add(phase, static_cast<u64>(static_cast<double>(__rdtsc() - t0) * TscNsPerTick()));
    }
}
nlohmann::json ResolveTscReport() {
    const double npt = TscNsPerTick();
    const u64 units = c_rt_units.load(std::memory_order_relaxed), draws = c_rt_draws.load(std::memory_order_relaxed);
    nlohmann::json per = nlohmann::json::object();
    for (size_t i = 0; i < c_rt_ticks.size(); ++i) {
        const double total_ns = static_cast<double>(c_rt_ticks[i].load(std::memory_order_relaxed)) * npt;
        per[RTNames[i]] = {{"us_per_unit", units ? total_ns / 1000.0 / static_cast<double>(units) : 0.0}, {"ns_per_draw", draws ? total_ns / static_cast<double>(draws) : 0.0}};
    }
    return {{"units", units}, {"draws", draws}, {"ns_per_tick", npt}, {"by_part", per},
            {"note", "fresh = the whole reference walk (probe, process cache, recheck and copy are inside it and also listed apart)"}};
}
nlohmann::json PortReuseReport();
nlohmann::json PortReport() {
    nlohmann::json refused = nlohmann::json::object();
    for (size_t i = 0; i < c_port_refused.size(); ++i) {
        if (const u64 n = c_port_refused[i].load(std::memory_order_relaxed); n != 0) {
            refused[NativeWhyNames[i]] = n;
        }
    }
    return {{"on", PortHandlesOn()}, {"resolved", c_port_resolved.load(std::memory_order_relaxed)}, {"objects_copied", c_port_objects.load(std::memory_order_relaxed)},
            {"draws", c_port_draws.load(std::memory_order_relaxed)}, {"word_misses", c_port_miss.load(std::memory_order_relaxed)},
            {"variant_gone", c_port_variant_gone.load(std::memory_order_relaxed)}, {"refused_at_resolve", refused},
            {"object_cache_hits", c_port_cache_hits.load(std::memory_order_relaxed)}, {"object_recopied", c_port_cache_recopied.load(std::memory_order_relaxed)},
            {"elements_hits", c_port_elements_hits.load(std::memory_order_relaxed)}, {"resolve_tsc", ResolveTscReport()}, {"variant_hits", c_port_variant_hits.load(std::memory_order_relaxed)},
            {"variant_misses", c_port_variant_misses.load(std::memory_order_relaxed)}, {"sampler_gen_only_accepted", c_port_sampler_gen_only.load(std::memory_order_relaxed)}, {"flat_stages_resolved", c_port_flat_resolved.load(std::memory_order_relaxed)}, {"flat_stages_bound", c_port_flat_bound.load(std::memory_order_relaxed)}, {"draws_without_graphics_mutex", c_port_lock_free.load(std::memory_order_relaxed)}, {"probes_without_graphics_mutex", c_port_probe_lock_free.load(std::memory_order_relaxed)}, {"reuse", PortReuseReport()}};
}
nlohmann::json NativePathReport() {
    nlohmann::json all = nlohmann::json::object(), worker = nlohmann::json::object();
    for (size_t i = 0; i < c_native_path.size(); ++i) {
        all[NativePathNames[i]] = c_native_path[i].load(std::memory_order_relaxed);
        worker[NativePathNames[i]] = c_native_path_worker[i].load(std::memory_order_relaxed);
    }
    nlohmann::json memo = {{"on", UnitMemoOn()}, {"units", c_memo_units.load(std::memory_order_relaxed)}, {"key_evict", c_memo_key_evict.load(std::memory_order_relaxed)}};
    for (size_t i = 0; i < std::size(MemoKindNames); ++i) {
        memo[MemoKindNames[i]] = {{"hit", c_memo_hit[i].load(std::memory_order_relaxed)}, {"miss", c_memo_miss[i].load(std::memory_order_relaxed)}};
    }
    return {{"all_threads", all}, {"par_workers", worker}, {"lean", NativeLeanOn()}, {"lean_rt", NativeLeanRtOn()},
            {"submit_failed", c_native_submit_failed.load(std::memory_order_relaxed)}, {"unit_memo", memo},
            {"shared_blocks", {{"decoded", c_shared_blocks_bound.load(std::memory_order_relaxed)}, {"hash_known_binds", c_owned_hash_known.load(std::memory_order_relaxed)}}},
            {"port", PortReport()}};
}
std::shared_ptr<const SlotSet> MakeSlotSet(std::vector<SlotBinding> slots) {
    std::stable_sort(slots.begin(), slots.end(), [](const SlotBinding& a, const SlotBinding& b) {
        return std::tie(a.stage, a.kind, a.slot) < std::tie(b.stage, b.kind, b.slot);
    });
    auto set = std::make_shared<SlotSet>();
    u64 h = 0xcbf29ce484222325ull;
    const auto mix = [&](u64 w) { h = (h ^ w) * 0x100000001b3ull; };
    for (const SlotBinding& b : slots) {
        mix(u64{b.stage} | u64{b.kind} << 8 | u64{b.slot} << 16 | u64{static_cast<u8>(b.cb.kind)} << 24);
        mix(b.object.object), mix(b.object.id), mix(b.object.pointer_gen);
        mix(b.cb.offset | u64{b.cb.size} << 32), mix(b.cb.buffer.object), mix(b.cb.buffer.id), mix(b.cb.buffer.pointer_gen);
        mix(reinterpret_cast<u64>(b.cb.block.get()));
    }
    set->slots = std::move(slots);
    set->hash = h;
    return set;
}
bool PortHandlesOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_C8_PORT_HANDLES"); return e != nullptr && e[0] == '1'; }();
    return on;
}
// ------------------------------------------------------------------------------------------------ r3m3: the cross-frame resolved-draw cache
// (TLG_C8_PORT_REUSE=1, with TLG_C8_PORT_HANDLES=1; default off). A description's identity is taken from the description alone (no engine read): every
// object reference's pointer, id and pointer generation, the structural fields, the slot list. Constants are not part of it (each frame binds its own
// published blocks). A hit reuses the variant, the input elements, the flat layouts and the port copies; each distinct object is revalidated once per unit:
// its generation against the port's table, and for buffers and views their mutable words (V# address, rename sequence: the only engine reads left).
// Invalidation: a changed object, a recreated or reused allocation (another id / generation) is another identity (a miss); a failed revalidation drops the
// entry. Retirement: entries unused for 300 frames go when a shard is full; level loads and resizes retire everything (PortReuseRetireAll).
bool PortReuseOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_C8_PORT_REUSE"); return e != nullptr && e[0] == '1'; }();
    return on && PortHandlesOn();
}
struct CachedDraw {
    std::vector<u64> identity;
    const void* variant{};
    u64 key{};
    std::array<std::shared_ptr<const Core::NativeDraw::UserLayout>, 2> flat;
    bool has_elements{};
    std::vector<Core::NativeDraw::VertexElement> elements;
    std::vector<std::shared_ptr<const PortObject>> objects; ///< every object the record path reads for this draw (PortFind)
    std::vector<u8> kinds;                                  ///< their PortKind (buffers and views carry mutable words)
    mutable std::atomic<u64> last_frame{0};
};
struct ReuseShard {
    std::mutex m;
    std::unordered_map<u64, std::vector<std::shared_ptr<const CachedDraw>>> map;
    u64 entries{}, objects{};
};
std::array<ReuseShard, 16> g_reuse;
constexpr u64 ReuseShardCap = 4096; ///< entries per shard (16 shards)
std::atomic<u64> c_reuse_hits{0}, c_reuse_misses{0}, c_reuse_inserted{0}, c_reuse_full{0}, c_reuse_evicted{0}, c_reuse_invalid_mutable{0},
    c_reuse_invalid_gen{0}, c_reuse_retire_all{0}, c_reuse_mutable_reads{0};
std::array<std::atomic<u64>, 4> c_reuse_ticks{}; ///< identity, lookup, validate, insert (TSC ticks)
/// r3m3: the category of each identity word (miss attribution)
constexpr const char* ReuseCategory[] = {"structure", "shader", "target", "index", "args", "vertex_buffer", "texture_view", "sampler", "engine_cb", "slot_layout"};
thread_local std::vector<u8> t_reuse_cat;
std::array<std::atomic<u64>, 10> c_reuse_miss_by{};          ///< misses whose last same-shape identity differs first in this category
std::array<std::atomic<u64>, 10> c_reuse_miss_object_same{}; ///< of those: the same object pointer with another id / generation
std::atomic<u64> c_reuse_miss_new_shape{0};
std::atomic<u64> c_reuse_id_lean_checked{0}, c_reuse_id_lean_mismatch{0}, c_port_distinct_refs{0}, c_port_units_closed{0};
bool ReuseIdLean() { // rev 3.2 B (TLG_C8_REUSE_ID_LEAN=1): the identity without the miss-attribution categories (recomputed with them on a miss only)
    static const bool on = [] { const char* e = std::getenv("TLG_C8_REUSE_ID_LEAN"); return e != nullptr && e[0] == '1'; }();
    return on;
}
void ReuseIdentity(const DrawDesc& d, std::vector<u64>& w, bool cats = true) {
    w.clear();
    t_reuse_cat.clear();
    u8 cat = 0;
    const auto push = [&](u64 x) {
        w.push_back(x);
        if (cats) {
            t_reuse_cat.push_back(cat);
        }
    };
    const auto ref = [&](const ObjectRef& r) { push(r.object), push(r.id ^ (u64{r.pointer_gen} << 48)); };
    push(u64{d.kind} | u64{d.rtv_count} << 8 | u64{d.vertex_count} << 16 | u64{d.index.format} << 24 | u64{d.index.type} << 40 | u64{d.args_offset & 3} << 48);
    cat = 1;
    // (m3sh: identifying shaders by id alone did not reduce their misses: the same pointer comes back with another id, a recreated object; kept strict)
    ref(d.vs), ref(d.ps);
    push(d.fetch), push(d.input_layout), push(reinterpret_cast<u64>(d.fixed));
    cat = 2;
    for (u32 cb = 0; cb < 8; ++cb) {
        if (cb < d.rtv_count || cb == 7) {
            ref(d.rtv[cb]);
        }
    }
    ref(d.dsv);
    cat = 3;
    ref(d.index.view);
    cat = 4;
    ref(d.args);
    cat = 5;
    for (u32 i = 0; i < static_cast<u32>(d.vertex_count) && i < d.vertex.size(); ++i) {
        ref(d.vertex[i].buffer);
        push(u64{d.vertex[i].slot} << 56 | u64{d.vertex[i].stride} << 32 | d.vertex[i].offset);
    }
    for (const SlotBinding& b : SlotsOf(d)) {
        cat = 9;
        push(u64{b.stage} << 16 | u64{b.kind} << 8 | b.slot);
        if (b.kind == 1 || b.kind == 2) {
            cat = b.kind == 1 ? 6 : 7;
            ref(b.object);
        } else if (b.kind == 3) {
            push(static_cast<u64>(b.cb.kind));
            if (b.cb.kind == ConstRange::Kind::Engine) {
                cat = 8;
                ref(b.cb.buffer);
                push(u64{b.cb.offset} << 32 | b.cb.size);
            }
        }
    }
}
u64 ReuseHash(const std::vector<u64>& w) {
    u64 h = 0xcbf29ce484222325ull;
    for (const u64 x : w) {
        h = (h ^ x) * 0x100000001b3ull;
    }
    return h ^ (h >> 31);
}
void PortReuseRetireAll() {
    for (ReuseShard& sh : g_reuse) {
        std::scoped_lock lock{sh.m};
        sh.map.clear(), sh.entries = 0, sh.objects = 0;
    }
    c_reuse_retire_all.fetch_add(1, std::memory_order_relaxed);
}
nlohmann::json PortReuseReport() {
    u64 entries = 0, objects = 0;
    for (ReuseShard& sh : g_reuse) {
        std::scoped_lock lock{sh.m};
        entries += sh.entries, objects += sh.objects;
    }
    const auto v = [](const std::atomic<u64>& a) { return a.load(std::memory_order_relaxed); };
    return {{"on", PortReuseOn()}, {"hits", v(c_reuse_hits)}, {"misses", v(c_reuse_misses)}, {"inserted", v(c_reuse_inserted)}, {"entries", entries},
            {"object_refs_held", objects}, {"evicted", v(c_reuse_evicted)}, {"not_inserted_full", v(c_reuse_full)},
            {"invalidated_mutable_words", v(c_reuse_invalid_mutable)}, {"invalidated_generation", v(c_reuse_invalid_gen)},
            {"retire_all", v(c_reuse_retire_all)}, {"mutable_word_reads", v(c_reuse_mutable_reads)},
            {"miss_first_difference", [] {
                 nlohmann::json j = nlohmann::json::object();
                 for (size_t c = 0; c < c_reuse_miss_by.size(); ++c) {
                     if (c_reuse_miss_by[c].load() != 0) {
                         j[ReuseCategory[c]] = {{"misses", c_reuse_miss_by[c].load()}, {"same_pointer_other_id_or_generation", c_reuse_miss_object_same[c].load()}};
                     }
                 }
                 j["new_shape"] = c_reuse_miss_new_shape.load();
                 return j;
             }()},
            {"id_lean", {{"on", ReuseIdLean()}, {"checked_on_misses", v(c_reuse_id_lean_checked)}, {"word_mismatch_must_be_0", v(c_reuse_id_lean_mismatch)}}},
            {"distinct_refs_per_resolver_unit", v(c_port_units_closed) ? static_cast<double>(v(c_port_distinct_refs)) / static_cast<double>(v(c_port_units_closed)) : 0.0},
            {"sizeof_slot_binding", sizeof(SlotBinding)}, {"sizeof_draw_desc", sizeof(DrawDesc)},
            {"ms_identity", static_cast<double>(v(c_reuse_ticks[0])) * TscNsPerTick() / 1e6}, {"ms_lookup", static_cast<double>(v(c_reuse_ticks[1])) * TscNsPerTick() / 1e6},
            {"ms_validate", static_cast<double>(v(c_reuse_ticks[2])) * TscNsPerTick() / 1e6}, {"ms_insert", static_cast<double>(v(c_reuse_ticks[3])) * TscNsPerTick() / 1e6}};
}
PortResolver::PortResolver() : unit_(std::make_shared<PortUnit>()) {}
PortResolver::~PortResolver() { // r3g14: this unit's counters and this thread's sub-counters, once
    c_port_resolved.fetch_add(unit_->resolved, std::memory_order_relaxed);
    c_port_distinct_refs.fetch_add(unit_->ref_count, std::memory_order_relaxed); // rev 3.2 B: distinct references per resolver unit
    c_port_units_closed.fetch_add(1, std::memory_order_relaxed);
    c_port_variant_hits.fetch_add(unit_->variant_hits, std::memory_order_relaxed);
    if (t_rt_draws == 0) {
        return;
    }
    const double npt = TscNsPerTick();
    const auto ns = [&](RT k) { return static_cast<u64>(static_cast<double>(t_rt[static_cast<size_t>(k)]) * npt); };
    Core::C8::Bench::Add(BP::ResolveVariant, ns(RT::VariantKey) + ns(RT::VariantMiss));
    Core::C8::Bench::Add(BP::ResolveCopy, ns(RT::Fresh));
    Core::C8::Bench::Add(BP::ResolveRest, ns(RT::Flat) + ns(RT::Arena) + ns(RT::Elements));
    for (size_t i = 0; i < t_rt.size(); ++i) {
        c_rt_ticks[i].fetch_add(t_rt[i], std::memory_order_relaxed);
        t_rt[i] = 0;
    }
    c_rt_units.fetch_add(1, std::memory_order_relaxed);
    c_rt_draws.fetch_add(t_rt_draws, std::memory_order_relaxed);
    t_rt_draws = 0;
}
u32 PortResolver::Objects() const {
    return static_cast<u32>(unit_->index.size());
}
namespace {
// r3g11: the process-wide port object cache: a copy stays valid while the object's pointer generation holds (no create or delete at that pointer since);
// a buffer's rename words (+ 0x60 address, + 0x160 rename sequence) are compared at every use, so a renamed buffer is copied again
struct PortObjShard {
    std::mutex m;
    std::unordered_map<u64, std::shared_ptr<const PortObject>> map;
};
std::array<PortObjShard, 16> g_port_objs;
enum class PortKind : u8 { View, Buffer, Sampler, Fetch, Layout, Shader };
std::shared_ptr<const PortObject> PortObjectFor(u64 object, PortKind kind) {
    u64 size = kind == PortKind::View ? PortViewBytes : kind == PortKind::Buffer ? PortBufferBytes : kind == PortKind::Sampler ? PortSamplerBytes
             : kind == PortKind::Fetch ? PortFetchBytes : kind == PortKind::Shader ? 0x18 : PortLayoutMin;
    const u32 gen = Core::Vkb::ObjectPointerGen(object);
    // (the words that can change while the generation holds, compared at every use: a buffer's V# address and rename sequence; a view's V# words, which a
    // buffer view carries for its buffer)
    const bool buffer = kind == PortKind::Buffer, mutable_words = buffer || kind == PortKind::View;
    u64 rename = 0, address = 0;
    u64 t = Tsc();
    if (mutable_words) {
        const u64 a = buffer ? 0x60 : 0x74, r = buffer ? 0x160 : 0x7c;
        Core::C8::Reads::Note(object + a, Core::C8::Reads::Reader::GraphicsRaw);
        std::memcpy(&address, reinterpret_cast<const void*>(object + a), 8);
        std::memcpy(&rename, reinterpret_cast<const void*>(object + r), 8);
    }
    {
        const u64 t2 = Tsc();
        RtAdd(RT::Recheck, t2 - t);
        t = t2;
    }
    const auto valid = [&](const PortObject& o) { return o.gen == gen && o.words.size() >= size && (!mutable_words || (o.rename == rename && o.address == address)); };
    // r3g14: this thread's front cache (direct-mapped): no shard lock when the object was seen on this thread and still holds
    thread_local std::array<std::shared_ptr<const PortObject>, 8192> front;
    std::shared_ptr<const PortObject>& f = front[((object >> 4) * 0x9e3779b97f4a7c15ull) >> 51];
    if (f && f->object == object && valid(*f)) {
        RtAdd(RT::Shard, Tsc() - t);
        c_port_cache_hits.fetch_add(1, std::memory_order_relaxed);
        return f;
    }
    PortObjShard& shard = g_port_objs[(object >> 4) & 15];
    {
        std::scoped_lock lock{shard.m};
        if (const auto it = shard.map.find(object); it != shard.map.end()) {
            if (valid(*it->second)) {
                c_port_cache_hits.fetch_add(1, std::memory_order_relaxed);
                f = it->second;
                RtAdd(RT::Shard, Tsc() - t);
                return it->second;
            }
            c_port_cache_recopied.fetch_add(1, std::memory_order_relaxed);
        }
    }
    {
        const u64 t2 = Tsc();
        RtAdd(RT::Shard, t2 - t);
        t = t2;
    }
    if (kind == PortKind::Layout) { // (its elements: count at + 0x430, 0x20 bytes each from + 0x38)
        u32 count = 0;
        std::memcpy(&count, reinterpret_cast<const void*>(object + Core::NativeDraw::LayoutElementCount), 4);
        size = std::max<u64>(size, Core::NativeDraw::LayoutElements + u64{std::min(count, 64u)} * Core::NativeDraw::LayoutElementStride);
    }
    if (!IsHeapPointer(object + size - 1)) {
        return nullptr;
    }
    Core::C8::Reads::Note(object, Core::C8::Reads::Reader::GraphicsRaw); // (one copy: the publication's read)
    auto o = std::make_shared<PortObject>();
    o->object = object, o->gen = gen, o->rename = rename, o->address = address;
    o->words.resize(size);
    std::memcpy(o->words.data(), reinterpret_cast<const void*>(object), size);
    std::memcpy(&o->id, o->words.data() + 0x10, 8);
    c_port_objects.fetch_add(1, std::memory_order_relaxed);
    f = o;
    std::scoped_lock lock{shard.m};
    if (shard.map.size() > (1u << 16)) {
        shard.map.clear(); // (bounded: objects that died stay until here)
    }
    shard.map[object] = o;
    RtAdd(RT::Copy, Tsc() - t);
    return o;
}
} // namespace
bool PortResolver::Resolve(DrawDesc& desc, NativeWhy* why_out) {
    const ReadSite read_site{RS::Resolve};
    desc.port.reset();
    NativeWhy why = NativeWhy::Unsupported;
    const auto refuse = [&](NativeWhy w) {
        c_port_refused[std::min<size_t>(static_cast<size_t>(w), c_port_refused.size() - 1)].fetch_add(1, std::memory_order_relaxed);
        if (why_out != nullptr) {
            *why_out = w;
        }
        return false;
    };
    if (!PortHandlesOn()) {
        return refuse(NativeWhy::Unsupported);
    }
    PortUnit& unit = *unit_;
    u64 t0 = Tsc();
    ++t_rt_draws;
    // r3m3: the unit's flat reference table (object -> copy), also used by the cross-frame hit path below
    const auto unit_ref = [&unit](u64 object) -> std::pair<u64, const PortObject*>& {
        const size_t mask = unit.refs.size() - 1;
        for (size_t at = ((object >> 4) * 0x9e3779b97f4a7c15ull >> 40) & mask;; at = (at + 1) & mask) {
            if (unit.refs[at].first == object || unit.refs[at].first == 0) {
                return unit.refs[at];
            }
        }
    };
    const auto unit_insert = [&](const std::shared_ptr<const PortObject>& o) {
        auto& slot = unit_ref(o->object);
        if (slot.first == o->object) {
            return;
        }
        slot = {o->object, o.get()}; // (no `index` entry: the reused entry, kept by the unit, holds the copy)
        if (++unit.ref_count * 2 > unit.refs.size()) {
            std::vector<std::pair<u64, const PortObject*>> old(unit.refs.size() * 2);
            old.swap(unit.refs);
            for (const auto& [k, p] : old) {
                if (k != 0) {
                    unit_ref(k) = {k, p};
                }
            }
        }
    };
    thread_local std::vector<u64> rid;
    thread_local std::vector<std::pair<u64, u8>> touched; ///< (the miss path: every object this draw's record path reads, for the cache entry)
    touched.clear();
    u64 rhash = 0;
    if (PortReuseOn()) {
        u64 ta = Tsc();
        ReuseIdentity(desc, rid, !ReuseIdLean());
        rhash = ReuseHash(rid);
        c_reuse_ticks[0].fetch_add(Tsc() - ta, std::memory_order_relaxed);
        ta = Tsc();
        std::shared_ptr<const CachedDraw> hit;
        {
            ReuseShard& sh = g_reuse[rhash & 15];
            std::scoped_lock lock{sh.m};
            if (const auto it = sh.map.find(rhash); it != sh.map.end()) {
                for (const auto& e : it->second) {
                    if (e->identity == rid) {
                        hit = e;
                        break;
                    }
                }
            }
        }
        c_reuse_ticks[1].fetch_add(Tsc() - ta, std::memory_order_relaxed);
        ta = Tsc();
        bool valid = hit != nullptr;
        if (valid) { // revalidate each distinct object once per unit: the port's generation table; a buffer's / view's mutable words (engine reads)
            for (size_t i = 0; i < hit->objects.size() && valid; ++i) {
                const PortObject& o = *hit->objects[i];
                if (unit_ref(o.object).first == o.object) {
                    continue; // (this unit validated it already)
                }
                if (Core::Vkb::ObjectPointerGen(o.object) != o.gen) {
                    valid = false;
                    c_reuse_invalid_gen.fetch_add(1, std::memory_order_relaxed);
                    break;
                }
                const PortKind k = static_cast<PortKind>(hit->kinds[i]);
                if (k == PortKind::Buffer || k == PortKind::View) {
                    const u64 a = k == PortKind::Buffer ? 0x60 : 0x74, r = k == PortKind::Buffer ? 0x160 : 0x7c;
                    u64 address = 0, rename = 0;
                    Core::C8::Reads::Note(o.object + a, Core::C8::Reads::Reader::GraphicsRaw);
                    std::memcpy(&address, reinterpret_cast<const void*>(o.object + a), 8);
                    std::memcpy(&rename, reinterpret_cast<const void*>(o.object + r), 8);
                    c_reuse_mutable_reads.fetch_add(1, std::memory_order_relaxed);
                    if (address != o.address || rename != o.rename) {
                        valid = false;
                        c_reuse_invalid_mutable.fetch_add(1, std::memory_order_relaxed);
                        break;
                    }
                }
                unit_insert(hit->objects[i]);
            }
            if (!valid) {
                unit.keep.push_back(hit); // (objects it validated before the failure are in the unit's table: their copies stay alive with it)
                ReuseShard& sh = g_reuse[rhash & 15];
                std::scoped_lock lock{sh.m};
                if (const auto it = sh.map.find(rhash); it != sh.map.end()) {
                    auto& v = it->second;
                    for (size_t j = 0; j < v.size(); ++j) {
                        if (v[j] == hit) {
                            sh.objects -= v[j]->objects.size(), --sh.entries;
                            v.erase(v.begin() + static_cast<std::ptrdiff_t>(j));
                            break;
                        }
                    }
                }
            }
        }
        c_reuse_ticks[2].fetch_add(Tsc() - ta, std::memory_order_relaxed);
        if (valid) {
            hit->last_frame.store(Core::DebugServer::PresentCount(), std::memory_order_relaxed);
            PortDraw& pdr = unit.draws.emplace_back();
            pdr.unit = &unit, pdr.variant = hit->variant, pdr.key = hit->key, pdr.flat = hit->flat;
            pdr.elements = hit->has_elements ? &hit->elements : nullptr;
            unit.keep.push_back(hit);
            desc.port = std::shared_ptr<const PortDraw>(unit_, &pdr);
            ++unit.resolved;
            c_reuse_hits.fetch_add(1, std::memory_order_relaxed);
            RtAdd(RT::Fresh, Tsc() - t0);
            return true;
        }
        c_reuse_misses.fetch_add(1, std::memory_order_relaxed);
        if (ReuseIdLean()) { // (the categories for the attribution below; the words must be the same)
            thread_local std::vector<u64> rid_cats;
            ReuseIdentity(desc, rid_cats, true);
            c_reuse_id_lean_checked.fetch_add(1, std::memory_order_relaxed);
            if (rid_cats != rid) {
                c_reuse_id_lean_mismatch.fetch_add(1, std::memory_order_relaxed);
            }
        }
        { // miss attribution: the last identity of the same shape (word count and categories) and the category of the first word that differs
            u64 shape = 0xcbf29ce484222325ull ^ rid.size();
            for (const u8 c : t_reuse_cat) {
                shape = (shape ^ c) * 0x100000001b3ull;
            }
            shape ^= rid.empty() ? 0 : rid[0]; // (with the structural word)
            static std::mutex sm;
            static std::unordered_map<u64, std::vector<u64>> last;
            std::scoped_lock lock{sm};
            auto [it, made] = last.try_emplace(shape);
            if (made || it->second.size() != rid.size()) {
                c_reuse_miss_new_shape.fetch_add(1, std::memory_order_relaxed);
            } else {
                for (size_t i = 0; i < rid.size(); ++i) {
                    if (it->second[i] != rid[i]) {
                        const u8 c = t_reuse_cat[i];
                        c_reuse_miss_by[c].fetch_add(1, std::memory_order_relaxed);
                        if (i > 0 && t_reuse_cat[i - 1] == c && it->second[i - 1] == rid[i - 1]) { // (the pointer equal, its id / generation word not)
                            c_reuse_miss_object_same[c].fetch_add(1, std::memory_order_relaxed);
                        }
                        break;
                    }
                }
            }
            it->second = rid;
            if (last.size() > 65536) {
                last.clear();
            }
        }
    }
    // the checks and the variant: CheckDescNative with the unit's memo (each distinct object validated once), then the per-thread variant cache keyed by
    // the description's words (shaders, fetch, layout, fixed state, targets, shader resource classes): the graphics mutex only on a miss
    // r3g12: the variant per unit by the description's words (no read); on a miss the checks and NativeLookup with the unit memo, freshness left to the
    // copies below (by id; a sampler's generation-only change is the hashed generation table's churn: its id is the object's identity)
    thread_local std::vector<u64> vw;
    vw.clear();
    const auto vref = [&](const ObjectRef& r) { vw.push_back(r.object), vw.push_back(r.id); };
    vw.push_back(u64{desc.kind} | u64{desc.rtv_count} << 8 | u64{desc.vertex_count} << 16 | u64{desc.index.format} << 24 | u64{desc.index.type} << 40 |
                 u64{desc.args_offset & 3} << 48 | u64{desc.index.view.object != 0} << 56 | u64{desc.args.object != 0} << 57);
    // r3g13: what the pipeline depends on: the shaders, fetch, layout, fixed state, the targets, and each shader resource slot's object CLASS (its format,
    // kind, resource kind: ObjectClassMemo, once per object per unit), not the object: draws binding other objects of the same classes share the variant
    vref(desc.vs), vref(desc.ps);
    vw.push_back(desc.fetch), vw.push_back(desc.input_layout), vw.push_back(reinterpret_cast<u64>(desc.fixed));
    for (u32 cb = 0; cb < 8; ++cb) {
        if (cb < desc.rtv_count || cb == 7) {
            vref(desc.rtv[cb]);
        }
    }
    vref(desc.dsv);
    for (const SlotBinding& b : SlotsOf(desc)) {
        if (b.kind == 1) {
            auto [it, made] = unit.classes.try_emplace(b.object.object, 0);
            if (made) {
                it->second = ObjectClassMemo(b.object.object);
            }
            vw.push_back(u64{b.stage} << 16 | b.slot), vw.push_back(it->second);
        }
    }
    u64 vh = 0xcbf29ce484222325ull;
    for (const u64 x : vw) {
        vh = (vh ^ x) * 0x100000001b3ull;
    }
    u64 tm = 0; ///< (the miss path's ticks, apart)
    const PortUnit::VariantEntry* ve = nullptr;
    if (const auto it = unit.variants.find(vh); it != unit.variants.end()) {
        for (const auto& e : it->second) {
            if (e.words == vw) {
                ve = &e;
                break;
            }
        }
    }
    if (ve == nullptr) {
        tm = Tsc();
        c_port_variant_misses.fetch_add(1, std::memory_order_relaxed);
        if (!unit.memo) {
            auto m = std::make_shared<UnitMemo>();
            m->epoch = 1;
            unit.memo = m;
        }
        struct Swap {
            UnitMemo* prev;
            bool prev_fresh;
            explicit Swap(UnitMemo* m) : prev(t_unit_memo), prev_fresh(t_fresh_by_copy) {
                t_unit_memo = m, t_fresh_by_copy = true;
            }
            ~Swap() {
                t_unit_memo = prev, t_fresh_by_copy = prev_fresh;
            }
        } swap{static_cast<UnitMemo*>(unit.memo.get())};
        PortUnit::VariantEntry e;
        e.words = vw;
        if (const NativeSlot* slot = NativeLookup(desc, why); slot == nullptr) {
            e.refused = why;
        } else if (slot->plain->record) {
            e.refused = NativeWhy::RecordStage;
        } else {
            e.variant = slot->plain, e.key = slot->key;
        }
        auto& bucket = unit.variants[vh];
        bucket.push_back(std::move(e));
        ve = &bucket.back();
        tm = Tsc() - tm;
        RtAdd(RT::VariantMiss, tm);
    } else {
        ++unit.variant_hits;
    }
    u64 t1 = Tsc();
    RtAdd(RT::VariantKey, t1 - t0 - tm);
    if (ve->refused != NativeWhy::Count) {
        return refuse(ve->refused);
    }
    Variant* const v = const_cast<Variant*>(static_cast<const Variant*>(ve->variant));
    const u64 key = ve->key;
    // r3g9: a flat stage's user data layout is built here, once, from the description (as BindStage would build it at every bind)
    std::array<std::shared_ptr<const Core::NativeDraw::UserLayout>, 2> flat{};
    for (const Stage* st : {&v->vs, &v->ps}) {
        if ((st == &v->ps && !v->has_ps) || !FlatStage(*st)) {
            continue;
        }
        NativeWhy fw = NativeWhy::FlatInput;
        if (!FlatDescribable(desc, *st, fw)) {
            return refuse(fw);
        }
        auto layout = std::make_shared<Core::NativeDraw::UserLayout>();
        if (!BuildFlatFromDesc(desc, *st, *layout)) {
            return refuse(NativeWhy::FlatInput);
        }
        flat[st->index & 1] = std::move(layout);
        c_port_flat_resolved.fetch_add(1, std::memory_order_relaxed);
    }
    u64 t2 = Tsc();
    RtAdd(RT::Flat, t2 - t1);
    bool ok = true;
    NativeWhy stale = NativeWhy::Count;
    const auto find_ref = [&](u64 object) -> std::pair<u64, const PortObject*>& {
        const size_t mask = unit.refs.size() - 1;
        for (size_t at = ((object >> 4) * 0x9e3779b97f4a7c15ull >> 40) & mask;; at = (at + 1) & mask) {
            if (unit.refs[at].first == object || unit.refs[at].first == 0) {
                return unit.refs[at];
            }
        }
    };
    const auto copy = [&](u64 object, PortKind kind) -> const PortObject* {
        object = GuardedObject(object);
        if (object == 0) {
            return nullptr;
        }
        const u64 tp = Tsc();
        auto& slot = find_ref(object);
        RtAdd(RT::Probe, Tsc() - tp);
        if (slot.first == object && (kind != PortKind::Layout || slot.second->words.size() >= PortLayoutMin)) {
            touched.emplace_back(object, static_cast<u8>(kind));
            return slot.second; // (this unit resolved it already: no lookup, no read)
        }
        std::shared_ptr<const PortObject> o = PortObjectFor(object, kind);
        if (!o) {
            ok = false;
            return nullptr;
        }
        const PortObject* raw = o.get();
        touched.emplace_back(object, static_cast<u8>(kind));
        const bool fresh_slot = slot.first == 0;
        slot = {object, raw};
        unit.index[object] = std::move(o);
        if (fresh_slot && ++unit.ref_count * 2 > unit.refs.size()) { // (grow: rehash)
            std::vector<std::pair<u64, const PortObject*>> old(unit.refs.size() * 2);
            old.swap(unit.refs);
            for (const auto& [k, p] : old) {
                if (k != 0) {
                    find_ref(k) = {k, p};
                }
            }
        }
        return raw;
    };
    // the reference's freshness against its copy: the producer's id (ids are never reused); the pointer generation too, but for a sampler (the port's
    // samplers live by id; a generation-only change there is the hashed table's churn, counted)
    const auto checked = [&](const ObjectRef& r, PortKind kind) -> const PortObject* {
        const PortObject* o = copy(r.object, kind);
        if (o != nullptr && stale == NativeWhy::Count) {
            if (r.id != 0 && o->id != r.id) {
                stale = NativeWhy::ObjectStale;
            } else if (o->gen != r.pointer_gen) {
                if (kind == PortKind::Sampler && r.id != 0) {
                    c_port_sampler_gen_only.fetch_add(1, std::memory_order_relaxed);
                } else {
                    stale = NativeWhy::ObjectStale;
                }
            }
        }
        return o;
    };
    const auto view = [&](const ObjectRef& r) { // a view: its resource or buffer (+ 0x30) too
        if (const PortObject* o = checked(r, PortKind::View); o != nullptr) {
            u64 behind = 0;
            std::memcpy(&behind, o->words.data() + 0x30, 8);
            if (GuardedObject(behind) != 0) {
                copy(behind, PortKind::Buffer);
            }
        }
    };
    for (u32 cb = 0; cb < 8; ++cb) {
        if (cb < desc.rtv_count || cb == 7) {
            view(desc.rtv[cb]);
        }
    }
    view(desc.dsv);
    checked(desc.vs, PortKind::Shader), checked(desc.ps, PortKind::Shader);
    copy(desc.fetch, PortKind::Fetch), copy(desc.input_layout, PortKind::Layout); // (the canonical record's flat identity words)
    checked(desc.index.view, PortKind::Buffer);
    checked(desc.args, PortKind::Buffer);
    for (u32 i = 0; i < static_cast<u32>(desc.vertex_count) && i < desc.vertex.size(); ++i) {
        checked(desc.vertex[i].buffer, PortKind::Buffer);
    }
    for (const SlotBinding& b : SlotsOf(desc)) {
        if (b.kind == 1) {
            view(b.object);
        } else if (b.kind == 2) {
            checked(b.object, PortKind::Sampler);
        } else if (b.kind == 3 && b.cb.kind == ConstRange::Kind::Engine) {
            checked(b.cb.buffer, PortKind::Buffer);
        }
    }
    u64 t3 = Tsc();
    RtAdd(RT::Fresh, t3 - t2); // (the reference walk and freshness compares; the probe / process cache / recheck / copy ticks inside it are also counted apart)
    if (!ok) {
        return refuse(NativeWhy::Unsupported);
    }
    if (stale != NativeWhy::Count) {
        return refuse(stale);
    }
    PortDraw& pdr = unit.draws.emplace_back(); // r3g14: the unit's arena (desc.port aliases the unit's shared_ptr: one atomic increment, no allocation)
    PortDraw* const pd = &pdr;
    pd->unit = &unit, pd->variant = v, pd->key = key, pd->flat = std::move(flat);
    u64 t4 = Tsc();
    RtAdd(RT::Arena, t4 - t3);
    if (!v->attributes.empty()) { // the input elements, as DecodeFromDesc decodes them: once per (variant, layout, vertex table) in the unit
        thread_local std::vector<u64> ek;
        ek.assign({reinterpret_cast<u64>(v), desc.input_layout, desc.vertex_count});
        for (u32 i = 0; i < static_cast<u32>(desc.vertex_count); ++i) {
            ek.push_back(desc.vertex[i].buffer.object), ek.push_back(u64{desc.vertex[i].slot} << 48 | u64{desc.vertex[i].stride} << 32 | desc.vertex[i].offset);
        }
        if (const auto it = unit.elements.find(ek); it != unit.elements.end()) {
            pd->elements = &it->second;
            c_port_elements_hits.fetch_add(1, std::memory_order_relaxed);
        } else {
            std::vector<Core::NativeDraw::VertexElement> elements;
            std::array<Core::NativeDraw::VertexSlot, 2> table{};
            for (u32 i = 0; i < static_cast<u32>(desc.vertex_count); ++i) {
                table[i] = {.slot = desc.vertex[i].slot, .buffer = GuardedObject(desc.vertex[i].buffer.object), .offset = desc.vertex[i].offset, .stride = desc.vertex[i].stride};
            }
            const u64 layout = GuardedObject(desc.input_layout);
            for (u32 i = 0; i < v->attributes.size(); ++i) {
                Core::NativeDraw::VertexElement e{};
                if (!(v->attributes[i].cls == Source::Class::Slot && layout != 0 && Nd::VertexElementFrom(layout, v->attributes[i].slot, table.data(), desc.vertex_count, e))) {
                    unit.draws.pop_back();
                    return refuse(NativeWhy::SlotMissing);
                }
                elements.push_back(e);
            }
            pd->elements = &unit.elements.emplace(ek, std::move(elements)).first->second;
        }
    }
    desc.port = std::shared_ptr<const PortDraw>(unit_, pd);
    ++unit.resolved;
    const u64 t_ins = Tsc();
    struct InsTimer {
        u64 t;
        ~InsTimer() { c_reuse_ticks[3].fetch_add(Tsc() - t, std::memory_order_relaxed); }
    } ins_timer{t_ins};
    if (rhash != 0) { // r3m3: the entry for later frames (an object resolved under another kind keeps the first kind it was copied as)
        auto e = std::make_shared<CachedDraw>();
        e->identity = rid, e->variant = v, e->key = key, e->flat = pd->flat;
        if (pd->elements != nullptr) {
            e->has_elements = true, e->elements = *pd->elements;
        }
        thread_local std::vector<u64> seen;
        seen.clear();
        for (const auto& [object, kind] : touched) {
            if (std::find(seen.begin(), seen.end(), object) != seen.end()) {
                continue;
            }
            seen.push_back(object);
            if (const auto it = unit.index.find(object); it != unit.index.end()) {
                e->objects.push_back(it->second), e->kinds.push_back(kind);
            }
        }
        e->last_frame.store(Core::DebugServer::PresentCount(), std::memory_order_relaxed);
        ReuseShard& sh = g_reuse[rhash & 15];
        std::scoped_lock lock{sh.m};
        if (sh.entries >= ReuseShardCap) { // retirement: entries not used for 300 frames
            const u64 now = Core::DebugServer::PresentCount();
            for (auto it = sh.map.begin(); it != sh.map.end();) {
                auto& vec = it->second;
                for (size_t j = 0; j < vec.size();) {
                    if (vec[j]->last_frame.load(std::memory_order_relaxed) + 300 < now) {
                        sh.objects -= vec[j]->objects.size(), --sh.entries;
                        vec.erase(vec.begin() + static_cast<std::ptrdiff_t>(j));
                        c_reuse_evicted.fetch_add(1, std::memory_order_relaxed);
                    } else {
                        ++j;
                    }
                }
                it = vec.empty() ? sh.map.erase(it) : std::next(it);
            }
        }
        if (sh.entries < ReuseShardCap) {
            sh.objects += e->objects.size(), ++sh.entries;
            sh.map[rhash].push_back(std::move(e));
            c_reuse_inserted.fetch_add(1, std::memory_order_relaxed);
        } else {
            c_reuse_full.fetch_add(1, std::memory_order_relaxed);
        }
    }
    const u64 t5 = Tsc();
    RtAdd(RT::Elements, t5 - t4);
    RtAdd(RT::Overhead, 2 * (Tsc() - t5)); // (about one rdtsc pair per counter: the timers' own cost, estimated)
    return true;
}
u64 ConstBlockHash(std::span<const u8> bytes) { // (OwnedSlice's hash: changing it changes nothing bound, only which blocks dedupe)
    const u32 size = static_cast<u32>(bytes.size());
    u64 h = 0xcbf29ce484222325ull ^ size;
    u32 i = 0;
    for (; i + 8 <= size; i += 8) {
        u64 w;
        std::memcpy(&w, bytes.data() + i, 8);
        h = (h ^ w) * 0x100000001b3ull;
    }
    for (; i < size; ++i) {
        h = (h ^ bytes[i]) * 0x100000001b3ull;
    }
    h ^= h >> 29;
    return h;
}
std::shared_ptr<const ConstBlock> MakeConstBlock(std::vector<u8> bytes) {
    auto b = std::make_shared<ConstBlock>();
    b->bytes = std::move(bytes);
    const u64 h = ConstBlockHash(b->bytes);
    b->hash = h != 0 ? h : 1; // (0 means "not known"; a hash only picks the slot, the dedupe compares the bytes)
    return b;
}
UnitValidation::UnitValidation() {
    ++t_in_unit; // (r3g7: the stage timers, with or without the memo)
    if (!UnitMemoOn()) {
        return;
    }
    if (!t_unit_memo_store) {
        t_unit_memo_store = std::make_unique<UnitMemo>();
    }
    UnitMemo& m = *t_unit_memo_store;
    if (m.depth++ == 0) {
        ++m.epoch; // (every entry of an earlier window is forgotten)
        t_unit_memo = &m;
        c_memo_units.fetch_add(1, std::memory_order_relaxed);
    }
}
UnitValidation::~UnitValidation() {
    --t_in_unit;
    if (!UnitMemoOn() || !t_unit_memo_store) {
        return;
    }
    if (--t_unit_memo_store->depth == 0) {
        t_unit_memo = nullptr;
    }
}
bool NativeLeanOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_C8_NATIVE_LEAN"); return e != nullptr && e[0] == '1'; }();
    return on;
}
bool NativeLeanRtOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_C8_NATIVE_LEAN_RT"); return e != nullptr && e[0] == '1'; }();
    return on;
}
namespace {
/// W2: DrawNative's scope (its graphics mutex acquisitions count as draw locks)
struct NativeDrawScope {
    NativeDrawScope() { t_native_in_draw = true; }
    ~NativeDrawScope() { t_native_in_draw = false; }
};
} // namespace

namespace {
/// C8 rev. 3: this draw's native key (DrawResult::job_key): a per-thread serial under a thread slot (no shared write per draw)
u64 NativeKeyImpl() {
    static std::atomic<u64> slots{0};
    thread_local const u64 slot = (slots.fetch_add(1, std::memory_order_relaxed) + 1) & 0xffff;
    thread_local u64 serial = 0;
    return (slot << 48) | (++serial & 0xffffffffffffull);
}
/// C8 rev. 3 test hook (SetInjectDrop / TLG_C8_INJECT_DROP=<thread name part>[:<every>]): per thread, every Nth native draw is dropped after its checks
std::atomic<u64> c_native_injected{0};
thread_local u32 t_inject_every = 0, t_inject_count = 0;
thread_local s8 t_inject_env = -1; ///< -1: TLG_C8_INJECT_DROP not looked at on this thread yet
bool InjectDropNow() {
    if (t_inject_env < 0) [[unlikely]] {
        t_inject_env = 0;
        if (const char* e = std::getenv("TLG_C8_INJECT_DROP"); e != nullptr && e[0] != '\0') {
            const std::string spec{e};
            size_t colon = spec.rfind(':'); // (thread names contain ':': the count is the part after the last ':' when it is a number)
            if (colon != std::string::npos && (colon + 1 >= spec.size() || spec.find_first_not_of("0123456789", colon + 1) != std::string::npos)) {
                colon = std::string::npos;
            }
            const std::string name = spec.substr(0, colon);
            const u32 every = colon == std::string::npos ? 1u : static_cast<u32>(std::max(1l, std::strtol(spec.c_str() + colon + 1, nullptr, 10)));
            if (!name.empty() && Common::GetCurrentThreadName().find(name) != std::string::npos && t_inject_every == 0) {
                t_inject_every = every;
                t_inject_env = 1;
                LOG_WARNING(Render_Vulkan, "vkb native: TLG_C8_INJECT_DROP armed on thread '{}' (every {} draws)", Common::GetCurrentThreadName(), every);
            }
        }
    }
    if (t_inject_every == 0) [[likely]] {
        return false;
    }
    if (++t_inject_count < t_inject_every) {
        return false;
    }
    t_inject_count = 0;
    return true;
}
} // namespace

u64 NextNativeKey() {
    return NativeKeyImpl();
}
bool ConsumeInjectDrop() {
    return InjectDropNow();
}
void SetInjectDrop(u32 every) {
    t_inject_env = 0; // (the programmatic setting wins over the environment on this thread)
    t_inject_every = every, t_inject_count = 0;
}
u64 NativeInjectedDrops() {
    return c_native_injected.load(std::memory_order_relaxed);
}
const char* DropName(u8 code) {
    return code < static_cast<u8>(SubmitWhy::Count) ? SubmitWhyNames[code] : "?";
}

DrawResult DrawNativeExImpl(const DrawDesc& desc, const Site& site) {
    const ReadSite read_site{RS::DrawEx}; // r3g5 H1
    t_last_drop = SubmitWhy::None;
    DrawResult r{};
    // the outcome of an issued draw from this thread's own drop record (set only at the drop, on this thread: no shared counter is compared)
    const auto issued = [&r] {
        r.job_key = NextNativeKey();
        if (t_last_drop == SubmitWhy::None) {
            r.outcome = DrawOutcome::Recorded;
        } else {
            r.outcome = DrawOutcome::Dropped;
            r.drop_code = static_cast<u8>(t_last_drop);
            r.drop = LastNativeDrop();
            r.injected = t_last_drop == SubmitWhy::Injected;
        }
        return r;
    };
    if (InjectDropNow()) [[unlikely]] { // the test hook: the checks run as for a real draw; then a drop with nothing resolved or enqueued
        NativeWhy w = NativeWhy::Unsupported;
        if (!CanDrawNative(desc, &w)) {
            c_native_refused[std::min<size_t>(static_cast<size_t>(w), c_native_refused.size() - 1)].fetch_add(1, std::memory_order_relaxed);
            r.why = w;
            return r;
        }
        t_submit_why = SubmitWhy::Injected;
        c_native_submit_failed.fetch_add(1, std::memory_order_relaxed);
        c_native_injected.fetch_add(1, std::memory_order_relaxed);
        NoteSubmitFailed(desc, 0, site);
        t_last_drop = SubmitWhy::Injected;
        return issued();
    }
    const Core::Vkb::QueueScope queue_scope{Core::Vkb::GraphicsQueue}; // issue 74: the device context's queue, as TakeDraw sets it
    const u64 base = Core::NativeDraw::ImageBase();
    Core::Vkb::WorkCensus::Note("draw_native", base != 0 && site.ghidra != 0 ? base + site.ghidra - 0x1000000 : 0); // (its own name: "draw_inline" stays 0 for a migrated draw)
    const NativeDrawScope draw_scope;
    const PortDraw* const port = PortHandlesOn() ? desc.port.get() : nullptr; // r3g8: the publication's handles (the plain path; no engine-object read)
    if (port == nullptr && (NativeLeanOn() || (site.particle_rows && desc.kind==1)) && DrawNativeLean(desc, site)) { // C8d (P-A5)
        return issued();
    }
    if (port == nullptr && NativeLeanRtOn() && DrawNativeRt(desc, site)) { // W2
        return issued();
    }
    const PortScope port_scope{port};
    std::unique_lock lock{mutex, std::defer_lock}; // as the captured path: Submit may touch variant-shared stage state
    // r3m4 (TLG_C8_PORT_LOCKFREE=1, default off; from r3g15's draft): a port draw's variant was found at publication (no variant map access here), and a
    // variant without a flat stage has no variant-shared state for Submit to write (the W2 path's rule, DrawNativeLean): such a draw takes no graphics mutex
    const bool need_lock = !PortLockFreeOn() || port == nullptr || port->variant == nullptr || VariantWritesShared(*static_cast<const Variant*>(port->variant));
    if (need_lock) {
        const UnitTimer timer{BP::DrawLock}; // r3g7
        lock.lock();
        NoteNativeLock();
    } else {
        c_port_lock_free.fetch_add(1, std::memory_order_relaxed);
    }
    const ForgetNative forget{t_decoded}; // (on every exit: no span into desc.constants outlives this call)
    Variant* v = nullptr;
    u64 key = 0;
    NativeWhy why = NativeWhy::Unsupported;
    bool can = false, decoded = false;
    {
        const UnitTimer timer{BP::DrawLookup};
        if (port != nullptr) { // r3g8: resolved at publication (CanDrawNativeLocked accepted it then; variants are never destroyed)
            v = const_cast<Variant*>(static_cast<const Variant*>(port->variant)), key = port->key;
            can = v != nullptr && v->ok && !v->record;
            if (!can) {
                why = NativeWhy::VariantMissing;
                c_port_variant_gone.fetch_add(1, std::memory_order_relaxed);
            }
            c_port_draws.fetch_add(1, std::memory_order_relaxed);
        } else {
            can = CanDrawNativeLocked(desc, v, key, why);
        }
    }
    if (can) {
        const UnitTimer timer{BP::DrawDecode};
        decoded = DecodeFromDesc(desc, *v, t_decoded, why);
    }
    if (!can || !decoded) {
        c_native_refused[std::min<size_t>(static_cast<size_t>(why), c_native_refused.size() - 1)].fetch_add(1, std::memory_order_relaxed);
        r.why = why;
        return r; // nothing was resolved, allocated or enqueued
    }
    c_native_engine_constants.fetch_add(t_decoded.engine_cbs, std::memory_order_relaxed);
    t_submit_why = SubmitWhy::None;
    bool submitted = false;
    {
        const UnitTimer timer{BP::DrawSubmit};
        submitted = Submit(t_decoded, *v, *desc.fixed);
    }
    if (!submitted) {
        // a target or resource was not found: dropped as a captured draw would be (ring slices may be pinned already); the caller must not issue it again
        c_native_submit_failed.fetch_add(1, std::memory_order_relaxed);
        NoteSubmitFailed(desc, key, site);
        t_last_drop = t_submit_why;
        return issued();
    }
    c_native_draws.fetch_add(1, std::memory_order_relaxed);
    NotePath(NativePath::Plain);
    return issued();
}
bool DrawNative(const DrawDesc& desc, Site site) {
    return DrawNativeEx(desc, site).Issued();
}

bool CanDrawNative(const DrawDesc& desc, NativeWhy* why) {
    const ReadSite read_site{RS::CanDraw}; // r3g5 H1
    if (const PortDraw* port = PortHandlesOn() ? desc.port.get() : nullptr; port != nullptr) { // r3g8: the publication's handles
        std::unique_lock lock{mutex, std::defer_lock};
        if (!PortLockFreeOn() || port->variant == nullptr || VariantWritesShared(*static_cast<const Variant*>(port->variant))) {
            lock.lock();
            NoteNativeLock();
        } else {
            c_port_probe_lock_free.fetch_add(1, std::memory_order_relaxed);
        }
        const PortScope port_scope{port};
        const ForgetNative forget{t_probe};
        const Variant* v = static_cast<const Variant*>(port->variant);
        NativeWhy w = NativeWhy::VariantMissing;
        const bool ok = v != nullptr && v->ok && !v->record && DecodeFromDesc(desc, *v, t_probe, w);
        if (!ok && why != nullptr) {
            *why = w;
        }
        return ok;
    }
    if (NativeLeanOn() || NativeLeanRtOn()) { // C8d (P-A5): the variant from the per-thread cache (the graphics mutex only on a miss); the same answer
        NativeWhy w = NativeWhy::Unsupported;
        const ForgetNative forget{t_probe};
        const NativeSlot* s = NativeLookup(desc, w);
        const bool ok = s != nullptr && DecodeFromDesc(desc, *s->plain, t_probe, w);
        if (!ok && why != nullptr) {
            *why = w;
        }
        return ok;
    }
    std::scoped_lock lock{mutex};
    NoteNativeLock();
    Variant* v = nullptr;
    u64 key = 0;
    NativeWhy w = NativeWhy::Unsupported;
    const ForgetNative forget{t_probe}; // (no pointer into the caller's description is kept)
    const bool ok = CanDrawNativeLocked(desc, v, key, w) && DecodeFromDesc(desc, *v, t_probe, w);
    if (!ok && why != nullptr) {
        *why = w;
    }
    return ok;
}
int HandOverDraw(const DrawDesc& desc) {
    std::scoped_lock lock{mutex};
    NativeWhy why{};
    if (!CheckDescNative(desc, why)) {
        return -1;
    }
    const auto it = variants.find(VariantKeyFrom(desc));
    if (it == variants.end() || !it->second || !it->second->ok) {
        return -1;
    }
    const Variant& v = *it->second;
    const u64 ps_hash = v.has_ps && v.ps.info ? v.ps.info->pgm_hash : 0ull;
    const bool handover = v.hdr_out || ps_hash == Core::Vkb::Aa::MotionPassPs || ps_hash == Core::Vkb::Aa::UpscalePs ||
                          (v.vs.info && v.vs.info->pgm_hash == Core::Vkb::Aa::SmaaVs && Core::Vkb::Aa::WouldClearGameSmaa()); // (CanDrawNativeLocked's C8l list; a game SMAA draw the job draws rather than clears is a plain draw)
    return handover ? 1 : 0;
}

NativeDrop LastNativeDrop() {
    return t_last_drop == SubmitWhy::None ? NativeDrop::None
           : t_last_drop == SubmitWhy::BindImage || t_last_drop == SubmitWhy::BindImageLate ? NativeDrop::Image
                                                                                            : NativeDrop::Other;
}
const char* LastNativeDropName() {
    return t_last_drop == SubmitWhy::None ? "none" : SubmitWhyNames[static_cast<size_t>(t_last_drop)];
}
u64 NativeStageableBindings() {
    return c_native_stageable.load(std::memory_order_relaxed);
}
u64 NativeSubmitFailed() {
    return c_native_submit_failed.load(std::memory_order_relaxed);
}
bool WritesDepthStencil(const VkbVulkan::FixedState& fixed) {
    return fixed.depth_write || fixed.depth_clear || fixed.stencil_clear ||
           (fixed.stencil_test && (fixed.stencil_write_mask[0] | fixed.stencil_write_mask[1]) != 0);
}
bool DescribeNative(const DrawDesc& desc, Core::C8::DrawRecord& out) {
    u32 unused{};
    return DescribeWithColour(desc,out,unused);
}
bool DescribeWithColour(const DrawDesc& desc, Core::C8::DrawRecord& out, u32& format) {
    const ReadSite read_site{RS::Describe}; // r3g5 H1
    std::scoped_lock lock{mutex};
    NoteNativeLock();
    Variant* v = nullptr;
    u64 key = 0;
    NativeWhy why = NativeWhy::Unsupported;
    const ForgetNative forget{t_probe}; // (the spans point into the caller's description: cleared on every exit)
    // r3g10: a port draw is described from its publication: its variant and key, and every object word and generation from the port copies (a late
    // describe then gives the record the engine path gave at publication, whatever the engine objects hold now)
    const PortDraw* const port = PortHandlesOn() ? desc.port.get() : nullptr;
    const PortScope port_scope{port};
    if (port != nullptr) {
        v = const_cast<Variant*>(static_cast<const Variant*>(port->variant)), key = port->key;
        if (v == nullptr || !v->ok || v->record || !DecodeFromDesc(desc, *v, t_probe, why)) {
            return false;
        }
    } else if (!CanDrawNativeLocked(desc, v, key, why) || !DecodeFromDesc(desc, *v, t_probe, why)) {
        return false;
    }
    format=static_cast<u32>(v->color_formats[0]);
    Canonical(t_probe, *v, *desc.fixed, key, desc.fixed_key, out); // section 10 order; owned bytes from the description
    return true;
}

bool MatchesDepth(const Stream::Job& job,vk::ImageView expected) {
    const auto same=[&](const Stream::Pass& pass) {
        return !pass.color_count && pass.depth==expected && !pass.depth_has_stencil &&
               pass.layers==1 && pass.extent==vk::Extent2D{igpu::ShadowSize(),igpu::ShadowSize()};
    };
    if(const auto* b=dynamic_cast<const BatchJob*>(&job))return !b->draws.empty() && same(b->pass);
    if(const auto* d=dynamic_cast<const DrawJob*>(&job))return !d->AnyLate() && same(d->pass);
    return false;
}

void ForgetDrawState() {
    t_draw_state = {};
    t_global_cmd = VkCommandBuffer{}, t_global_generation = ~0ull;
}
void SetReferenceSink(Core::C8::PassRecord* sink) {
    t_reference_sink = sink;
}
void SetCensusTag(u32 tag) {
    t_census_tag = tag & 15;
}

nlohmann::json NativeReport() {
    nlohmann::json refused = nlohmann::json::object();
    for (u32 i = 0; i < NativeWhyNames.size(); ++i) {
        refused[NativeWhyNames[i]] = c_native_refused[i].load();
    }
    nlohmann::json failed_by = nlohmann::json::object();
    for (u32 i = 0; i < c_native_submit_failed_by.size(); ++i) {
        if (const u64 n = c_native_submit_failed_by[i].load(); n != 0) {
            failed_by[SubmitWhyNames[i]] = n;
        }
    }
    nlohmann::json stale = nlohmann::json::object();
    for (u32 r = 0; r < c_native_stale.size(); ++r) {
        for (u32 h = 0; h < c_native_stale[r].size(); ++h) {
            if (const u64 n = c_native_stale[r][h].load(); n != 0) {
                stale[StaleRefNames[r]][StaleHowNames[h]] = n;
            }
        }
    }
    nlohmann::json census = nlohmann::json::object();
    for (u32 t = 1; t < c_census.size(); ++t) {
        if (c_census[t][static_cast<size_t>(CensusKey::Draws)].load() == 0) {
            continue;
        }
        nlohmann::json row = nlohmann::json::object();
        for (u32 k = 0; k < c_census[t].size(); ++k) {
            row[CensusNames[k]] = c_census[t][k].load();
        }
        {
            std::scoped_lock lock{mutex};
            row["distinct_variants"] = census_variants[t].size();
        }
        census[std::to_string(t)] = row;
    }
    return {{"draws", c_native_draws.load()},
            {"census", census},
            {"refused", refused},
            {"submit_failed", c_native_submit_failed.load()},
            {"injected_drops", c_native_injected.load()},
            {"submit_failed_by", failed_by},
            {"stale_by", stale},
            {"stageable_bindings", c_native_stageable.load()},
            {"engine_constants", c_native_engine_constants.load()},
            {"owned_bytes", c_native_owned_bytes.load()},
            {"reference_records", c_native_reference_records.load()},
            {"lean",
             {{"on", NativeLeanOn()},
              {"appended", c_native_lean.load()},
              {"opened", c_native_lean_opened.load()},
              {"append_refused", c_native_lean_refused.load()},
              {"not_eligible", c_native_lean_not_eligible.load()},
              {"no_twin", c_native_lean_no_twin.load()},
              {"decode_refused", c_native_lean_decode.load()},
              {"row_fallback", c_native_lean_row_fallback.load()},
              {"cache_hits_misses", {c_native_cache_hits.load(), c_native_cache_misses.load()}},
              {"cache_verify_diff", {c_native_cache_verify.load(), c_native_cache_verify_diff.load()}},
              {"owned_blocks_written_reused", {c_owned_written.load(), c_owned_reused.load()}},
              {"owned_bytes_written_reused", {c_owned_bytes_written.load(), c_owned_bytes_reused.load()}},
              {"dedupe", OwnedDedupe()},
              {"owned_ring_differs", c_owned_ring_differs.load()},
              {"engine_cb_fallback", c_native_lean_engine_cb.load()}}},
            {"w2", [] { // W2: draws per path, graphics mutex acquisitions, owned constant blocks by site
                 nlohmann::json paths = nlohmann::json::object();
                 for (u32 i = 0; i < NativePathNames.size(); ++i) {
                     paths[NativePathNames[i]] = c_native_path[i].load();
                 }
                 const u64 draws = c_native_draws.load(), locks = c_native_locks_draw.load();
                 return nlohmann::json{
                     {"lean_rt_on", NativeLeanRtOn()},
                     {"owned_once_on", NativeOwnedOnceOn()},
                     {"draws_by_path", paths},
                     {"rt_not_eligible_refused", {c_native_rt_not_eligible.load(), c_native_rt_refused.load()}},
                     {"mutex_draw_probe", {locks, c_native_locks_probe.load()}},
                     {"mutex_per_draw", draws != 0 ? static_cast<double>(locks) / static_cast<double>(draws) : 0.0},
                     {"owned_row_written_reused_blocks", {c_owned_site_written[0].load(), c_owned_site_reused[0].load()}},
                     {"owned_row_written_reused_bytes", {c_owned_site_bytes_written[0].load(), c_owned_site_bytes_reused[0].load()}},
                     {"owned_bind_written_reused_blocks", {c_owned_site_written[1].load(), c_owned_site_reused[1].load()}},
                     {"owned_bind_written_reused_bytes", {c_owned_site_bytes_written[1].load(), c_owned_site_bytes_reused[1].load()}},
                     {"owned_bind_copied_blocks_bytes", {c_owned_copied.load(), c_owned_bytes_copied.load()}}};
             }()}};
}

nlohmann::json TargetCensusReport() {
    std::scoped_lock lock{target_census_mutex};
    nlohmann::json j = nlohmann::json::object();
    for (const auto& [line, n] : target_census) {
        j[line] = n;
    }
    return j;
}
/// issue 75: the translator's reads with automatic level choice in per-pixel branches (pixel shaders): moved before the branch, or kept with a reason
/// (reads = moved + in_uniform_branch_only + outside_any_branch + the kept ones)
nlohmann::json ReadsOutOfBranchReport() {
    namespace O = VkbShader::Optimization;
    const auto& c = O::ReadsOutOfBranchCounters();
    nlohmann::json kept = nlohmann::json::object();
    for (u32 i = 0; i < O::ReadsOutOfBranchReasonCount; ++i) {
        kept[O::ReadsOutOfBranchReasonNames[i]] = c.not_moved[i].load();
    }
    nlohmann::json shaders = nlohmann::json::array();
    for (const auto& s : O::ReadsOutOfBranchShaders()) {
        nlohmann::json k = nlohmann::json::object();
        for (u32 i = 0; i < O::ReadsOutOfBranchReasonCount; ++i) {
            if (s.not_moved[i] != 0) {
                k[O::ReadsOutOfBranchReasonNames[i]] = s.not_moved[i];
            }
        }
        shaders.push_back({{"ps", fmt::format("{:016x}", s.hash)}, {"applied", s.applied}, {"reads", s.reads}, {"moved", s.moved},
                           {"ops_moved", s.ops_moved}, {"in_uniform_branch", s.in_uniform_branch}, {"outside_any_branch", s.outside_branches}, {"kept", k}});
    }
    return {{"on", profile.reads_out_of_branch},
            {"pixel_shader_translations", c.pixel_shaders.load()},
            {"translations_with_reads_in_a_branch", c.shaders_with_reads_in_branch.load()},
            {"reads", c.reads.load()},
            {"moved", c.moved.load()},
            {"ops_moved", c.ops_moved.load()},
            {"in_uniform_branch_only", c.in_uniform_branch.load()},
            {"outside_any_branch", c.outside_branches.load()},
            {"kept_in_per_pixel_branch", kept},
            {"shaders", shaders}};
}
/// look option Realistic tree shade (Extras, TLG_LEAF_AO; off by default): ambient light inside tree crowns; translations of the listed ambient shaders by result (a mismatch
/// leaves the shader unchanged)
nlohmann::json LeafAoReport() {
    namespace O = VkbShader::Optimization;
    const auto& c = O::LeafAoCounters();
    nlohmann::json results = nlohmann::json::object();
    for (u32 i = 0; i < O::LeafAoResultCount; ++i) {
        results[O::LeafAoResultNames[i]] = c.results[i].load();
    }
    nlohmann::json shaders = nlohmann::json::array();
    for (const auto& s : O::LeafAoShaders()) {
        shaders.push_back({{"cs", fmt::format("{:016x}", s.hash)}, {"result", O::LeafAoResultNames[static_cast<u32>(s.result)]}});
    }
    float strength = 0.0f, radius = 0.0f;
    TlgSettings::LeafAoLive(strength, radius);
    return {{"on", strength > 0.0f}, {"strength", strength}, {"radius_m", radius},
            {"materials_mask", profile.leaf_ao_materials}, {"translations", results}, {"shaders", shaders}};
}

nlohmann::json Report() {
    const u64 compiled = c_compiled.load(), draws = c_draws.load();
    nlohmann::json fails = nlohmann::json::object();
    for (u32 i = 0; i < FailCount; ++i) {
        fails[FailNames[i]] = c_fail[i].load();
    }
    const auto src = [&](u32 stage) {
        return nlohmann::json{{"buffers", {c_src[stage][0][0].load(), c_src[stage][0][1].load()}},
                              {"images", {c_src[stage][1][0].load(), c_src[stage][1][1].load()}},
                              {"samplers", {c_src[stage][2][0].load(), c_src[stage][2][1].load()}}};
    };
    return {{"draws", draws},
            {"native", NativeReport()}, // C8b: the typed entry (DrawNative)
            {"gd_census", GdReport()},
            {"raw_only_draws_misses", {c_raw_draws.load(), c_raw_misses.load()}},
            {"fast_row", {{"rows_hits_misses_ring", {c_fast_rows.load(), c_fast_hits.load(), c_fast_misses.load(), c_fast_ring.load()}}, {"refused", c_fast_refused.load()}, {"verify_diff", {c_fast_verify.load(), c_fast_verify_diff.load()}}}},
            {"record", {{"compiled", c_rec_compiled.load()}, {"refused", c_rec_refused.load()}, {"refused_by", [] {
                             nlohmann::json j = nlohmann::json::object();
                             for (u32 i = 0; i < RecRefusedNames.size(); ++i) {
                                 j[RecRefusedNames[i]] = c_rec_refused_by[i].load();
                             }
                             return j;
                         }()},
                         {"draws", c_rec_draws.load()}, {"batches_draws", {c_batches.load(), c_batch_draws.load()}}, {"lean_appended_refused", {c_lean.load(), c_lean_refused.load()}}, {"lean_ns_n_words_row", {c_lean_ns.load(), c_lean_n.load(), c_lean_words_ns.load(), c_lean_row_ns.load()}}, {"row_memo_hits_misses", {c_row_memo_hits.load(), c_row_memo_misses.load()}}, {"pipe_cache_hits_misses_verify_diff", {c_pipe_hits.load(), c_pipe_misses.load(), c_pipe_verify.load(), c_pipe_verify_diff.load()}}, {"flush_by_job_pass_end", {c_flush_by[0].load(), c_flush_by[1].load(), c_flush_by[2].load()}}, {"cut_by_work_kind", [] { nlohmann::json j = nlohmann::json::object(); for (u32 i = 0; i < 16; ++i) { if (c_cut_by_work[i].load() != 0) { j[std::to_string(i)] = c_cut_by_work[i].load(); } } return j; }()}, {"fallback_draws", c_rec_fallback.load()}, {"row_failures", c_rec_row_fail.load()}, {"global_set", Core::Vkb::Indexed::Report()}}},
            {"depth_census", {{"draws", c_dc_draws.load()}, {"variant_same", c_dc_variant_same.load()}, {"vs_n_same_samebutcb", {c_dc_stage_n[0].load(), c_dc_stage_same[0].load(), c_dc_same_but_cb[0].load()}},
                              {"ps_n_same_samebutcb", {c_dc_stage_n[1].load(), c_dc_stage_same[1].load(), c_dc_same_but_cb[1].load()}}, {"draw_same", c_dc_draw_same.load()},
                              {"shapes", [] {
                                   std::scoped_lock lock{dc_shape_mutex};
                                   std::vector<std::pair<u64, std::string>> rows;
                                   for (const auto& [k, e] : dc_shapes) {
                                       rows.push_back({e.second, e.first});
                                   }
                                   std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
                                   nlohmann::json j = nlohmann::json::array();
                                   for (const auto& [n, t] : rows) {
                                       j.push_back(fmt::format("{} draws: {}", n, t));
                                   }
                                   return j;
                               }()},
                              {"flat_n_same_dwords", {c_dc_flat_n.load(), c_dc_flat_same.load(), c_dc_flat_dwords.load()}}, {"cb_copies", c_dc_copies.load()}, {"draw_ms", static_cast<double>(c_dc_draw_ns.load()) / 1e6}, {"bind_ms", static_cast<double>(c_dc_bind_ns.load()) / 1e6}}},
            {"by_kind_indexed_auto_indirect", {c_by_kind[0].load(), c_by_kind[1].load(), c_by_kind[2].load()}},
            {"first_vertex_by_vulkan_by_shader", {c_base_vertex_vulkan.load(), c_base_vertex_shader.load()}},
            {"first_vertex_fetch_reads_another_register", c_base_vertex_other_register.load()},
            {"no_vertex_shader", c_no_vs.load()},
            {"special_pipeline", c_special.load()},
            {"no_fixed_state", c_no_fixed.load()},
            {"variant_found", c_found.load()},
            {"variants", compiled + c_failed.load()},
            {"compiled", compiled},
            {"failed", c_failed.load()},
            {"failed_by", fails},
            {"unsupported_layout_type_bits", fmt::format("{:#x}", c_unsupported_layout_bits.load())},
            {"depth_only_variants", c_depth_only.load()},
            {"compile_ms_mean", compiled ? static_cast<double>(c_compile_ns.load()) / 1e6 / static_cast<double>(compiled) : 0.0},
            {"shader_store", Core::Vkb::ShaderStore::Report()}, // TLG_VKB_SHADER_PREBUILD: graphics and compute stages
            {"shader_recipes", Core::Vkb::ShaderRecipe::Report()}, // TLG_VKB_SHADER_RECIPES
            {"key_check_draws_differences", {c_key_checks.load(), c_key_differences.load()}},
            {"variant_key_us_mean", draws ? static_cast<double>(c_key_ns.load()) / 1e3 / static_cast<double>(draws) : 0.0},
            {"slot_map_mapped_unmapped", {{"vertex", src(0)}, {"pixel", src(1)}}},
            {"vertex_attributes_mapped_unmapped", {c_attr_mapped.load(), c_attr_unmapped.load()}},
            {"recorded", c_recorded.load()},
            {"record_us_mean", c_recorded.load() ? static_cast<double>(c_record_ns.load()) / 1e3 / static_cast<double>(c_recorded.load()) : 0.0},
            {"record_phase_us_mean_targets_stages_vertex_handover", [&] {
                 nlohmann::json a = nlohmann::json::array();
                 for (u32 i = 0; i < 4; ++i) {
                     a.push_back(c_recorded.load() ? static_cast<double>(c_phase_ns[i].load()) / 1e3 / static_cast<double>(c_recorded.load()) : 0.0);
                 }
                 return a;
             }()},
            {"fixed_state_us_mean", draws ? static_cast<double>(c_fixed_ns.load()) / 1e3 / static_cast<double>(draws) : 0.0},
            {"r2b_on_late_buffers_failed", {ResolveOnRecorder(), c_late_buffers.load(), c_late_failed.load()}},
            {"r2b2b_on_late_targets_images", {LateImagesOn(), c_late_targets.load(), c_late_images.load()}},
            {"target_memo_on_hits_misses", {TargetMemoOn(), c_target_memo_hits.load(), c_target_memo_misses.load()}}, // issue 82 point 2
            {"target_census", TargetCensusReport()},
            {"flat_census", Core::Vkb::FlatCensus::Report()},
            {"d3_targets_engine_unmapped", {c_targets_engine.load(), c_targets_unmapped.load()}},
            {"d3_target_check_compares_differences", {c_target_checks.load(), c_target_check_differences.load()}},
            {"d3_target_check_first", [] { std::scoped_lock lock{target_check_mutex}; return nlohmann::json(target_check_lines); }()},
            {"state_filter_sent_skipped_pipelines_vertex_inputs", {c_state_sent.load(), c_state_skipped.load(), c_state_pipelines.load(), c_state_vertex_inputs.load()}},
            {"cb_census_copies_bytes_same_samebytes_addresschanged", {c_cbc_copies.load(), c_cbc_bytes.load(), c_cbc_same.load(), c_cbc_same_bytes.load(), c_cbc_same_address_changed.load()}},
            {"stage_census_vs_ps_same_changed_buffers_images_samplers_same", {{c_stage_same[0].load(), c_stage_changed[0].load(), c_stage_buffers_same[0].load(), c_stage_images_same[0].load(), c_stage_samplers_same[0].load()},
                                                                               {c_stage_same[1].load(), c_stage_changed[1].load(), c_stage_buffers_same[1].load(), c_stage_images_same[1].load(), c_stage_samplers_same[1].load()}}},
            {"variant_find_us_mean", draws ? static_cast<double>(c_variant_find_ns.load()) / 1e3 / static_cast<double>(draws) : 0.0},
            {"lookups", Core::Vkb::LookupReport()},
            {"aa", Core::Vkb::Aa::Report()},
            {"postfx", Core::Vkb::PostFx::Report()},
            {"reads_out_of_branch", ReadsOutOfBranchReport()},
            {"leaf_ao", LeafAoReport()},
            {"recorder_job_us_mean", c_job_n.load() ? static_cast<double>(c_job_ns.load()) / 1e3 / static_cast<double>(c_job_n.load()) : 0.0},
            {"new_passes", c_new_passes.load()},
            {"indirect_recorded", c_indirect_recorded.load()},
            {"views_noted_at_first_use", c_late_views.load()},
            {"flat_user_data_rebuilt", c_flat_rebuilt.load()},
            {"skipped", {{"not_compiled", c_skip_not_compiled.load()}, {"buffer", c_skip_buffer.load()}, {"image", c_skip_image.load()}, {"sampler", c_skip_sampler.load()},
                         {"unordered_access", c_skip_uav.load()}, {"special_buffer", c_skip_special.load()}, {"color_target", c_skip_target.load()},
                         {"depth_target", c_skip_depth.load()}, {"no_attachment", c_skip_no_attachment.load()}, {"vertex_input", c_skip_vertex.load()},
                         {"index_buffer", c_skip_index.load()}, {"indirect", c_skip_indirect.load()}}}};
}

bool RecordEligibleStage(const VkbShader::Info& info, u32* why) {
    using BT = VkbShader::BufferType;
    const auto refuse = [why](u32 reason) {
        if (why != nullptr) {
            *why = reason;
        }
        return false;
    };
    for (const auto& b : info.buffers) {
        if (b.buffer_type == BT::Flatbuf) {
            return refuse(0);
        }
        if (b.buffer_type == BT::BdaPagetable || b.buffer_type == BT::FaultBuffer) {
            return refuse(3);
        }
        if (!VkbShader::Indexed::IsIndexedBufferType(b.buffer_type)) {
            return refuse(2);
        }
        if (b.buffer_type == BT::Guest && b.is_written) {
            return refuse(1);
        }
        if (b.buffer_type == BT::SharedMemory) {
            return refuse(7);
        }
    }
    for (const auto& image : info.images) {
        if (!VkbShader::Indexed::IsIndexedImage(image) || image.mip_fallback_mode == VkbShader::MipStorageFallbackMode::DynamicIndex) {
            return refuse(4);
        }
    }
    return true;
}

} // namespace Core::Vkb::Graphics

namespace Core::Vkb::Graphics {
namespace {
thread_local DrawResult t_last_draw_result{};
}
/// rev3 attribution: the result of this thread's latest DrawNativeEx / DrawNative (per thread; no process-wide delta).
DrawResult DrawNativeEx(const DrawDesc& desc, const Site& site) {
    t_last_draw_result = DrawNativeExImpl(desc, site);
    return t_last_draw_result;
}
DrawResult LastDrawResult() {
    return t_last_draw_result;
}
} // namespace Core::Vkb::Graphics

namespace Core::SceneCapture {
std::string SamplerJson(vk::Sampler s) {
    return Core::Vkb::Graphics::SamplerText(s).dump();
}
nlohmann::json ProgramLibrary() {
    const std::scoped_lock lock{Core::Vkb::Graphics::g_library_mutex};
    return Core::Vkb::Graphics::g_library;
}
} // namespace Core::SceneCapture
