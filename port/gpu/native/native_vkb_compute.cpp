// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "render_core/empty_gpu.h"
#include "slot_replay.h"
#include "wetness/group_guard.h"
#include "wetness/elapse.h"
#include "native/frame_passes/igpu.h"
#include "render_core/cheap.h"
#include "native/frame_passes/feather.h"
#include "binding_trial.h"
#include "native/post_live/own.h"
#include "native/native_gpu_costs.h"
#include "native/frame_passes/work.h"
#include "native/compute_extra/rules.h"
#include "native/frame_passes/shapes.h"
#include "native/frame_passes/particles.h"
#include "native/frame_passes/post.h"
#include "video_core/host_shaders/m4_sphere.h"
#include "video_core/host_shaders/m4_sphere_igpu.h"
#include "video_core/host_shaders/m4_facing.h"
#include "native/occlusion_live/own.h"
#include "native/fog_live/own.h"
#include "native/lighting_live/check.h"
#include "native/native_vkb_aa.h"
#include "native/native_vkb_shader_dump.h"
#include "native/scene_replay/tap.h"
#include "native/native_framewalk.h"
#include "native/native_debug_server.h"
#include "native/native_marker.h"
#include "native/native_vkb_compute.h"
#include "native/native_vkb_shader_recipe.h"
#include "native/native_vkb_shader_store.h"
#include "native/native_device.h"
#include "native/native_c8.h"
#include "native/native_vkb_work_census.h"

#include "native/shadps4/video_core/renderer_vulkan/vk_common.h"

#include <algorithm>
#include <bit>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <filesystem>
#include <mutex>
#include <map>
#include <set>
#include <span>
#include <unordered_set>
#include <unordered_map>
#include <vector>
#include <boost/container/small_vector.hpp>
#include <nlohmann/json.hpp>

#include "common/logging/log.h"
#include "tlg_settings.h"
#include "native/shadps4/core/guest_heap.h"
#include "native/native_dispatch_inputs.h"
#include "native/native_draw.h"
#include "native/native_desc.h"
#include "native/native_vkb.h"
#include "native/vkb_core/vkb_device.h"
#include "native/native_vkb_write_window.h"
#include "native/geometry_live/pose_blend.h"
#include "native/native_vkb_objects.h"
#include "native/native_coord.h"
#include "native/native_m5_inputs.h"
#include "native/native_m5_producers.h"
#include "native/native_vkb_stream.h"
#include "native/native_test_delay.h"
#include "native/native_query_trace.h"
#include "native/native_vkb_util.h"
#include "native/shadps4/shader_recompiler/backend/bindings.h"
#include "native/shadps4/shader_recompiler/backend/spirv/emit_spirv.h"
#include "native/shadps4/shader_recompiler/info.h"
#include "native/shadps4/shader_recompiler/profile.h"
#include "native/shadps4/shader_recompiler/recompiler.h"
#include "native/shadps4/shader_recompiler/runtime_info.h"
#include "native/shadps4/video_core/amdgpu/regs_shader.h"
#include "native/shadps4/video_core/renderer_vulkan/vk_host_import.h"
#include "native/shadps4/video_core/renderer_vulkan/vk_instance.h"
#include "native/native_vkb_side_census.h"
#include "native/shadps4/video_core/renderer_vulkan/vk_shader_boundary.h"
#include "native/shadps4/video_core/renderer_vulkan/vk_shader_util.h"
#include "native/render_core/tally.h"


namespace Core::Vkb::Compute {

namespace {

using Util::Mix;
using Util::ObjectClass;
using Util::Rd;
using Util::Source;
using Util::SourceOf;

struct Variant {
    VkbAmdGpu::ComputeProgram program{};
    Core::NativeDraw::UserLayout layout; ///< the user data the module was specialized with (kept: the info's spans point into it)
    std::unique_ptr<VkbShader::Info> info;
    vk::ShaderModule module{};
    vk::DescriptorSetLayout set_layout{};
    vk::PipelineLayout pipeline_layout{};
    vk::Pipeline pipeline{};
    vk::Pipeline sphere{}; // same descriptor layout and lifetime as the reference
    std::string sphere_module;
    vk::Pipeline facing{}; // our own facing cull (facing.comp): the bindings of the game's a3c4525b, one group, the list in the order of the input
    std::string facing_module;
    std::array<vk::Pipeline, 3> fewer{}; // the same with fewer instances (Low preset, /test_delay?fewer=1..3)
    std::vector<Source> buffers, images, samplers;
    std::vector<vk::ImageViewType> image_types; ///< the view type the module declares for each image
    Core::NativeDraw::UserLayout live;            ///< the user data of the current dispatch (the flat user data buffer only)
    bool has_flat{}, multi_binding{};
    bool async{}; ///< compiled for the async compute context
    std::string tap_module; ///< (offline cave dataset: its name there)
    bool ok{};
    bool wide2{}; ///< C7e E1: patched InstanceCull (WideCull2Patch); dispatched WideGrid wide while Core::TestDelay::WideCull2()
    u32 grid_x{0}; ///< native replacement module (research section 13): the game's 1x1x1 dispatch runs as grid_x groups (0: as the game asks)
    std::vector<Core::Vkb::WriteWindow::Window> windows; ///< R5 (note 38): per buffer binding, the range one dispatch can write
};

/// R5 (note 38): `TLG_VKB_WRITE_WINDOWS=1`: a written buffer binding with a proved write window is tracked by that range, not the whole binding
bool WriteWindowsOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_WRITE_WINDOWS"); return e != nullptr && e[0] == '1'; }();
    return on;
}
std::atomic<u64> c_window_narrowed{0}, c_window_whole{0}, c_window_empty{0};

/// Wide loops (research section 35; replaces the decompiled module of section 13, removed 2026-11-21): some game compute shaders run as one workgroup that walks a
/// list with a loop "i = global id; i += workgroup size". Our recompiled module is patched at run time (nothing of the game ships): the step becomes the whole
/// grid (workgroup size * groups), and the backend dispatches the game's 1x1x1 as WideGrid groups. Each item is still visited once.
/// Default on since 2026-11-28 (owner picture check OK); TLG_VKB_WIDE_CULL=0 runs the game's loop as it is.
bool NativeCullOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_WIDE_CULL"); return e == nullptr || e[0] != '0'; }();
    return on;
}
constexpr u32 WideGrid = 64;
constexpr std::array<u64, 1> WideLoopShaders{0xa3c4525b}; ///< the culling loop (research sections 12, 30-34)
/// C7e E1 (TEST, off: TLG_VKB_WIDE_CULL2=1): CS_InstanceCull 0xeb218825 has the same loop shape (KB 1524). Its module is patched like the culling loop;
/// the patched loop steps by local size * the dispatch's group count (NumWorkgroups), so a 1x1x1 dispatch of it is the game's loop: the live switch
/// (/test_delay?wide_cull2=0/1) picks 64 groups or the game's 1 per dispatch.
constexpr u64 WideLoopShader2 = 0xeb218825;
static_assert(offsetof(VkbShader::PushData, buf_offsets) == 16);
bool SphereOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_M4_SPHERE"); return e && e[0] == '1'; }();
    return on;
}
std::atomic<u64> sphere_recorded{}, sphere_fallback{};
/// M4 (TEST, off: TLG_M4_FACING=1): the facing cull a3c4525b runs as our own program wherever our planner knows the dispatch; the game's (widened) one elsewhere
bool FacingOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_M4_FACING"); return e && e[0] == '1'; }();
    return on;
}
std::atomic<u64> facing_recorded{}, facing_fallback{}, facing_off{}; ///< (off: the live switch /test_delay?m4_facing=0 left it to the game's program)
/// GPU time of the two cull programs by who ran them: [0 sphere eb218825, 1 facing a3c4525b][0 the game's program, 1 ours] (under timed_mutex)
struct CullTime { u64 ns{}, n{}; };
std::array<std::array<CullTime, 2>, 2> cull_time;
/// M4 occlusion (TLG_M4_AO): GPU time of its four dispatch programs by who issued them: [tile cull, occlusion, blur x, blur y][0 the game's command, 1 ours]
constexpr std::array<u32, 4> OcclusionPrograms{0xb3400085u, 0x1930bb5eu, 0xa78f138eu, 0x3face583u};
std::array<std::array<CullTime, 2>, 4> occlusion_time;
/// M4 fog (TLG_M4_FOG): GPU time of its three programs by who issued them: [volume, rasterize, aberration][0 the game's dispatch, 1 ours]
constexpr std::array<u32, 3> FogPrograms{0x572b61b9u, 0x8bcef68bu, 0x8d146043u};
std::array<std::array<CullTime, 2>, 3> fog_time;
constexpr std::array<u32, 8> PostPrograms{0x1bc04615u, 0x01a5ccffu, 0x4a263042u, 0x9ec12df2u,
                                           0x0cb316f0u, 0x0d3c17fdu, 0x1ebf41f2u, 0xcc9d059fu};
std::array<std::array<CullTime, 2>, PostPrograms.size()> post_time;
/// M4 (TEST, off: TLG_M4_PLAN=1): for every dispatch of a program our planner knows (frame_passes/work.h: skinning, both culls, wetness, particles, AO, fog),
/// the groups and the written bindings it derives from what is bound, held against what the game dispatches. A comparison only: the game's dispatch runs as it is.
bool PlanOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_M4_PLAN"); return e && e[0] == '1'; }();
    return on;
}
bool ParticlesOn() {
    static const bool on=[] { const char* e=std::getenv("TLG_M4_PARTICLES"); return e && e[0]=='1' && !e[1]; }();
    return on;
}
std::atomic<u64> particle_recorded{},particle_large{},particle_refused{},particle_unpublished{},particle_disagreed{};
constexpr auto PlannedPrograms=[]{
    constexpr u64 other[]{0x54e22353, 0xdca25e50, 0x06b8f121, 0x46e97de8, 0xa2f5a6cc, // (the five other skinning variants)
                                              0x8bcef68b, 0x8d146043, // (the fog volume drawn into a picture, and its aberration)
                                              0xb5a91460, 0xbdcd8c92, 0xeb218825, 0xa3c4525b, 0x1930bb5e, 0x572b61b9, 0xcdb2ad36, 0x07d8296d,
                                              0x08d09057, 0x3cc5f11c, 0x1171c360, 0xa4f2ed2d, 0x82c47ba4, 0x7a83ef95, 0x252f2091, 0xb3400085};
    std::array<u64,std::size(other)+frame_passes::PostPrograms.size()> all{};
    std::ranges::copy(frame_passes::PostPrograms,std::ranges::copy(other,all.begin()).out);
    return all;
}();
struct PlanCount { std::atomic<u64> agree{}, differ{}, refused{}, indirect{}, multi_agree{}; std::atomic<u32> logged{}; };
std::array<PlanCount, PlannedPrograms.size()> plan_counts;
// Shape survey only. The original census stays available for independent
// comparison. In particular it cannot prove the identity of array layers.
std::array<PlanCount, compute_extra::Programs.size()> extra_counts;
// Diagnostics only. A published constant can be copied into the ring or
// already reside there. Never follow a device-local address from the CPU.
struct CountSurvey {
    std::mutex lock;
    struct Row {
        u64 total{}, missing{}, overflow{};
        std::map<std::array<u32,13>,u64> frequencies;
    };
    std::map<u32,Row> rows;
    void Add(u32 shader, const std::array<u32,13>& key, bool missing) {
        std::scoped_lock guard(lock);
        auto& row=rows[shader];
        ++row.total;
        if (missing) ++row.missing;
        if (row.frequencies.size()>=256 && !row.frequencies.contains(key)) ++row.overflow;
        else ++row.frequencies[key];
    }
    nlohmann::json Report() {
        std::scoped_lock guard(lock);
        auto j=nlohmann::json::object();
        for (auto& [shader,row]:rows) {
            auto& out=j[fmt::format("{:08x}",shader)];
            out={{"total",row.total},{"missing",row.missing},{"overflow",row.overflow}};
            for (auto& [key,n]:row.frequencies) out["samples"].push_back({key,n});
        }
        return j;
    }
};
CountSurvey& CountsSeen() { static CountSurvey c; return c; }
bool SurveyCounts() {
    static const bool enabled=[] { const char* e=std::getenv("TLG_M4_COUNTS"); return e && std::string_view(e)=="1"; }();
    return enabled;
}
/// The same switch, for every program the planner does not know: the shapes its dispatches arrive with (frame_passes/shapes.h). Costs a line of text a dispatch: not for FPS runs.
frame_passes::ShapeCensus plan_shapes{96, 12};
bool WideCull2Patch() {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_WIDE_CULL2"); return e != nullptr && e[0] == '1'; }();
    return on;
}
std::atomic<u64> c_wide2_modules{0}, c_wide2_dispatches{0}, c_wide2_failed{0};
std::atomic<u64> c_native_cull_modules{0}, c_native_cull_dispatches{0}, c_native_cull_failed{0};

/// The SPIR-V patch: exactly one loop counter `phi = OpIAdd(phi, local size x)` that starts at `workgroup id x * local size x + ...` (our recompiler's global
/// thread id): its step becomes local size x * the grid's groups. Anything else leaves the module as it is (false).
bool WidenGridLoop(std::vector<u32>& spv) {
    constexpr u32 OpEntryPoint = 15, OpExecutionMode = 16, OpTypePointer = 32, OpConstant = 43, OpVariable = 59, OpLoad = 61, OpDecorate = 71,
                  OpCompositeExtract = 81, OpIAdd = 128, OpIMul = 132, OpPhi = 245;
    constexpr u32 DecorationBuiltIn = 11, NumWorkgroups = 24, WorkgroupId = 26;
    if (spv.size() < 5 || spv[0] != 0x07230203u) {
        return false;
    }
    struct Ins {
        size_t at;
        u32 op, wc;
    };
    std::vector<Ins> ins;
    for (size_t i = 5; i < spv.size();) {
        const u32 wc = spv[i] >> 16;
        if (wc == 0 || i + wc > spv.size()) {
            return false;
        }
        ins.push_back({i, spv[i] & 0xffffu, wc});
        i += wc;
    }
    std::unordered_map<u32, size_t> def;
    size_t wg_decorate = ~size_t{0}, entry = ~size_t{0};
    u32 wg_var = 0, entries = 0, local_x = 0;
    for (size_t k = 0; k < ins.size(); ++k) {
        const u32* w = &spv[ins[k].at];
        const u32 op = ins[k].op, wc = ins[k].wc;
        if (op == OpDecorate && wc >= 4 && w[2] == DecorationBuiltIn) {
            if (w[3] == WorkgroupId) {
                wg_var = w[1], wg_decorate = k;
            } else if (w[3] == NumWorkgroups) {
                return false; // already uses the grid size: not the shape this patch knows
            }
        } else if (op == OpEntryPoint) {
            ++entries, entry = k;
        } else if (op == OpExecutionMode && wc >= 6 && w[2] == 17) { // LocalSize
            local_x = (w[4] == 1 && w[5] == 1) ? w[3] : 0;
        } else if (op == OpTypePointer && wc >= 4) {
            def[w[1]] = k;
        } else if ((op == OpConstant || op == OpVariable || op == OpLoad || op == OpIAdd || op == OpIMul || op == OpCompositeExtract || op == OpPhi) && wc >= 3) {
            def[w[2]] = k;
        }
    }
    if (wg_var == 0 || entries != 1 || local_x == 0) {
        return false;
    }
    const auto op_of = [&](u32 id) -> const u32* {
        const auto it = def.find(id);
        return it == def.end() ? nullptr : &spv[ins[it->second].at];
    };
    const auto is_op = [&](const u32* w, u32 op) { return w != nullptr && (w[0] & 0xffffu) == op; };
    const auto is_local_x = [&](u32 id) {
        const u32* c = op_of(id);
        return is_op(c, OpConstant) && (c[0] >> 16) == 4 && c[3] == local_x;
    };
    // the start: workgroup id x * local size x + (something): each group starts at its own items, so a wider step visits every item once
    const auto starts_at_group = [&](u32 id) {
        const u32* a = op_of(id);
        if (!is_op(a, OpIAdd)) {
            return false;
        }
        for (const u32 term : {a[3], a[4]}) {
            const u32* m = op_of(term);
            if (!is_op(m, OpIMul)) {
                continue;
            }
            for (int s = 0; s < 2; ++s) {
                const u32 x = s == 0 ? m[3] : m[4], c = s == 0 ? m[4] : m[3];
                const u32* e = op_of(x);
                if (!is_local_x(c) || !is_op(e, OpCompositeExtract) || (e[0] >> 16) != 5 || e[4] != 0) {
                    continue;
                }
                const u32* l = op_of(e[3]);
                if (is_op(l, OpLoad) && l[3] == wg_var) {
                    return true;
                }
            }
        }
        return false;
    };
    const auto wg_it = def.find(wg_var);
    if (wg_it == def.end() || ins[wg_it->second].op != OpVariable) {
        return false;
    }
    const size_t var_k = wg_it->second;
    const u32 ptr_type = spv[ins[var_k].at + 1];
    const u32* ptr = op_of(ptr_type);
    if (!is_op(ptr, OpTypePointer) || ptr[2] != 1) { // Input
        return false;
    }
    const u32 vec_type = ptr[3];
    size_t add_k = ~size_t{0};
    u32 add_slot = 0, step_const = 0;
    for (size_t k = 0; k < ins.size(); ++k) {
        if (ins[k].op != OpPhi || ins[k].wc != 7) { // a counter: one start value, one step value
            continue;
        }
        const u32* w = &spv[ins[k].at];
        for (int j = 0; j < 2; ++j) {
            const u32 step_id = w[3 + 2 * j], start_id = w[3 + 2 * (1 - j)];
            const u32* a = op_of(step_id);
            if (!is_op(a, OpIAdd) || (a[0] >> 16) != 5) {
                continue;
            }
            const u32 slot = a[3] == w[2] ? 4 : a[4] == w[2] ? 3 : 0;
            if (slot == 0 || !is_local_x(a[slot])) {
                continue;
            }
            if (!starts_at_group(start_id)) {
                return false; // a loop by the local size that does not start at the group's items: widening it would visit items twice
            }
            if (add_k != ~size_t{0}) {
                return false; // two such loops: not the shape this patch knows
            }
            add_k = def[step_id], add_slot = slot, step_const = a[slot];
        }
    }
    if (add_k == ~size_t{0}) {
        return false;
    }
    const u32 uint_type = spv[ins[add_k].at + 1];
    const u32 bound = spv[3];
    const u32 nwg = bound, ld = bound + 1, ex = bound + 2, mul = bound + 3;
    std::vector<u32> out(spv.begin(), spv.begin() + 5);
    out[3] = bound + 4;
    out.reserve(spv.size() + 24);
    for (size_t k = 0; k < ins.size(); ++k) {
        const u32* w = &spv[ins[k].at];
        if (k == entry) {
            out.push_back(((ins[k].wc + 1) << 16) | OpEntryPoint);
            out.insert(out.end(), w + 1, w + ins[k].wc);
            out.push_back(nwg); // the interface lists every input
            continue;
        }
        if (k == add_k) {
            out.insert(out.end(), {(4u << 16) | OpLoad, vec_type, ld, nwg, (5u << 16) | OpCompositeExtract, uint_type, ex, ld, 0u, (5u << 16) | OpIMul, uint_type, mul, ex, step_const});
            const size_t at = out.size();
            out.insert(out.end(), w, w + ins[k].wc);
            out[at + add_slot] = mul; // the step: the whole grid
            continue;
        }
        out.insert(out.end(), w, w + ins[k].wc);
        if (k == wg_decorate) {
            out.insert(out.end(), {(4u << 16) | OpDecorate, nwg, DecorationBuiltIn, NumWorkgroups});
        } else if (k == var_k) {
            out.insert(out.end(), {(4u << 16) | OpVariable, ptr_type, nwg, 1u});
        }
    }
    spv = std::move(out);
    return true;
}

std::mutex mutex;
std::unordered_map<u64, std::unique_ptr<Variant>> variants; ///< by variant key
std::unordered_map<u64, u32> variants_per_shader;
std::unique_ptr<VkbShader::Pools> pools;
VkbShader::Profile profile{};
const VkbVulkan::Instance* instance = nullptr;

std::atomic<u64> c_dispatches{0}, c_found{0}, c_compiled{0}, c_failed{0}, c_failed_unsupported_input{0}, c_failed_translation{0}, c_failed_pipeline{0},
    c_too_many_bindings{0}, c_compile_ns{0}, c_no_shader{0}, c_key_ns{0};
render::Tally c_async_dispatches{0}, c_async_recorded{0}, c_async_unsupported{0}, c_gds_inits{0};
std::atomic<u64> c_recorded{0}, c_indirect{0}, c_skip_not_compiled{0}, c_skip_multi_binding{0}, c_skip_buffer{0}, c_skip_image{0}, c_skip_image_type{0}, c_skip_sampler{0},
    c_skip_indirect_args{0}, c_skip_shared_memory{0}, c_skip_special{0}, c_flat_rebuilt{0}, c_record_ns{0};
/// GPU time per shader (timestamps around every dispatch)
struct Timed {
    u64 generation{};
    u64 shader_id{}, pgm_hash{};
    u32 begin{};
    u32 x{}, y{}, z{};
    bool indirect{};
    u8 own{}; ///< 1 our sphere cull, 2 our facing cull, 0 the game's program
    bool typed{}; ///< issued through the typed entry (a native description) and not captured from the game's context
};
std::vector<Timed> frame_timed;
std::mutex timed_mutex; ///< V4g: frame_timed, shader_time and the totals (the recording thread adds, the submit reads)
struct ShaderTime {
    u64 pgm_hash{}, ns{}, count{}, max_ns{}, indirect{};
    u32 max_x{}, max_y{}, max_z{};
};
std::unordered_map<u64, ShaderTime> shader_time;
u64 timed_submits = 0, timed_ns = 0, timed_submit_max_ns = 0;
std::atomic<u64> c_buf_slot{0}, c_buf_special{0}, c_buf_constant{0}, c_buf_unmapped{0}, c_img_slot{0}, c_img_unmapped{0}, c_smp_slot{0}, c_smp_unmapped{0};

/// note 60: the record and key timers only with TLG_VKB_TIMES=1 (a clock read per dispatch costs about 3 % of the render thread)
bool DispatchTimesOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_TIMES"); return e != nullptr && e[0] == '1'; }();
    return on;
}
u64 NowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

/// The variant of the bound compute shader: the shader's id and the class of every object in the slots its usage table names. C8f: over a source of the slot
/// words (`src.Srv(slot)`, `src.Uav(slot)`): the context's tables (the same reads in the same order as before) or a description's named objects.
template <typename Src>
u64 VariantKeyCore(const Src& src, u64 shader) {
    u64 h = Mix(0x7c, Rd<u64>(shader, 0x10));
    const u64 gnm = Rd<u64>(shader, 0x120);
    const u32 count = Rd<u8>(gnm, 3);
    for (u32 i = 0; i < count && i < 40; ++i) {
        const u64 e = gnm + 0x28 + i * 4;
        const u32 type = Rd<u8>(e, 0);
        const u32 slot = Rd<u8>(e, 1);
        switch (type) {
        case 0: h = Mix(h, ObjectClass(src.Srv(slot))); break;
        case 4: h = Mix(h, ObjectClass(src.Uav(slot))); break;
        case 19:
            // note 67: only the slots the shader's used-slot mask names (shader + 0xf0 / + 0xf8, as the engine's PrepareDispatch walks them); the other slots can hold
            // stale or non-pointer values (a crash read 0x100000001 from an unused slot)
            for (u32 half = 0; half < 2; ++half) {
                for (u64 bits = Rd<u64>(shader, 0xf0 + half * 8); bits != 0; bits &= bits - 1) {
                    const u32 s = half * 64 + static_cast<u32>(std::countr_zero(bits));
                    if (const u64 o = src.Srv(s); o != 0) {
                        h = Mix(Mix(h, s), ObjectClass(o));
                    }
                }
            }
            break;
        case 25:
            for (u32 bits = Rd<u32>(shader, 0x100) & 0xff; bits != 0; bits &= bits - 1) { // note 67: the shader's UAV mask (shader + 0x100)
                const u32 s = static_cast<u32>(std::countr_zero(bits));
                if (const u64 o = src.Uav(s); o != 0) {
                    h = Mix(Mix(h, s), ObjectClass(o));
                }
            }
            break;
        default:
            h = Mix(h, type); // constant buffers and samplers do not change a module
            break;
        }
    }
    return h;
}
/// The key's slot words from the device context
struct CtxKeySlots {
    u64 ctx;
    u64 Srv(u32 slot) const {
        return Rd<u64>(ctx, 0x580 + 5 * 0x400 + slot * 8);
    }
    u64 Uav(u32 slot) const {
        return Rd<u64>(ctx, 0x2098 + slot * 8);
    }
};
bool FullComputeKey() {
    static const bool full = [] { const char* e = std::getenv("TLG_VKB_FULL_COMPUTE_KEY"); return e != nullptr && e[0] == '1'; }();
    return full;
}
u64 VariantKey(u64 ctx, u64 shader) {
    u64 h = VariantKeyCore(CtxKeySlots{ctx}, shader);
    constexpr u32 Stage = 5;
    // Tint hunt kill experiment (2026-11-16, TLG_VKB_FULL_COMPUTE_KEY=1): the key also takes every descriptor word the compile reads (each used resource slot's
    // T# / V# without its address, every sampler slot's S#), so a module is never reused with descriptors it was not specialized with.
    if (FullComputeKey()) {
        for (u32 half = 0; half < 2; ++half) {
            for (u64 bits = Rd<u64>(shader, 0xf0 + half * 8); bits != 0; bits &= bits - 1) {
                const u32 s = half * 64 + static_cast<u32>(std::countr_zero(bits));
                const u64 o = Rd<u64>(ctx, 0x580 + Stage * 0x400 + s * 8);
                if (o == 0 || !IsHeapPointer(o)) {
                    continue;
                }
                const u32 kind = Rd<u32>(o, 0x44);
                const bool buffer = kind == 1 || kind == 0xb;
                const u64 src = o + (buffer ? 0x78 : 0x58);
                h = Mix(h, 0x5100 + s);
                h = Mix(h, Rd<u32>(src, 4) & ~0xffu); // word 1 without the address's high bits
                for (u32 w = 2; w < (buffer ? 4u : 8u); ++w) {
                    h = Mix(h, Rd<u32>(src, w * 4));
                }
            }
        }
        for (u32 s = 0; s < 16; ++s) {
            if (const u64 o = Rd<u64>(ctx, 0x2000 + s * 8); o != 0 && IsHeapPointer(o)) {
                h = Mix(h, 0x5200 + s);
                for (u32 w = 0; w < 4; ++w) {
                    h = Mix(h, Rd<u32>(o, 0x64 + w * 4));
                }
            }
        }
    }
    return h;
}

/// The variant of the shader bound at the async context: the shader's id and the class of every view its masks name. C8 async: over a source of the slot
/// words (the async context's tables, or a description's named objects).
template <typename Src>
u64 AsyncVariantKeyCore(const Src& src, u64 shader) {
    u64 h = Mix(0xa5c, Rd<u64>(shader, 0x10));
    for (u32 mask = Rd<u32>(shader, 0xf0), index = 0; mask != 0; mask >>= 1, ++index) {
        if ((mask & 1) != 0) {
            h = Mix(Mix(h, index), ObjectClass(src.Srv(index)));
        }
    }
    for (u32 mask = Rd<u32>(shader, 0x100), index = 0; mask != 0; mask >>= 1, ++index) {
        if ((mask & 1) != 0) {
            h = Mix(Mix(h, 0x100 + index), ObjectClass(src.Uav(index)));
        }
    }
    return h;
}
/// The key's slot words from the async context
struct AsyncKeySlots {
    u64 jcc;
    u64 Srv(u32 slot) const {
        return Rd<u64>(jcc, 0x1d18 + slot * 8);
    }
    u64 Uav(u32 slot) const {
        return Rd<u64>(jcc, 0x2118 + slot * 8);
    }
};
u64 AsyncVariantKey(u64 jcc, u64 shader) {
    return AsyncVariantKeyCore(AsyncKeySlots{jcc}, shader);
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
    Core::Vkb::ShaderStore::Open(profile); // TLG_VKB_SHADER_PREBUILD (no-op when off)
    pools = std::make_unique<VkbShader::Pools>();
    Stream::Init(*instance);
    Core::Vkb::Aa::Init(*instance);
    return true;
}

/// Compiles the variant of the shader bound at `ctx` (mutex held)
void BuildLayout(u64 ctx, u64 shader, bool async, bool tags, Core::NativeDraw::UserLayout& out) {
    async ? Core::NativeDraw::BuildAsyncLayout(ctx, tags, out) : Core::NativeDraw::BuildUserLayout(ctx, 5, shader, 0x28, tags, out);
}

void Compile(u64 ctx, u64 shader, Variant& v) {
    const u64 t0 = NowNs();
    const u64 gnm = Rd<u64>(shader, 0x120);
    const u64 regs = gnm + 8;
    BuildLayout(ctx, shader, v.async, false, v.layout);
    if (v.layout.unsupported_types != 0) {
        c_failed_unsupported_input.fetch_add(1, std::memory_order_relaxed);
        c_failed.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    // the program registers as the engine's Gnm block holds them (COMPUTE_PGM_LO, RSRC1, RSRC2, NUM_THREAD_X / Y / Z) and the user data
    std::array<u32, 80> words{};
    words[0x07] = Rd<u32>(regs, 16);
    words[0x08] = Rd<u32>(regs, 20);
    words[0x09] = Rd<u32>(regs, 24);
    words[0x0c] = Rd<u32>(regs, 0);
    words[0x12] = Rd<u32>(regs, 8);
    words[0x13] = Rd<u32>(regs, 12);
    std::memcpy(&words[0x40], v.layout.sgpr.data(), 16 * sizeof(u32));
    static_assert(sizeof(VkbAmdGpu::ComputeProgram) == sizeof(words));
    std::memcpy(&v.program, words.data(), sizeof(words));
    Core::NativeDispatch::DispatchInputs in{};
    in.num_thread_x = {v.program.num_thread_x.full, v.program.num_thread_x.partial};
    in.num_thread_y = {v.program.num_thread_y.full, v.program.num_thread_y.partial};
    in.num_thread_z = {v.program.num_thread_z.full, v.program.num_thread_z.partial};
    in.address = v.program.address;
    in.settings.num_vgprs = v.program.settings.num_vgprs;
    in.settings.num_sgprs = v.program.settings.num_sgprs;
    in.settings.fp_round_mode32 = static_cast<u32>(v.program.settings.fp_round_mode32);
    in.settings.fp_round_mode64 = static_cast<u32>(v.program.settings.fp_round_mode64);
    in.settings.fp_denorm_mode32 = static_cast<u32>(v.program.settings.fp_denorm_mode32);
    in.settings.fp_denorm_mode64 = static_cast<u32>(v.program.settings.fp_denorm_mode64);
    in.settings.dx10_clamp = v.program.settings.dx10_clamp;
    in.settings.ieee_mode = v.program.settings.ieee_mode;
    in.settings.scratch_en = v.program.settings.scratch_en;
    in.settings.num_user_regs = v.program.settings.num_user_regs;
    in.settings.tgid_enable = v.program.settings.tgid_enable;
    in.settings.lds_dwords = v.program.settings.lds_dwords;
    VkbShader::RuntimeInfo runtime{};
    runtime.Initialize(VkbShader::HwStage::Compute, VkbShader::SwStage::Compute);
    VkbVulkan::ShaderBoundary::FillComputeInfo(runtime, in);
    const VkbShader::ShaderParams params = VkbAmdGpu::GetParams(v.program);
    v.info = std::make_unique<VkbShader::Info>(VkbShader::HwStage::Compute, VkbShader::SwStage::Compute, params);
    v.info->pgm_base = params.Base();
    VkbShader::Backend::Bindings binding{};
    std::vector<u32> spv;
    // TLG_VKB_SHADER_MEMO / TLG_VKB_SHADER_PREBUILD (shader store): a program translated before with the same inputs, in this session (or an earlier one, on disk), is taken from the store, with
    // its write windows (they also depend on the local size, the salt); the debug census works on the translated program, so with it on every program is translated
    namespace Store = Core::Vkb::ShaderStore;
    const Store::Mode store_mode = Core::Vkb::FlatCensus::On() ? Store::Mode::Off : Store::GetMode();
    if (Core::Vkb::FlatCensus::On() && Store::GetMode() != Store::Mode::Off) {
        Store::NoteBypass();
    }
    const VkbShader::RuntimeInfo runtime_in = runtime;
    const Store::Inputs store_in{.params = params, .runtime = runtime_in, .start = binding, .salt = v.program.num_thread_x.full};
    Store::Translation stored;
    const bool found = store_mode != Store::Mode::Off && Store::Find(store_in, stored);
    if (!found || store_mode == Store::Mode::Check) {
        // TLG_VKB_SHADER_RECIPES: a program the store lacks also keeps its recipe (the guest memory the translation reads, recorded on this thread)
        Core::Vkb::ShaderRecipe::Recording recording{!found && store_mode != Store::Mode::Off && Store::OnDisk() && Core::Vkb::ShaderRecipe::On()};
        const u64 translate_t0 = NowNs();
        const auto program = VkbShader::TranslateProgram(params.code, *pools, *v.info, runtime, profile);
        if (v.info->translation_failed) {
            c_failed_translation.fetch_add(1, std::memory_order_relaxed);
            c_failed.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        spv = VkbShader::Backend::SPIRV::EmitSPIRV(profile, runtime, program, binding);
        // (2026-11-21: the native parallel culling module for 0xa3c4525b was removed: it was decompiled from the game's shader and must not ship. To come back
        // made at run time from the player's own game files (a SPIR-V patch of the recompiled module: start = global id, stride = the whole grid).)
        // debug (tint hunt, 2026-11-16): TLG_VKB_DUMP_SPV=<shader hashes, hex, comma separated> writes each variant's module to log/vkb_spv/cs_<hash>_<n>.spv (compare with the
        // fork renderer's TLG_DUMP_SHADERS=1 dumps)
        static const std::vector<u64> dump_spv = [] { // comma separated hashes
            std::vector<u64> out;
            if (const char* e = std::getenv("TLG_VKB_DUMP_SPV")) {
                for (const char* p = e; *p != 0;) {
                    char* end = nullptr;
                    const u64 h = std::strtoull(p, &end, 16);
                    if (end == p) {
                        break;
                    }
                    out.push_back(h);
                    p = (*end == ',' || *end == '+') ? end + 1 : end;
                }
            }
            return out;
        }();
        if (std::ranges::find(dump_spv, v.info->pgm_hash) != dump_spv.end()) {
            static std::atomic<u32> dumped{0};
            const auto dir = Common::FS::GetUserPath(Common::FS::PathType::LogDir) / "vkb_spv";
            std::error_code ec;
            std::filesystem::create_directories(dir, ec);
            if (FILE* f = std::fopen((dir / fmt::format("cs_{:08x}_{}.spv", v.info->pgm_hash, dumped.fetch_add(1))).string().c_str(), "wb")) {
                std::fwrite(spv.data(), sizeof(u32), spv.size(), f);
                std::fclose(f);
            }
        }
        if (Core::Vkb::FlatCensus::On()) { // note 77 census (debug)
            Core::Vkb::FlatCensus::Note(program, gnm, 0x28, v.async ? "cs_async" : "cs", v.info->pgm_hash);
        }
        v.windows = Core::Vkb::WriteWindow::Analyze(program, *v.info, v.program.num_thread_x.full);
        for (size_t i = 0; i < v.windows.size(); ++i) {
            if (const auto& w = v.windows[i]; w.valid) {
                LOG_INFO(Render_Vulkan, "vkb write window: shader {:#x} b{}: {}*wg + {}*lid + {}*cb[{}][{}] + [{}, {}] (local x {}){}", v.info->pgm_hash, i, w.a_wg, w.a_lid, w.k,
                         static_cast<s32>(w.cb_binding), w.cb_index, w.c_min, w.c_max, v.program.num_thread_x.full,
                         w.guarded ? fmt::format(", gid < {}", w.guard_immediate ? fmt::format("{}", w.guard_value) : fmt::format("cb[{}][{}]{}", w.guard_binding, w.guard_index, w.guard_signed ? " signed" : ""))
                                   : std::string{});
            }
        }
        if (!found) {
            Store::NoteBuild(params.hash, static_cast<u32>(VkbShader::HwStage::Compute));
            if (store_mode != Store::Mode::Off && Store::Keep(store_in, profile, *v.info, runtime, binding, spv, v.windows, NowNs() - translate_t0)) {
                recording.Take(store_in, *v.info, v.program.num_thread_x.full);
            }
        }
    }
    if (found && (store_mode != Store::Mode::Check || Store::Same(store_in, stored, *v.info, runtime, binding, spv, v.windows))) {
        v.info = std::move(stored.info);
        runtime = stored.runtime;
        binding = stored.end;
        spv = std::move(stored.spv);
        v.windows = std::move(stored.windows);
    }
    if (NativeCullOn() && std::ranges::find(WideLoopShaders, v.info->pgm_hash & 0xffffffffull) != WideLoopShaders.end()) {
        // section 35: patched after the store (the store keeps the plain translation)
        if (WidenGridLoop(spv)) {
            v.grid_x = WideGrid;
            c_native_cull_modules.fetch_add(1, std::memory_order_relaxed);
        } else {
            c_native_cull_failed.fetch_add(1, std::memory_order_relaxed);
            LOG_WARNING(Render_Vulkan, "vkb wide loop: shader {:#x} does not have the loop shape, left as it is", v.info->pgm_hash);
        }
    }
    if (WideCull2Patch() && (v.info->pgm_hash & 0xffffffffull) == WideLoopShader2) {
        if (WidenGridLoop(spv)) {
            v.wide2 = true;
            c_wide2_modules.fetch_add(1, std::memory_order_relaxed);
        } else {
            c_wide2_failed.fetch_add(1, std::memory_order_relaxed);
            LOG_WARNING(Render_Vulkan, "vkb wide loop 2: shader {:#x} does not have the loop shape, left as it is", v.info->pgm_hash);
        }
    }
    const vk::Device device = instance->GetDevice();
    // TLG_WET_GROUP=1 opts the known translations into GPU-side
    // force voting after shader store lookup. Do not change the stored code.
    static const bool vote=[]{
        const char* e=std::getenv("TLG_WET_GROUP");
        return e && e[0]=='1' && !e[1];
    }();
    const u32 wet_hash=static_cast<u32>(v.info->pgm_hash);
    const bool defer = igpu::Get().deferred_positions;
    if((vote || defer) && (wet_hash==0x08d09057 || wet_hash==0x3cc5f11c)) {
        const bool changed=Core::WetRule::GuardLoop(spv, defer);
        std::fprintf(stderr,"wet group %08x %s%s\n",wet_hash,changed?"enabled":"unrecognized",
                     changed && defer ? " deferred positions" : "");
    }
    if (igpu::Get().dry_alpha && wet_hash == 0xcdb2ad36) {
        const bool changed = Core::WetRule::DeferDryAlpha(spv);
        std::fprintf(stderr, "wet elapse %08x %s\n", wet_hash, changed ? "deferred dry alpha" : "unrecognized");
    }
    // TLG_IGPU_FEATHERS compacts only the force loop. Keep the shader store
    // and the update frequency independent of this iGPU setting.
    if (igpu::Get().feather_forces && wet_hash == 0xee29a0b1) {
        const auto group = instance->GetPhysicalDevice().getProperties2<vk::PhysicalDeviceProperties2,
            vk::PhysicalDeviceSubgroupProperties>().get<vk::PhysicalDeviceSubgroupProperties>();
        const bool compatible = (instance->IsSubgroupSize64Supported() || group.subgroupSize == 64) &&
            (group.supportedStages & vk::ShaderStageFlagBits::eCompute) &&
            (group.supportedOperations & vk::SubgroupFeatureFlagBits::eBallot);
        const bool changed = compatible && igpu::CompactFeatherForces(spv);
        std::fprintf(stderr, "iGPU feathers %s\n", changed ? "ordered forces" : "fallback");
    }
    Core::LightingOwn::ProgramSeen(static_cast<u32>(v.info->pgm_hash),spv);
    v.module = VkbVulkan::CompileSPV(spv, device);
    v.tap_module = Core::SceneCapture::KeepModule(spv);
    Core::Vkb::ShaderDump::Keep(v.async ? Core::Vkb::ShaderDump::Stage::AsyncCompute : Core::Vkb::ShaderDump::Stage::Compute, v.info->pgm_hash, spv, params.code); // note 89
    // our layout: the module's ABI (storage buffers, then images, then samplers; one push-descriptor set; the push data block)
    u32 index = 0;
    boost::container::small_vector<vk::DescriptorSetLayoutBinding, 32> bindings;
    for (const auto& b : v.info->buffers) {
        (void)b;
        bindings.push_back({.binding = index++, .descriptorType = vk::DescriptorType::eStorageBuffer, .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute});
    }
    for (const auto& image : v.info->images) {
        const u32 n = image.NumBindings(*v.info);
        v.multi_binding |= n != 1;
        bindings.push_back({.binding = index, .descriptorType = image.is_written ? vk::DescriptorType::eStorageImage : vk::DescriptorType::eSampledImage,
                            .descriptorCount = n, .stageFlags = vk::ShaderStageFlagBits::eCompute});
        index += n;
    }
    for (const auto& s : v.info->samplers) {
        (void)s;
        bindings.push_back({.binding = index++, .descriptorType = vk::DescriptorType::eSampler, .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute});
    }
    if (index >= instance->MaxPushDescriptors()) {
        c_too_many_bindings.fetch_add(1, std::memory_order_relaxed);
        c_failed.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    v.set_layout = device.createDescriptorSetLayout({.flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
                                                     .bindingCount = static_cast<u32>(bindings.size()), .pBindings = bindings.data()}).value;
    const vk::PushConstantRange push{.stageFlags = vk::ShaderStageFlagBits::eCompute, .offset = 0, .size = sizeof(VkbShader::PushData)};
    v.pipeline_layout = device.createPipelineLayout({.setLayoutCount = 1, .pSetLayouts = &v.set_layout, .pushConstantRangeCount = 1, .pPushConstantRanges = &push}).value;
    const vk::PipelineShaderStageRequiredSubgroupSizeCreateInfo subgroup{.requiredSubgroupSize = 64};
    const vk::ComputePipelineCreateInfo ci{
        .stage = {.pNext = instance->IsSubgroupSize64Supported() ? &subgroup : nullptr, .stage = vk::ShaderStageFlagBits::eCompute, .module = v.module, .pName = "main"},
        .layout = v.pipeline_layout,
    };
    const auto [result, pipeline] = device.createComputePipeline(VK_NULL_HANDLE, ci);
    if (result != vk::Result::eSuccess) {
        c_failed_pipeline.fetch_add(1, std::memory_order_relaxed);
        c_failed.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    v.pipeline = pipeline;
    // (ours is one group of 1,024 that counts places with subgroup ballots: the device must offer both to compute)
    static const bool ballots = [] {
        const auto p = instance->GetPhysicalDevice().getProperties2<vk::PhysicalDeviceProperties2, vk::PhysicalDeviceSubgroupProperties>().get<vk::PhysicalDeviceSubgroupProperties>();
        const auto l = instance->GetPhysicalDevice().getProperties().limits; // (and a group of 1,024, which the specification does not promise)
        return (p.supportedStages & vk::ShaderStageFlagBits::eCompute) && (p.supportedOperations & vk::SubgroupFeatureFlagBits::eBallot) &&
               l.maxComputeWorkGroupInvocations >= 1024 && l.maxComputeWorkGroupSize[0] >= 1024 && l.maxComputeSharedMemorySize >= 8192;
    }();
    if (SphereOn() && v.info->pgm_hash == WideLoopShader2 && !v.wide2 && !v.async &&
        v.info->buffers.size() == 6 && v.info->images.empty() && v.info->samplers.empty()) {
        // TLG_IGPU_SPHERE uses the same conservative device requirements as facing.
        const auto makeSphere = [&](std::span<const u32> words) {
            auto [status, module] = device.createShaderModule({.codeSize = words.size_bytes(), .pCode = words.data()});
            if (status != vk::Result::eSuccess) return;
            auto native = ci;
            native.stage.module = module;
            auto made = device.createComputePipeline({}, native);
            device.destroyShaderModule(module);
            if (made.result == vk::Result::eSuccess) {
                v.sphere = made.value;
                v.sphere_module = Core::SceneCapture::KeepModule(words);
            }
        };
        if (igpu::Get().sphere_ballot && ballots) makeSphere(M4_SPHERE_IGPU);
        if (igpu::Get().sphere_ballot)
            std::fprintf(stderr, "iGPU sphere %s\n", v.sphere ? "ballot 512" : "fallback");
        if (!v.sphere) makeSphere(M4_SPHERE);
    }
    if (FacingOn() && ballots && (v.info->pgm_hash & 0xffffffffull) == WideLoopShaders[0] && !v.async &&
        v.info->buffers.size() == 10 && v.info->images.empty() && v.info->samplers.empty()) {
        auto [status, module] = device.createShaderModule({.codeSize = sizeof(M4_FACING), .pCode = M4_FACING});
        if (status == vk::Result::eSuccess) {
            auto native = ci;
            native.stage.module = module;
            auto made = device.createComputePipeline({}, native);
            if (made.result == vk::Result::eSuccess) {
                v.facing = made.value;
                v.facing_module = Core::SceneCapture::KeepModule(M4_FACING);
            }
            static constexpr std::array<std::array<u32, 2>, 3> Every{{{2, 2}, {2, 4}, {3, 4}}}; // (camera, lamps)
            static constexpr std::array<vk::SpecializationMapEntry, 2> At{{{0, 0, 4}, {1, 4, 4}}};
            for (std::size_t i = 0; i < Every.size(); ++i) {
                const vk::SpecializationInfo special{.mapEntryCount = 2, .pMapEntries = At.data(), .dataSize = 8, .pData = Every[i].data()};
                native.stage.pSpecializationInfo = &special;
                if (auto few = device.createComputePipeline({}, native); few.result == vk::Result::eSuccess) v.fewer[i] = few.value;
            }
            device.destroyShaderModule(module);
        }
    }
    // the slot map: the same layout with a tag per slot, flattened by the shader's own table walker
    Core::NativeDraw::UserLayout tagged;
    BuildLayout(ctx, shader, v.async, true, tagged);
    const std::span<const u32> real_ud = v.info->user_data;
    v.info->user_data = std::span<const u32>{tagged.sgpr.data(), tagged.sgpr.size()};
    v.info->RefreshFlatBuf();
    const std::vector<u32> flat = v.info->flattened_ud_buf;
    v.info->user_data = real_ud;
    v.info->RefreshFlatBuf();
    for (const auto& b : v.info->buffers) {
        Source s = SourceOf(b.sharp_fetch, flat, b.IsSpecial(), b.post_op == VkbShader::SharpFetchPostOp::OffsetByProgramBase);
        if (s.cls == Source::Class::ProgramConstant) {
            const Core::NativeDesc::BufferDesc d = Core::NativeDesc::BufferDescOf(b.GetSharp(*v.info)); // the shader's own memory: the same for every dispatch
            s.address = d.address;
            s.size = d.size;
        }
        v.has_flat |= b.buffer_type == VkbShader::BufferType::Flatbuf;
        v.buffers.push_back(s);
        (s.cls == Source::Class::Slot ? c_buf_slot : s.cls == Source::Class::Special ? c_buf_special : s.cls == Source::Class::ProgramConstant ? c_buf_constant : c_buf_unmapped)
            .fetch_add(1, std::memory_order_relaxed);
    }
    for (const auto& image : v.info->images) {
        const Source s = SourceOf(image.sharp_fetch, flat, false, false);
        v.images.push_back(s);
        v.image_types.push_back(Core::Vkb::ModuleViewType(image.GetSharp(*v.info).GetHostViewType(image.is_array)));
        (s.cls == Source::Class::Slot ? c_img_slot : c_img_unmapped).fetch_add(1, std::memory_order_relaxed);
    }
    for (const auto& sampler : v.info->samplers) {
        const Source s = SourceOf(sampler.sharp_fetch, flat, false, false);
        v.samplers.push_back(s);
        (s.cls == Source::Class::Slot ? c_smp_slot : c_smp_unmapped).fetch_add(1, std::memory_order_relaxed);
    }
    v.ok = true;
    c_compiled.fetch_add(1, std::memory_order_relaxed);
    Core::Vkb::FrameNote(fmt::format("new compute variant: cs {:#x}{}", v.info ? v.info->pgm_hash : 0ull, v.async ? " async" : "")); // note 44
    c_compile_ns.fetch_add(NowNs() - t0, std::memory_order_relaxed);
}

/// The engine object in slot `slot` of the compute stage's table of `kind` (UserLayout tags: 1 resource, 2 sampler, 3 constant buffer, 4 unordered access)
u64 SlotObject(u64 ctx, u32 kind, u32 slot, bool async) {
    u64 table = 0, limit = 0;
    switch (kind) {
    case 1: table = async ? 0x1d18 : 0x1980, limit = async ? 32 : 128; break;
    case 2: table = async ? 0x2178 : 0x2000, limit = 16; break;
    case 3: table = async ? 0x21f8 : 0x500, limit = 16; break;
    case 4: table = async ? 0x2118 : 0x2098, limit = 8; break;
    default: return 0;
    }
    if (slot >= limit) {
        return 0;
    }
    const u64 object = Rd<u64>(ctx, table + slot * 8);
    return object != 0 && IsHeapPointer(object) && (object & 7) == 0 ? object : 0;
}

/// Binds and records one dispatch of a compiled variant into the frame stream (mutex held)
// Debug frame dump (ArmFrameDump, /vkb_dump_frame): the images of the dispatches of a window of graphics submissions, once each
struct FrameDumpState {
    std::mutex mutex;
    std::atomic<bool> armed{false};
    u64 from = 0, to = 0; ///< graphics submissions [from, to)
    u32 min_width = 0, max_images = 0, images = 0, dispatches = 0;
    std::unordered_set<u64> seen; ///< engine view ids already dumped
    std::string log;              ///< one line per dumped image, in order (written as log/vkb_image_dump/frame_dump.txt at the end)
};
FrameDumpState frame_dump;
void FrameDumpDispatch(u64 ctx, const Variant& v, std::vector<std::pair<u64, std::string>>& dump_views) {
    if (!frame_dump.armed.load(std::memory_order_relaxed)) [[likely]] {
        return;
    }
    std::scoped_lock lock{frame_dump.mutex};
    const u64 submit = Core::Vkb::GraphicsSubmits();
    if (submit < frame_dump.from) {
        return;
    }
    if (submit >= frame_dump.to || frame_dump.images >= frame_dump.max_images) {
        frame_dump.armed.store(false, std::memory_order_relaxed);
        const auto dir = Common::FS::GetUserPath(Common::FS::PathType::LogDir) / "vkb_image_dump";
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        if (FILE* f = std::fopen((dir / "frame_dump.txt").string().c_str(), "w")) {
            std::fputs(frame_dump.log.c_str(), f);
            std::fclose(f);
        }
        LOG_INFO(Render_Vulkan, "vkb frame dump: {} images from {} dispatches written", frame_dump.images, frame_dump.dispatches);
        return;
    }
    const u32 index = frame_dump.dispatches++;
    for (u32 i = 0; i < v.images.size() && frame_dump.images < frame_dump.max_images; ++i) {
        const Source& src = v.images[i];
        const u64 object = src.cls == Source::Class::Slot ? SlotObject(ctx, src.kind, src.slot, v.async) : 0;
        if (object == 0) {
            continue;
        }
        const u64 view_id = Rd<u64>(object, 0x10);
        u32 w = 0, h = 0, d = 1;
        u64 texture_id = 0;
        const bool written = v.info->images[i].is_written;
        // screen-sized images and every volume; a written one each time it is written (later writes into the lit image), a read one once
        if (!Core::Vkb::ViewExtent(view_id, w, h, &d, &texture_id) || (w < frame_dump.min_width && d <= 1) || (!frame_dump.seen.insert(view_id).second && !written)) {
            continue;
        }
        const std::string name = fmt::format("fd{:03}_d{:04}_cs{:08x}_i{}{}_v{}", frame_dump.images, index, v.info->pgm_hash, i, written ? "W" : "R", view_id);
        dump_views.push_back({view_id, name});
        std::string extra;
        if (d > 1 || h < 2160) { // a volume or a table (not a screen target): the engine's own copy (guest memory, in its PS4 layout) and its T#, to compare with ours
            Core::NativeDevice::Object view_object, texture;
            const bool view_known = Core::NativeDevice::Lookup(view_id, view_object), texture_known = Core::NativeDevice::Lookup(texture_id, texture);
            extra = fmt::format("  lookup view {} texture {} (id {}) address {:#x} bytes {} kind {} T# {:08x} {:08x} {:08x} {:08x} {:08x} {:08x} {:08x} {:08x}", view_known,
                                texture_known, texture_id, texture.address, texture.bytes, static_cast<u32>(texture.kind), view_object.tsharp[0], view_object.tsharp[1],
                                view_object.tsharp[2], view_object.tsharp[3], view_object.tsharp[4], view_object.tsharp[5], view_object.tsharp[6], view_object.tsharp[7]);
            if (texture_known && texture.address != 0 && texture.bytes != 0 && texture.bytes <= (256ull << 20)) {
                const auto dir = Common::FS::GetUserPath(Common::FS::PathType::LogDir) / "vkb_image_dump";
                std::error_code ec;
                std::filesystem::create_directories(dir, ec);
                if (FILE* f = std::fopen((dir / fmt::format("{}_guest_{:#x}_{}B.raw", name, texture.address, texture.bytes)).string().c_str(), "wb")) {
                    std::fwrite(reinterpret_cast<const void*>(texture.address), 1, texture.bytes, f);
                    std::fclose(f);
                }
                extra += "  guest copy written";
            }
        }
        frame_dump.log += fmt::format("{}  submit {}  dispatch {}  shader {:#010x}  image {} {}  {}{}\n", name, submit, index, v.info->pgm_hash, i, written ? "written" : "read",
                                      Core::Vkb::DescribeView(view_id), extra);
        ++frame_dump.images;
    }
}


/// Lantern census (debug, TLG_VKB_LANTERN_CENSUS=1): the four particle shaders tabnul's lantern change skips the waits between (0x1171c360, 0xa4f2ed2d, 0x82c47ba4,
/// 0x7a83ef95; note 38: data-indexed read-modify-write). For an exact rule (a wait only where two dispatches really touch the same entries) the CPU must be able to read
/// each dispatch's index data before it runs. Per (shader, binding): binds, written by the shader, kept on our device (the CPU's copy is stale), overlapping a range some
/// compute dispatch wrote earlier (GPU-written), CPU-readable (none of these). Plus a binary dump of the first dispatches (log/lantern_census.bin): per dispatch its
/// shader, groups, the first 128 dwords of its constant buffer 0 and every read-only binding that is CPU-readable (its first 64 KB), for an offline overlap check.
namespace {
constexpr std::array<u64, 4> LanternShaders{0x1171c360, 0xa4f2ed2d, 0x82c47ba4, 0x7a83ef95};
bool LanternCensusOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_LANTERN_CENSUS"); return e != nullptr && e[0] == '1'; }();
    return on;
}
struct LanternStat {
    u64 binds{}, written{}, on_device{}, gpu_written{}, cpu_readable{}, size_max{};
    u32 kind{}, slot{};
};
std::mutex lantern_mutex;
std::map<std::pair<u64, u32>, LanternStat> lantern_stats;
struct WrittenRange {
    u64 begin, end, submit;
};
std::vector<WrittenRange> lantern_written; ///< ranges compute dispatches wrote (any shader), newest last, kept 8 submits
u64 lantern_dispatches = 0, lantern_dumped = 0, lantern_bytes = 0;
std::set<std::pair<u64, u64>> lantern_snaps; ///< (submit, address) already written
std::vector<std::pair<u64, u64>> lantern_state; ///< the ranges the lantern shaders write (their particle state)
std::map<std::string, u64> lantern_readers; ///< other shaders that read those ranges: 'cs <hash> b<binding>' / 'draw vs <hash> ps <hash> s<stage> slot <n>'
u64 lantern_hit_base = 0; ///< the state range the last hit fell in
bool LanternStateHit(u64 address, u64 size) {
    for (const auto& [b, e] : lantern_state) {
        if (b < address + size && address < e) {
            lantern_hit_base = b;
            return true;
        }
    }
    return false;
}
std::FILE* lantern_file = nullptr;
void LanternNote(u64 hash, const Variant& v, const boost::container::small_vector<std::pair<u64, u64>, 16>& guest_of, u32 x, u32 y, u32 z) {
    const u64 submit = Core::Vkb::GraphicsSubmits();
    const bool lantern = std::find(LanternShaders.begin(), LanternShaders.end(), hash) != LanternShaders.end();
    std::scoped_lock lock{lantern_mutex};
    // every dispatch's written ranges (the GPU-written check)
    while (!lantern_written.empty() && lantern_written.front().submit + 8 < submit) {
        lantern_written.erase(lantern_written.begin());
    }
    if (lantern_written.size() > 200000) {
        lantern_written.erase(lantern_written.begin(), lantern_written.begin() + 100000);
    }
    if (!lantern) {
        for (u32 i = 0; i < guest_of.size() && i < v.info->buffers.size(); ++i) {
            if (v.info->buffers[i].is_written && guest_of[i].first != 0) {
                lantern_written.push_back({guest_of[i].first, guest_of[i].first + guest_of[i].second, submit});
            }
            if (guest_of[i].first != 0 && LanternStateHit(guest_of[i].first, guest_of[i].second)) {
                ++lantern_readers[fmt::format("cs {:#x} b{}{} reads {:#x}+{:#x} (state {:#x})", hash, i, v.info->buffers[i].is_written ? " W" : "", guest_of[i].first, guest_of[i].second, lantern_hit_base)];
            }
        }
        return;
    }
    ++lantern_dispatches;
    const bool dump = lantern_dumped < 40000;
    if (dump && lantern_file == nullptr) {
        const auto path = Common::FS::GetUserPath(Common::FS::PathType::LogDir) / "lantern_census.bin";
        lantern_file = std::fopen(path.string().c_str(), "wb");
    }
    std::vector<u8> record;
    const auto put = [&](const void* p, size_t n) { record.insert(record.end(), static_cast<const u8*>(p), static_cast<const u8*>(p) + n); };
    if (dump) {
        const u32 magic = 0x4c414e54; // 'LANT'
        put(&magic, 4);
        put(&submit, 8);
        put(&hash, 8);
        put(&x, 4), put(&y, 4), put(&z, 4);
    }
    u32 cb0_binding = ~0u;
    for (u32 i = 0; i < v.buffers.size() && i < guest_of.size() && i < v.info->buffers.size(); ++i) {
        const Source& src = v.buffers[i];
        const bool written = v.info->buffers[i].is_written;
        const u64 address = guest_of[i].first, size = guest_of[i].second;
        LanternStat& s = lantern_stats[{hash, i}];
        s.kind = src.cls == Source::Class::Slot ? src.kind : 100 + static_cast<u32>(src.cls);
        s.slot = src.slot;
        ++s.binds;
        s.size_max = std::max(s.size_max, size);
        if (src.cls == Source::Class::Slot && src.kind == 3 && src.slot == 0) {
            cb0_binding = i;
        }
        if (written) {
            ++s.written;
        }
        bool on_device = false, gpu_written = false;
        if (address != 0 && size != 0) {
            on_device = Core::Vkb::BufferOnDevice(address, size);
            for (const WrittenRange& r : lantern_written) {
                if (r.begin < address + size && address < r.end) {
                    gpu_written = true;
                    break;
                }
            }
        }
        s.on_device += on_device ? 1 : 0;
        s.gpu_written += gpu_written ? 1 : 0;
        const bool readable = !written && !on_device && !gpu_written && address != 0 && size != 0;
        s.cpu_readable += readable ? 1 : 0;
        if (written && address != 0) {
            lantern_written.push_back({address, address + size, submit});
            if (std::find(lantern_state.begin(), lantern_state.end(), std::pair<u64, u64>{address, address + size}) == lantern_state.end()) {
                lantern_state.push_back({address, address + size});
            }
        }
    }
    if (dump) {
        std::array<u32, 128> cb0{};
        if (cb0_binding == ~0u && !guest_of.empty() && guest_of[0].first != 0 && guest_of[0].second <= 4096) {
            cb0_binding = 0;
        }
        if (cb0_binding != ~0u && guest_of[cb0_binding].first != 0) {
            const u64 n = std::min<u64>(guest_of[cb0_binding].second, sizeof(cb0));
            std::memcpy(cb0.data(), reinterpret_cast<const void*>(guest_of[cb0_binding].first), n);
        }
        put(cb0.data(), sizeof(cb0));
        u32 count = 0;
        for (u32 i = 0; i < guest_of.size() && i < v.info->buffers.size(); ++i) {
            count += i != cb0_binding && guest_of[i].first != 0 ? 1 : 0;
        }
        put(&count, 4);
        for (u32 i = 0; i < guest_of.size() && i < v.info->buffers.size(); ++i) {
            if (i == cb0_binding || guest_of[i].first == 0) {
                continue;
            }
            const u64 address = guest_of[i].first, size = guest_of[i].second;
            const u32 written = v.info->buffers[i].is_written ? 1 : 0;
            const u32 device = Core::Vkb::BufferOnDevice(address, size) ? (Core::Vkb::BufferGpuWrites(address, size) ? 1u : 2u) : 0u;
            put(&i, 4), put(&address, 8), put(&size, 8), put(&written, 4), put(&device, 4);
            // a CPU-readable buffer's bytes once per submission (up to 8 MB; the file stops at 768 MB)
            if (!written && device != 1 && lantern_snaps.insert({submit, address}).second && lantern_bytes < (768ull << 20)) {
                const u32 bytes = static_cast<u32>(std::min<u64>(size, 8ull << 20));
                std::vector<u8> snap;
                const u32 smagic = 0x534e4150; // 'SNAP'
                snap.insert(snap.end(), reinterpret_cast<const u8*>(&smagic), reinterpret_cast<const u8*>(&smagic) + 4);
                snap.insert(snap.end(), reinterpret_cast<const u8*>(&submit), reinterpret_cast<const u8*>(&submit) + 8);
                snap.insert(snap.end(), reinterpret_cast<const u8*>(&address), reinterpret_cast<const u8*>(&address) + 8);
                snap.insert(snap.end(), reinterpret_cast<const u8*>(&bytes), reinterpret_cast<const u8*>(&bytes) + 4);
                snap.insert(snap.end(), reinterpret_cast<const u8*>(address), reinterpret_cast<const u8*>(address) + bytes);
                if (lantern_file != nullptr) {
                    std::fwrite(snap.data(), 1, snap.size(), lantern_file);
                }
                lantern_bytes += snap.size();
            }
        }
        if (lantern_file != nullptr) {
            std::fwrite(record.data(), 1, record.size(), lantern_file);
            if (++lantern_dumped % 500 == 0 || lantern_dumped == 40000) {
                std::fflush(lantern_file);
            }
        }
    }
    if (lantern_dispatches % 3000 == 1) {
        std::string text;
        for (const auto& [key, s] : lantern_stats) {
            text += fmt::format(" | {:#x} b{} k{} s{}: binds {} written {} device {} gpu_written {} cpu_readable {} max {}B", key.first, key.second, s.kind, s.slot, s.binds,
                                s.written, s.on_device, s.gpu_written, s.cpu_readable, s.size_max);
        }
        for (const auto& [name, n] : lantern_readers) {
            text += fmt::format(" || reader {}: {}", name, n);
        }
        LOG_WARNING(Render_Vulkan, "lantern census: {} dispatches, {} dumped{}", lantern_dispatches, lantern_dumped, text);
    }
}
} // namespace
/// Lantern census: a draw's buffer view reads the lantern shaders' particle state (called by the graphics side)
void LanternDrawReadImpl(u64 address, u64 size, u64 vs_hash, u64 ps_hash, u32 stage, u32 slot) {
    std::scoped_lock lock{lantern_mutex};
    if (LanternStateHit(address, size)) {
        ++lantern_readers[fmt::format("draw vs {:#x} ps {:#x} s{} slot {} reads {:#x}+{:#x} (state {:#x})", vs_hash, ps_hash, stage, slot, address, size, lantern_hit_base)];
    }
}
/// C8f: a dispatch's inputs as Submit reads them. A captured dispatch carries only its context, shader and groups: Submit reads every slot object, the flat user
/// data and the GDS words from the context at the points the old Record body read them (the same reads in the same order). A native dispatch carries the
/// objects decoded from its description (per Source of the variant), its owned constant bytes, its counter starts and its flat user data.
struct Decoded {
    u64 ctx{};              ///< a captured dispatch's device context; 0: native
    u64 shader{};
    bool async{};
    u32 x{}, y{}, z{};
    u64 indirect_address{}; ///< 0: direct
    boost::container::small_vector<u64, 16> buffers, images, samplers; ///< native: per Source, the engine object (0: not a slot)
    boost::container::small_vector<std::span<const u8>, 16> owned;     ///< native: per buffer Source, owned constant bytes (empty: none)
    boost::container::small_vector<std::pair<u64, u32>, 4> gds_inits; ///< native: (GDS offset, start value)
    u32 gds_base{};                                                    ///< native: the description's counter base
    const Core::NativeDraw::UserLayout* flat{};                        ///< native: the flat user data built from the description (null: none)
    const DispatchDesc* native{};                                      ///< native: the description (spans and lookups point into it)
    u32 engine_cbs{};
    void Reset() {
        ctx = shader = 0, async = false, x = y = z = 0, indirect_address = 0;
        buffers.clear(), images.clear(), samplers.clear(), owned.clear(), gds_inits.clear();
        gds_base = 0, flat = nullptr, native = nullptr, engine_cbs = 0;
    }
};
thread_local Decoded t_decoded, t_probe;
thread_local Core::C8::PassRecord* t_reference_sink = nullptr;
thread_local bool t_reference_async = false; ///< the sink takes the async context's captured dispatches (else the device context's)
std::atomic<u64> c_native_dispatches{0}, c_native_submit_failed{0}, c_native_owned_bytes{0}, c_native_engine_constants{0}, c_native_flat_built{0},
    c_native_reference_records{0}, c_native_async_dispatches{0};
/// The engine object of Source `src` (entry `index` of the decoded list `list`): from the context as the old body read it, or the decoded one
inline u64 ObjectOf(const Decoded& d, const Variant& v, const boost::container::small_vector<u64, 16>& list, u32 index, const Source& src) {
    return d.ctx != 0 ? SlotObject(d.ctx, src.kind, src.slot, v.async) : index < list.size() ? list[index] : 0;
}
std::atomic<u64> c_native_injected{0}; ///< C8 rev. 3: dispatches dropped by the TLG_C8_INJECT_DROP hook
std::array<std::atomic<u64>, static_cast<size_t>(DispatchDrop::Count)> c_native_drop_by{}; ///< C8 rev. 3: native dispatches dropped, by Submit exit
thread_local DispatchDrop t_dispatch_drop = DispatchDrop::None; ///< C8 rev. 3: Submit's failing exit on this thread (set only at a failure)
/// C8f: the old body of Record: resolves and enqueues the dispatch (captured or native). False: dropped (each reason counted as before).
bool Submit(const Decoded& d, Variant& v) {
    const u64 ctx = d.ctx, shader = d.shader;
    u32 x = d.x, y = d.y, z = d.z;
    const u64 indirect_address = d.indirect_address;
    Core::TestDelay::XtickTag(v.info != nullptr ? v.info->pgm_hash : shader); // stage 2 cross-tick probe: reads below belong to this program
    if (v.grid_x != 0 && indirect_address == 0 && x == 1 && y == 1 && z == 1) {
        x = v.grid_x;
        c_native_cull_dispatches.fetch_add(1, std::memory_order_relaxed);
    }
    if (v.wide2 && indirect_address == 0 && x == 1 && y == 1 && z == 1 && Core::TestDelay::WideCull2()) {
        x = WideGrid;
        c_wide2_dispatches.fetch_add(1, std::memory_order_relaxed);
    }
    if (Core::Vkb::FillReadersOn() || Core::Vkb::R3dTraceSize() != 0) {
        Core::Vkb::CensusTag((1ull << 63) | shader); // note 49 census: compute, the engine's shader id
    }
    if (v.multi_binding) {
        c_skip_multi_binding.fetch_add(1, std::memory_order_relaxed);
        t_dispatch_drop = DispatchDrop::MultiBinding;
        return false;
    }
    const u64 t0 = DispatchTimesOn() ? NowNs() : 0; // note 60: no clock reads per dispatch with the timers off
    const u64 alignment = instance->StorageMinAlignment();
    VkbShader::PushData push{};
    TlgSettings::LeafAoLive(push.xoffset, push.yoffset); // the leaf ambient occlusion pass reads them (PushData::LeafAoStrengthIndex/RadiusIndex)
    boost::container::small_vector<vk::DescriptorBufferInfo, 16> buffer_infos;
    boost::container::small_vector<vk::DescriptorImageInfo, 16> image_infos;
    boost::container::small_vector<vk::WriteDescriptorSet, 32> writes;
    const vk::CommandBuffer cmd{}; // V4g: resolved here; its commands are recorded by the recording thread (the job below)
    boost::container::small_vector<Stream::Use, 32> uses; // V4d: what the dispatch reads and writes
    boost::container::small_vector<std::pair<u64, u32>, 4> gds_inits; // GDS offset, start value
    boost::container::small_vector<u8, 16> stageable; // V4h: per buffer binding, read only in place
    // buffers: the engine objects' live ranges, ours in device memory for a buffer the GPU writes (V2f), else where they are in guest memory; the remainder of the offset below
    // the storage alignment goes through the push data
    // R5 (note 38): per binding, its guest range and its entry in `uses` (the written range is narrowed below when the shader proves a write window)
    boost::container::small_vector<std::pair<u64, u64>, 16> guest_of(v.buffers.size(), {0, 0});
    boost::container::small_vector<u32, 16> use_of(v.buffers.size(), ~0u);
    // Keep the address of the dispatch's actual constants until its job
    // is enqueued. R7 can already have made a private copy at this point.
    const u8* published_cb=nullptr;
    const bool observe=CoordTrace::WatchProducers() && CurrentQueue()==GraphicsQueue;
    if (observe) TrackContents();
    Core::Vkb::DispatchWrites announced; // (exp-shadow-scene S9: until the job below is in the stream)
    const auto bind_window = [&](u32 index, u64 address, u64 size, const Core::Vkb::BufferWindow& w) {
        if (v.info->buffers[index].is_written) {
            announced.Add(address, size);
        }
        if (index < guest_of.size()) {
            guest_of[index] = {address, size};
            use_of[index] = static_cast<u32>(uses.size());
        }
        const u64 aligned = w.offset & ~(alignment - 1);
        push.buf_offsets[index] = static_cast<u8>(w.offset - aligned);
        buffer_infos.push_back({w.buffer, aligned, size + (w.offset - aligned)});
        stageable.resize(buffer_infos.size());
        stageable.back() = !w.device && !v.info->buffers[index].is_written ? 1 : 0;
        uses.push_back(Stream::BufferUse(w.buffer, w.offset, size, v.info->buffers[index].is_written));
        Core::Vkb::NoteBind(0, w, size, v.info->buffers[index].is_written);
        if (Core::Vkb::R3dTraceSize() != 0 && size == Core::Vkb::R3dTraceSize()) { // debug R3d trace: the traced buffer bound to a compute shader
            static std::mutex last_mutex;
            static std::map<std::pair<u64, u32>, std::pair<u64, u64>> last; // (shader, binding) -> (address, binds)
            bool changed = false;
            u64 count = 0;
            {
                std::scoped_lock lock{last_mutex};
                auto& [a, c] = last[{shader, index}];
                changed = a != address;
                a = address;
                count = ++c;
            }
            if (changed || count % 10 == 0) {
                LOG_WARNING(Render_Vulkan, "vkb R3d trace: compute {:#x} binding {} at {:#x} ({} bytes): written {}, device copy {}, bind #{} submit {}", shader, index, address, size,
                            v.info->buffers[index].is_written, w.device, count, Core::Vkb::GraphicsSubmits());
            }
            // the input's device copy as the dispatch sees it, at a few of its binds after a first-bind copy (its 3rd, 30th and 300th bind of that buffer)
            static std::unordered_map<u64, u32> binds_of;
            static std::mutex binds_mutex;
            u32 n = 0;
            {
                std::scoped_lock lock{binds_mutex};
                n = ++binds_of[address];
            }
            static const bool dump_on = [] { const char* e = std::getenv("TLG_VKB_R3D_DUMP"); return e != nullptr && e[0] == '1'; }();
            if (dump_on && !v.info->buffers[index].is_written && w.device && (n == 3 || n == 30 || n == 300)) {
                const Core::Vkb::BufferWindow dw = w;
                const u64 bytes = size, at = address, submit = Core::Vkb::GraphicsSubmits();
                Stream::Defer(Stream::Work::Other, [dw, bytes, at, n, submit](vk::CommandBuffer cmd) {
                    Core::Vkb::DumpBuffer(cmd, dw.buffer, dw.offset, bytes, fmt::format("r3d/{:x}_s{}_dev_bind{}", at, submit, n));
                });
            }
        }
        return true;
    };
    const auto bind_range = [&](u32 index, u64 address, u64 size) {
        Core::Vkb::BufferWindow w;
        return Core::Vkb::FindBuffer(address, size, w) && bind_window(index, address, size, w);
    };
    // R7 (note 56): a constant buffer renamed outside the frame ring: its bytes copied now, at the dispatch
    const auto copy_at_dispatch = [&](u32 index, u64 address, u64 size) {
        Core::TestDelay::TwinRead(4, address, size); // stage 2 census: R7 copy at the dispatch
        const Stream::Slice slice = Stream::HostRing(size, alignment);
        std::memcpy(slice.data, reinterpret_cast<const void*>(address), size);
        if(index==0)published_cb=static_cast<const u8*>(slice.data);
        if (index < guest_of.size()) {
            guest_of[index] = {address, size};
        }
        push.buf_offsets[index] = 0;
        buffer_infos.push_back({slice.buffer, slice.offset, size});
        stageable.resize(buffer_infos.size());
        stageable.back() = 0;
        return true;
    };
    // R7 (note 56): a slot's buffer by its engine object (constant buffer: where the engine renamed it; buffer view and buffer UAV: their buffer, whole, from offset 0)
    const auto bind_object = [&](u32 index, const Source& src) {
        if (const std::span<const u8> own = index < d.owned.size() ? d.owned[index] : std::span<const u8>{}; !own.empty()) {
            // C8f: a native dispatch's own constant bytes, copied now into the host ring (pinned by the job enqueued next, D24); no guest read, no use. guest_of
            // points at the caller's bytes, so the lantern footprint and the write windows read the same words as for a captured dispatch (here, synchronously).
            const Stream::Slice slice = Stream::HostRing(own.size(), alignment);
            std::memcpy(slice.data, own.data(), own.size());
            if(index==0)published_cb=static_cast<const u8*>(slice.data);
            if (index < guest_of.size()) {
                guest_of[index] = {reinterpret_cast<u64>(own.data()), own.size()};
            }
            push.buf_offsets[index] = 0;
            buffer_infos.push_back({slice.buffer, slice.offset, own.size()});
            stageable.resize(buffer_infos.size());
            stageable.back() = 0;
            c_native_owned_bytes.fetch_add(own.size(), std::memory_order_relaxed);
            return true;
        }
        const u64 object = ObjectOf(d, v, d.buffers, index, src);
        if (object == 0) {
            return false;
        }
        Core::Vkb::BufferWindow w;
        if (src.kind == 3) {
            const u64 address = static_cast<u64>(Rd<u32>(object, 0x60)) | static_cast<u64>(Rd<u32>(object, 0x64) & 0xffu) << 32;
            const u64 size = Rd<u32>(object, 0x180);
            if (address == 0 || size == 0) {
                return false;
            }
            if (Core::Vkb::ConstantInRing(address, size, w)) {
                if(index==0)published_cb=reinterpret_cast<const u8*>(address);
                Core::TestDelay::TwinRead(7, address, size); // stage 2 census: compute frame-ring constants
                return bind_window(index, address, size, w);
            }
            if (!v.info->buffers[index].is_written && size <= 65536 && !Core::Vkb::R7NoCopy()) {
                Core::Vkb::NoteConstantCopied();
                return copy_at_dispatch(index, address, size);
            }
            Core::TestDelay::TwinRead(8, address, size); // stage 2 census: compute constants bound in place
            return bind_range(index, address, size);
        }
        const bool view = (src.kind == 1 && (Rd<u32>(object, 0x44) == 1 || Rd<u32>(object, 0x44) == 0xb)) || (src.kind == 4 && Rd<u32>(object, 0x44) == 1);
        const u64 buffer = view ? Rd<u64>(object, 0x30) : 0;
        const u64 bytes = buffer != 0 ? Rd<u32>(buffer, 0x180) : 0;
        u64 offset = 0, size = bytes; // api-contract.md V4 / review A6: the view's own range of its buffer (SRV kind 1, UAV kind 4)
        Core::Vkb::ViewRange(object, src.kind == 1, buffer, bytes, offset, size);
        if (bytes != 0 && src.kind == 1 && !v.info->buffers[index].is_written) {
            Core::TestDelay::TwinRead(9, Rd<u64>(buffer, 0x30) + offset, size); // stage 2 census: compute read-only buffer view
        }
        const bool bound = bytes != 0 && Core::Vkb::BufferOfObject(buffer, offset, size, w) && bind_window(index, Rd<u64>(buffer, 0x30) + offset, size, w);
        if (bound && v.async && v.info->buffers[index].is_written && Core::QueryTrace::On()) {
            Core::QueryTrace::NoteSkinOutput(buffer, Rd<u64>(buffer, 0x30), offset, size);
        }
        return bound;
    };
    for (u32 i = 0; i < v.buffers.size(); ++i) {
        const Source& src = v.buffers[i];
        const auto& desc = v.info->buffers[i];
        bool ok = false;
        if (src.cls == Source::Class::Slot) {
            ok = bind_object(i, src);
        } else if (src.cls == Source::Class::ProgramConstant) {
            ok = src.size != 0 && bind_range(i, src.address, src.size);
        } else if (src.cls == Source::Class::Special) {
            switch (desc.buffer_type) {
            case VkbShader::BufferType::GdsBuffer:
                buffer_infos.push_back({Stream::GdsBuffer(), 0, VK_WHOLE_SIZE});
                uses.push_back(Stream::BufferUse(Stream::GdsBuffer(), 0, VK_WHOLE_SIZE, desc.is_written));
                ok = true;
                break;
            case VkbShader::BufferType::Flatbuf: {
                // RESIDUAL (stated in the plan's notes): the flat user data is the shader's own table walk over descriptor words, rebuilt from the engine objects per dispatch
                // (C8f: a native dispatch's was built from its description by DecodeFromDesc)
                const Core::NativeDraw::UserLayout* layout = &v.live;
                if (ctx != 0) {
                    BuildLayout(ctx, shader, v.async, false, v.live);
                } else if ((layout = d.flat) == nullptr) {
                    c_skip_special.fetch_add(1, std::memory_order_relaxed);
                    t_dispatch_drop = DispatchDrop::Special;
                    return false;
                }
                v.info->user_data = std::span<const u32>{layout->sgpr.data(), layout->sgpr.size()};
                v.info->RefreshFlatBuf();
                const u64 bytes = std::max<u64>(v.info->flattened_ud_buf.size() * sizeof(u32), 16);
                const Stream::Slice slice = Stream::HostRing(bytes, alignment);
                std::memset(slice.data, 0, bytes);
                std::memcpy(slice.data, v.info->flattened_ud_buf.data(), v.info->flattened_ud_buf.size() * sizeof(u32));
                buffer_infos.push_back({slice.buffer, slice.offset, bytes});
                c_flat_rebuilt.fetch_add(1, std::memory_order_relaxed);
                ok = true;
                break;
            }
            case VkbShader::BufferType::SharedMemory: {
                const u64 groups = indirect_address != 0 ? 0 : static_cast<u64>(x) * y * z;
                const u64 bytes = static_cast<u64>(v.program.SharedMemSize()) * groups;
                if (bytes == 0 || bytes > (8ull << 20)) {
                    c_skip_shared_memory.fetch_add(1, std::memory_order_relaxed);
                    t_dispatch_drop = DispatchDrop::SharedMemory;
                    return false;
                }
                const Stream::Slice slice = Stream::HostRing(bytes, alignment);
                std::memset(slice.data, 0, bytes);
                buffer_infos.push_back({slice.buffer, slice.offset, bytes});
                ok = true;
                break;
            }
            default:
                c_skip_special.fetch_add(1, std::memory_order_relaxed);
                t_dispatch_drop = DispatchDrop::Special;
                return false;
            }
        }
        if (!ok) {
            c_skip_buffer.fetch_add(1, std::memory_order_relaxed);
            t_dispatch_drop = DispatchDrop::Buffer;
            return false;
        }
    }
    if (LanternCensusOn() && v.info) {
        LanternNote(v.info->pgm_hash, v, guest_of, x, y, z);
    }
    // lantern waits, exact rule: the records this dispatch processes (constant buffer binding 0: count at dword 104, first at 106; thread i takes record first + i while
    // i < count) and the particle slot each names (binding 1, the CPU-written emitter records of 60 dwords: slot at dword 6); all four shaders have this layout
    Stream::LanternFootprint lantern{};
    frame_passes::ParticleBatch particle_batch{};
    if (v.info && Stream::IsLanternShader(v.info->pgm_hash) && guest_of.size() >= 2 && v.buffers.size() >= 2 && v.buffers[0].cls == Source::Class::Slot && v.buffers[0].kind == 3 &&
        v.buffers[1].cls == Source::Class::Slot && v.buffers[1].kind == 1 && guest_of[0].first != 0 && guest_of[0].second >= 107 * 4 && guest_of[1].first != 0 && indirect_address == 0) {
        // The wait analysis has a small slot budget. Keep the two input
        // words even when that analysis must conservatively retain a wait.
        particle_batch = frame_passes::ParticleBatch::Read({reinterpret_cast<const std::uint8_t*>(guest_of[0].first), guest_of[0].second});
        const auto [count, first] = particle_batch;
        const u32 n = count; // (every record the guard lets through: a superset of what the threads reach, so the footprint is never too small)
        bool ok = n <= 4096 && (static_cast<u64>(first) + n) * 240 <= guest_of[1].second;
        for (u32 g = 0; ok && g < n; ++g) {
            const u32 slot = *reinterpret_cast<const u32*>(guest_of[1].first + (static_cast<u64>(first + g) * 60 + 6) * 4);
            if (slot == 0) {
                continue;
            }
            if (lantern.slot_count == lantern.slots.size()) {
                ok = false; // more slots than the footprint holds: keep the wait
                break;
            }
            lantern.slots[lantern.slot_count++] = slot;
        }
        lantern.known = ok;
        lantern.record_begin = first, lantern.record_end = first + n;
    }
    if (WriteWindowsOn() && !v.windows.empty()) {
        const auto read_cb = [&](u32 binding, u32 index, u64& out) {
            if (binding >= guest_of.size() || guest_of[binding].first == 0 || (static_cast<u64>(index) + 1) * 4 > guest_of[binding].second) {
                return false;
            }
            out = *reinterpret_cast<const u32*>(guest_of[binding].first + static_cast<u64>(index) * 4);
            return true;
        };
        for (u32 i = 0; i < v.windows.size() && i < use_of.size(); ++i) {
            if (!v.windows[i].valid || use_of[i] == ~0u || use_of[i] >= uses.size()) {
                continue;
            }
            Stream::Use& u = uses[use_of[i]];
            const u64 misalign = u.begin - (u.begin & ~(alignment - 1));
            u64 lo = 0, hi = 0;
            if ((misalign & 3) != 0 || u.end == ~0ull ||
                !Core::Vkb::WriteWindow::Evaluate(v.windows[i], v.program.num_thread_x.full, indirect_address != 0 ? 0u : x, read_cb, lo, hi)) {
                c_window_whole.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            const u64 size = u.end - u.begin;
            const u64 b = std::min(lo * 4, size), e = std::min(hi * 4, size);
            u.end = u.begin + e;
            u.begin = u.begin + std::min(b, e);
            c_window_narrowed.fetch_add(1, std::memory_order_relaxed);
            if (u.begin == u.end) {
                c_window_empty.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
    if (Core::PoseBlend::On()) [[unlikely]] {
        u64 written = 0;
        for (size_t i = 0; i < v.info->buffers.size() && i < 64; ++i) written |= u64{v.info->buffers[i].is_written} << i;
        Core::PoseBlend::NoteDispatch(v.info->pgm_hash, {guest_of.data(), std::min<size_t>(guest_of.size(), v.info->buffers.size())}, written);
    }
    const size_t image_start=uses.size();
    std::vector<ContentAsk> observed;
    if (observe) {
        observed.resize(image_start+v.images.size()+(indirect_address!=0));
        for (size_t i=0;i<use_of.size();++i) {
            if (use_of[i]<image_start && !uses[use_of[i]].write)
                observed[use_of[i]]={guest_of[i].first,guest_of[i].second};
        }
        if (indirect_address) observed.back()={indirect_address,12};
    }
    // images: our view of the engine view in the slot (its image in the general layout)
    for (u32 i = 0; i < v.images.size(); ++i) {
        const Source& src = v.images[i];
        const u64 object = src.cls == Source::Class::Slot ? ObjectOf(d, v, d.images, i, src) : 0;
        vk::ImageView view{};
        vk::Image image{};
        const u64 view_id=object ? Rd<u64>(object,0x10) : 0;
        if (observe) observed[image_start+i].view=view_id;
        if (object == 0 || !Core::Vkb::ViewForCompute(view_id, v.image_types[i], cmd, view, &image)) {
            c_skip_image.fetch_add(1, std::memory_order_relaxed);
            t_dispatch_drop = DispatchDrop::Image;
            return false;
        }
        image_infos.push_back({{}, view, vk::ImageLayout::eGeneral});
        uses.push_back(Stream::ImageUse(image, v.info->images[i].is_written));
    }
    // samplers: ours from the engine sampler's description
    boost::container::small_vector<vk::DescriptorImageInfo, 8> sampler_infos;
    const Core::Vkb::Aa::SamplerLook look = Core::Vkb::Aa::LookFor(0); // issue 42: compute gets the anisotropy setting, never the scene bias (their rule)
    for (u32 si = 0; si < v.samplers.size(); ++si) {
        const Source& src = v.samplers[si];
        const u64 object = src.cls == Source::Class::Slot ? ObjectOf(d, v, d.samplers, si, src) : 0;
        const bool compare = si < v.info->samplers.size() && v.info->samplers[si].is_depth;
        const Core::Vkb::Aa::SamplerLook own = Core::Vkb::Aa::ForSampler(look, compare);
        const vk::Sampler sampler = object != 0 ? Core::Vkb::SamplerFor(object, compare, own.bias_q, own.aniso) : vk::Sampler{};
        if (!sampler) {
            c_skip_sampler.fetch_add(1, std::memory_order_relaxed);
            t_dispatch_drop = DispatchDrop::Sampler;
            return false;
        }
        sampler_infos.push_back({sampler, {}, vk::ImageLayout::eUndefined});
    }
    vk::Buffer args_buffer{};
    u64 args_offset = 0;
    if (indirect_address != 0) {
        Core::Vkb::BufferWindow w;
        if (!Core::Vkb::FindBuffer(indirect_address, 12, w) || (w.offset & 3) != 0) {
            c_skip_indirect_args.fetch_add(1, std::memory_order_relaxed);
            t_dispatch_drop = DispatchDrop::IndirectArgs;
            return false;
        }
        args_buffer = w.buffer, args_offset = w.offset;
        uses.push_back(Stream::BufferUse(w.buffer, w.offset, 12, false));
    }
    boost::container::small_vector<vk::DescriptorType, 16> image_types;
    for (u32 i = 0; i < image_infos.size(); ++i) {
        image_types.push_back(v.info->images[i].is_written ? vk::DescriptorType::eStorageImage : vk::DescriptorType::eSampledImage);
    }
    // append / consume counters that start at a value: our GDS gets it in front of the dispatch (the engine's DMA packet on the console). Both contexts do it:
    // the async one (PrepareDispatch 0246f8e0: GDS base ctx + 0x22f8, UAVs + 0x2118, initial counts + 0x2158, cleared to -1 once written) and the device context
    // (api-contract.md W7, FUN_0247dad0: GDS base ctx + 0x130b8, UAVs + 0x2098, initial counts + 0x20d8, written before every dispatch until the UAVs are set again)
    if (ctx == 0) { // C8f: a native dispatch's counter starts, filtered by DecodeFromDesc as below
        gds_inits.assign(d.gds_inits.begin(), d.gds_inits.end());
        c_gds_inits.fetch_add(gds_inits.size(), std::memory_order_relaxed);
    } else {
        const u64 shader_obj = shader;
        const u32 counter_base = Rd<u32>(ctx, v.async ? 0x22f8 : 0x130b8);
        const u64 uavs = v.async ? 0x2118 : 0x2098, inits = v.async ? 0x2158 : 0x20d8;
        for (u32 mask = Rd<u32>(shader_obj, 0x100), index = 0; mask != 0 && index < 8; mask >>= 1, ++index) {
            if ((mask & 1) == 0) {
                continue;
            }
            const u64 view = Rd<u64>(ctx, uavs + index * 8);
            if (view == 0 || !IsHeapPointer(view) || Rd<u32>(view, 0x44) != 1 || (Rd<u8>(view, 0x50) & 2) == 0) {
                continue;
            }
            if (const u32 init = Rd<u32>(ctx, inits + index * 4); init != 0xffffffffu && counter_base + index * 4ull + 4 <= (64u << 10)) {
                gds_inits.push_back({counter_base + index * 4ull, init});
                c_gds_inits.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
    // api-contract.md W7 census (debug): device dispatches with a counter UAV
    if (ctx != 0 && !v.async && Core::Vkb::ContractCensusOn()) {
        for (u32 index = 0; index < 8; ++index) {
            const u64 view = Rd<u64>(ctx, 0x2098 + index * 8);
            if (view != 0 && IsHeapPointer(view) && Rd<u32>(view, 0x44) == 1 && (Rd<u8>(view, 0x50) & 2) != 0) {
                Core::Vkb::ContractNote(Rd<u32>(ctx, 0x20d8 + index * 4) != 0xffffffffu ? "W7 device dispatch with a counter UAV and an initial count"
                                                                                          : "W7 device dispatch with a counter UAV, count kept");
            }
        }
    }
    static std::unordered_map<u64, bool> logged_shaders; // a developer dump (Vkb::DevLog): what each new shader binds; the shaders are counted at their first variant
    if (const u64 sid = Rd<u64>(shader, 0x10); DevLog::On() && ctx != 0 && !logged_shaders[sid]) {
        logged_shaders[sid] = true;
        std::string text;
        for (u32 i = 0; i < v.buffers.size(); ++i) {
            const auto& d = v.info->buffers[i];
            text += fmt::format(" b{}[{} k{} s{} type{} {} {}B]", i, static_cast<u32>(v.buffers[i].cls), v.buffers[i].kind, v.buffers[i].slot, static_cast<u32>(d.buffer_type),
                                d.is_written ? "W" : "R", i < buffer_infos.size() ? buffer_infos[i].range : 0);
        }
        for (u32 i = 0; i < v.images.size(); ++i) {
            const u64 object = v.images[i].cls == Source::Class::Slot ? SlotObject(ctx, v.images[i].kind, v.images[i].slot, v.async) : 0;
            text += fmt::format(" i{}[k{} s{} {} {}]", i, v.images[i].kind, v.images[i].slot, v.info->images[i].is_written ? "W" : "R",
                                object != 0 ? Core::Vkb::DescribeView(Rd<u64>(object, 0x10)) : std::string("no view")); // note 41: what each image is
        }
        for (u32 i = 0; i < v.samplers.size(); ++i) {
            const u64 object = v.samplers[i].cls == Source::Class::Slot ? SlotObject(ctx, v.samplers[i].kind, v.samplers[i].slot, v.async) : 0;
            text += fmt::format(" s{}[s{} {}{}]", i, v.samplers[i].slot, Core::Vkb::DescribeSampler(object), v.info->samplers[i].is_depth ? " cmp" : ""); // note 41
        }
        LOG_INFO(Render_Vulkan, "vkb bindings: shader {} hash {:#x} groups {}x{}x{} lds {} B:{}", sid, v.info->pgm_hash, x, y, z, v.program.SharedMemSize(), text);
    }
    // V4g: the commands, on the recording thread (in the order of the engine's calls)
    static const bool no_barrier = [] { const char* e = std::getenv("TLG_VKB_NO_DISPATCH_BARRIER"); return e != nullptr && e[0] == '1'; }(); // kill-experiment
    static const bool no_dispatch = [] { const char* e = std::getenv("TLG_VKB_NO_DISPATCH"); return e != nullptr && *e == '1'; }(); // kill experiment: everything but the dispatch
    // note 41, debug only: TLG_VKB_IMAGE_DUMP_CS=<shader hash> (TLG_VKB_IMAGE_DUMP_AT=<graphics submit>, default 2600; TLG_VKB_IMAGE_DUMP_NTH=<n>, default 0: the n-th
    // such dispatch from then on) dumps its images right after the dispatch, once
    std::vector<std::pair<u64, std::string>> dump_views;
    {
        static const u64 dump_cs = [] { const char* e = std::getenv("TLG_VKB_IMAGE_DUMP_CS"); return e != nullptr ? std::strtoull(e, nullptr, 16) : 0ull; }();
        static const u64 dump_at = [] { const char* e = std::getenv("TLG_VKB_IMAGE_DUMP_AT"); return e != nullptr ? std::strtoull(e, nullptr, 10) : 2600ull; }();
        static const u64 dump_nth = [] { const char* e = std::getenv("TLG_VKB_IMAGE_DUMP_NTH"); return e != nullptr ? std::strtoull(e, nullptr, 10) : 0ull; }();
        static std::atomic<u64> seen{0};
        if (ctx != 0 && dump_cs != 0 && v.info && v.info->pgm_hash == dump_cs && Core::Vkb::GraphicsSubmits() >= dump_at && seen.fetch_add(1) == dump_nth) {
            for (u32 i = 0; i < v.images.size(); ++i) {
                const Source& src = v.images[i];
                const u64 object = src.cls == Source::Class::Slot ? SlotObject(ctx, src.kind, src.slot, v.async) : 0;
                if (object != 0) {
                    dump_views.push_back({Rd<u64>(object, 0x10), fmt::format("cs_i{}_k{}_s{}{}", i, src.kind, src.slot, v.info->images[i].is_written ? "_W" : "")});
                }
            }
            LOG_INFO(Render_Vulkan, "vkb image dump: dispatch of {:#x} groups {}x{}x{} async {}: {} images", dump_cs, x, y, z, v.async, dump_views.size());
            // the buffers as the engine's memory holds them now (what the CPU wrote; a buffer the GPU writes is not current here)
            const auto dir = Common::FS::GetUserPath(Common::FS::PathType::LogDir) / "vkb_image_dump";
            std::error_code ec;
            std::filesystem::create_directories(dir, ec);
            for (u32 i = 0; i < guest_of.size(); ++i) {
                if (guest_of[i].first != 0 && guest_of[i].second != 0 && guest_of[i].second <= (64ull << 20)) {
                    if (FILE* f = std::fopen((dir / fmt::format("cs_b{}_{:#x}_{}B.raw", i, guest_of[i].first, guest_of[i].second)).string().c_str(), "wb")) {
                        std::fwrite(reinterpret_cast<const void*>(guest_of[i].first), 1, guest_of[i].second, f);
                        std::fclose(f);
                    }
                }
            }
        }
    }
    const bool dump_buffers = !dump_views.empty(); // the TLG_VKB_IMAGE_DUMP_CS dump only (the frame dump takes images alone)
    if (ctx != 0) { // (C8f: the frame dump names a captured dispatch's slot objects)
        FrameDumpDispatch(ctx, v, dump_views);
    }
    if (v.info->pgm_hash == Core::Vkb::Aa::CombineCs) [[unlikely]] {
        Core::Vkb::Aa::FollowMenu(); // live AA switching: the in-game Anti-aliasing choice, read in game order
    }
    const bool aa_combine = v.info->pgm_hash == Core::Vkb::Aa::CombineCs && Core::Vkb::Aa::On();
    const bool fg_combine = v.info->pgm_hash == Core::Vkb::Aa::CombineCs && Core::Vkb::Aa::FgInputsWanted(); // F2b: an AA, or frame generation without one
    const std::array<float, 2> aa_jitter = aa_combine ? Core::Vkb::Aa::OnCombineQueued() : std::array<float, 2>{};
    const bool aa_cut = fg_combine && Core::Vkb::Aa::TakeFrameCut(); // K4: the frame's camera cut, taken in game order with its jitter
    auto fg_camera = fg_combine ? Core::Vkb::FgCamera::Take(aa_cut) : nullptr; // F2b G2: its camera for DLSS frame generation (null when FG is off)
    if (v.info->pgm_hash == Core::Vkb::Aa::CombineCs) {
        Stream::NoPrerecordNext(); // COORD-1212 C3: the AA / FG combine reads the timeline value (never recorded ahead)
    }
    // C6 (D5): the dispatch publishes its uses now (resolve time), so the scheduler can place it before it is recorded. Everything its recording touches must be
    // in it: the bindings and the indirect arguments (`uses`), the GDS counters it initialises (whole GDS buffer). Not for the AA combine (it records native AA's
    // own passes) or debug dumps. Audited per value (Coord::AuditDeclared).
    std::vector<Stream::Use> declared;
    if (Core::Vkb::Coord::DeclareOn() && v.info->pgm_hash != Core::Vkb::Aa::CombineCs && dump_views.empty() && !dump_buffers) {
        declared.assign(uses.begin(), uses.end());
        if (!gds_inits.empty()) {
            declared.push_back(Stream::BufferUse(Stream::GdsBuffer(), 0, VK_WHOLE_SIZE, true));
            if (observe) observed.emplace_back();
        }
    }
    // The original job keeps its queue, resource dependencies and hazard
    // tracking. Change only the immutable batch block and dispatch decision.
    bool particle=false;
    vk::DescriptorBufferInfo particle_source{};
    std::optional<frame_passes::ParticleCommand> particle_cmd;
    if (!no_dispatch && frame_passes::IsParticle(v.info->pgm_hash) &&
        (ParticlesOn() || Core::SceneCapture::EffectsOn())) {
        const auto n=buffer_infos.size();
        if (published_cb && v.async && !args_buffer && !indirect_address && n>1 && n<=16 &&
            n==v.info->buffers.size() && image_infos.empty() && sampler_infos.empty() && gds_inits.empty() &&
            guest_of.size()>=2 && guest_of[0].second==496 && v.buffers[0].kind==3 && v.buffers[1].kind==1 &&
            v.buffers[0].cls==Source::Class::Slot && v.buffers[1].cls==Source::Class::Slot) {
            std::array<frame_passes::u64,16> sizes{};
            u32 mask=0;
            for(unsigned i=0;i<n;++i) {
                const auto& b=buffer_infos[i];
                const auto offset=push.buf_offsets[i];
                if(b.buffer && b.range>offset && !(offset%4))sizes[i]=b.range-offset;
                if(v.info->buffers[i].is_written)mask|=1u<<i;
            }
            // (cheap bit 1: the block lies in memory shared with the GPU, a plain copy reads it a few bytes at a time; read once by lines, then planned from our copy)
            alignas(16) std::array<u8,496> block;
            const u8* constants=published_cb;
            if(render::cheap::On(2) && reinterpret_cast<std::uintptr_t>(published_cb)%4==0) {
                render::cheap::ReadShared(block.data(),published_cb,block.size());
                constants=block.data();
            }
            particle_cmd=frame_passes::Particles(v.info->pgm_hash,{sizes.data(),n},{constants,496},mask);
            if(particle_cmd && Core::SceneCapture::EffectsOn()) {
                particle_source=buffer_infos[0];
                particle_source.offset+=push.buf_offsets[0];
                particle_source.range=sizes[0];
            }
        }
        if(ParticlesOn()) {
            if(!published_cb)++particle_unpublished;
            else if(!particle_cmd)++particle_refused;
            else {
                const auto& cmd=*particle_cmd;
                const auto batch=frame_passes::ParticleBatch::Read(cmd.constants);
                if(cmd.work.groups!=std::array<u32,3>{x,y,z} || batch.first!=particle_batch.first || batch.count!=particle_batch.count) {
                    ++particle_disagreed;
                } else {
                    // Same D24 pin as a native owned CB. Keep the original
                    // use too so no existing wait can be weakened.
                    const auto slice=Stream::HostRing(cmd.constants.size(),alignment);
                    std::memcpy(slice.data,cmd.constants.data(),cmd.constants.size());
                    buffer_infos[0]=vk::DescriptorBufferInfo{slice.buffer,slice.offset,cmd.constants.size()};
                    stageable[0]=0;
                    push.buf_offsets[0]=0;
                    x=cmd.work.groups[0],y=cmd.work.groups[1],z=cmd.work.groups[2];
                    particle=true;
                }
            }
        }
    }
    if (PlanOn() && !no_dispatch) {
        if (SurveyCounts()) {
            // Same thread as the producer. Do not copy indirect arguments
            // from mapped guest memory: the GPU is the writer.
            static thread_local std::pair<u64,u64> tileArgs;
            const u32 hash=static_cast<u32>(v.info->pgm_hash);
            if (hash==0xd3bcee20) {
                tileArgs=guest_of.empty() ? std::pair<u64,u64>{} : guest_of[0];
                if (tileArgs.second!=24 || !v.info->buffers[0].is_written) tileArgs={};
            }
            if (const auto* p=compute_extra::Find(hash); p && (p->basis==compute_extra::Basis::Constants ||
                        p->basis==compute_extra::Basis::Batch || p->basis==compute_extra::Basis::Indirect)) {
                std::array<u32,13> key{x,y,z,static_cast<u32>(v.program.num_thread_x.full)};
                bool missing=false;
                if (p->basis==compute_extra::Basis::Indirect) {
                    missing=!tileArgs.first || !indirect_address ||
                        (indirect_address!=tileArgs.first && indirect_address!=tileArgs.first+12);
                    key[4]=missing ? ~0u : static_cast<u32>(indirect_address-tileArgs.first);
                } else {
                    const bool constant=published_cb && !v.buffers.empty() && v.buffers[0].cls==Source::Class::Slot &&
                        v.buffers[0].kind==3 && !v.info->buffers[0].is_written && !guest_of.empty();
                    const u32 offset=hash==0x13c0900c || p->basis==compute_extra::Basis::Batch ? 416u : 0u;
                    if (constant && guest_of[0].second>=offset+16) {
                        key[4]=static_cast<u32>(guest_of[0].second);
                        // Do not retain unrelated constants, e.g. time or camera position.
                        const bool ray=p->family==compute_extra::Family::Raycast;
                        const unsigned index=ray?2:0;
                        std::memcpy(&key[5+index],published_cb+offset+4*index,4);
                    } else missing=true;
                }
                CountsSeen().Add(hash,key,missing);
            }
        }
        const auto known = std::ranges::find(PlannedPrograms, v.info->pgm_hash);
        const bool planned_program = known != PlannedPrograms.end();
        const bool indirect = indirect_address || args_buffer;
        boost::container::small_vector<frame_passes::u64, 16> sizes;
        boost::container::small_vector<frame_passes::Image, 16> shapes;
        boost::container::small_vector<frame_passes::PostView, 7> post_views;
        const bool post = planned_program && frame_passes::PostCount(v.info->pgm_hash) != 0;
        // (64 bits: a program can have 40 buffers and 64 images. The planner refuses more than 31 of either, and no rule writes a binding beyond that.)
        u64 write_buffers = 0, write_images = 0;
        bool shaped = buffer_infos.size() == v.info->buffers.size() && v.images.size() == v.info->images.size();
        if (!planned_program || !indirect) {
            for (u32 i = 0; shaped && i < buffer_infos.size(); ++i) {
                const auto offset = push.buf_offsets[i];
                const auto& b = buffer_infos[i];
                sizes.push_back(b.buffer && b.range > offset && !(offset % 4) ? b.range - offset : 0); // (0: the planner refuses)
                if (v.info->buffers[i].is_written && i < 64) write_buffers |= 1ull << i;
            }
            for (u32 i = 0; shaped && i < v.images.size(); ++i) {
                const u64 object = v.images[i].cls == Source::Class::Slot ? ObjectOf(d, v, d.images, i, v.images[i]) : 0;
                Core::Vkb::ViewImage image;
                // A program without a rule is only listed: any view with an image counts. A rule needs the view it was written for.
                shaped = object != 0 && Core::Vkb::ViewImageFor(Rd<u64>(object, 0x10), image) &&
                         (!planned_program || ((post ? image.range.baseArrayLayer==0 && image.samples==1 : image.range.levelCount==1) &&
                                               image.range.layerCount == 1 && image.format == image.view_format));
                if (!shaped) break;
                shapes.push_back({image.width, image.height, static_cast<u32>(image.format), image.type == vk::ImageType::e3D ? image.depth : 1u});
                if(post)post_views.push_back({shapes.back(),image.texture_id,image.range.baseMipLevel,image.range.levelCount});
                if (v.info->images[i].is_written && i < 64) write_images |= 1ull << i;
            }
        }
        if (!planned_program) {
            plan_shapes.Add(v.info->pgm_hash, frame_passes::ShapeText({x, y, z}, sizes, shapes, static_cast<u32>(sampler_infos.size()), write_buffers, write_images, indirect, shaped));
            if (const auto* p = compute_extra::Find(v.info->pgm_hash)) {
                PlanCount& c = extra_counts[p - compute_extra::Programs.data()];
                if (indirect) {
                    ++c.indirect;
                } else {
                    // Use binding zero's published bytes only. Do not extend
                    // the lantern scheduler's separate list of four hashes.
                    frame_passes::ParticleBatch batch{};
                    const bool particleRule = p->basis == compute_extra::Basis::Batch;
                    if (particleRule && shaped && published_cb && v.async && sizes.size() > 1 &&
                        sizes[0] == 496 && v.buffers.size() == sizes.size() &&
                        v.buffers[0].cls == Source::Class::Slot && v.buffers[0].kind == 3 &&
                        v.buffers[1].cls == Source::Class::Slot && v.buffers[1].kind == 1 &&
                        !v.info->buffers[0].is_written && gds_inits.empty())
                        batch = frame_passes::ParticleBatch::Read({published_cb,496});
                    auto work = shaped ? compute_extra::Plan(p->hash,sizes,shapes,batch) : std::nullopt;
                    if (shaped && p->basis==compute_extra::Basis::Constants &&
                        published_cb && !sizes.empty() && sizes[0]<=496 &&
                        !guest_of.empty() && guest_of[0].second>=sizes[0] &&
                        !v.buffers.empty() && v.buffers[0].cls==Source::Class::Slot &&
                        v.buffers[0].kind==3 && !v.info->buffers[0].is_written &&
                        v.program.num_thread_x.full==64 && v.program.num_thread_y.full==1 &&
                        v.program.num_thread_z.full==1)
                        work=compute_extra::FromConstants(p->hash,{published_cb,sizes[0]});
                    if (!work) ++c.refused;
                    else if (work->groups != std::array<u32,3>{x,y,z} || work->writeBuffers != write_buffers ||
                             work->writeImages != write_images || work->samplers != sampler_infos.size() ||
                             work->buffers != sizes.size() || work->images != shapes.size()) ++c.differ;
                    else {
                        ++c.agree;
                        if (particleRule && x>1) ++c.multi_agree;
                    }
                }
            }
        } else {
            PlanCount& c = plan_counts[known - PlannedPrograms.begin()];
            if (indirect) {
                c.indirect.fetch_add(1, std::memory_order_relaxed);
            } else {
                const auto planned = !shaped ? std::nullopt : post ? frame_passes::PlanPost(v.info->pgm_hash,sizes,post_views)
                                                                    : frame_passes::Plan(v.info->pgm_hash, sizes, shapes, particle_batch);
                const bool agree = planned && planned->groups == std::array<u32, 3>{x, y, z} && planned->writeBuffers == write_buffers && planned->writeImages == write_images &&
                                   planned->samplers == sampler_infos.size();
                (!planned ? c.refused : agree ? c.agree : c.differ).fetch_add(1, std::memory_order_relaxed);
                if (agree && x > 1 && frame_passes::IsParticle(v.info->pgm_hash))
                    c.multi_agree.fetch_add(1, std::memory_order_relaxed);
                if (!agree && c.logged.fetch_add(1, std::memory_order_relaxed) < 6) {
                    std::string text;
                    for (const auto n : sizes) text += fmt::format(" {}", n);
                    for (const auto& i : shapes) text += fmt::format(" {}x{}x{}:{}", i.width, i.height, i.depth, i.format);
                    if (frame_passes::IsParticle(v.info->pgm_hash))
                        text += fmt::format(" first {} count {}", particle_batch.first, particle_batch.count);
                    LOG_WARNING(Render_Vulkan, "m4 plan: {:#x} groups {}x{}x{} writes {:#x}/{:#x}: {}; bound:{}", v.info->pgm_hash, x, y, z, write_buffers, write_images,
                                !planned ? std::string{"no plan"} : fmt::format("ours {}x{}x{} writes {:#x}/{:#x}", planned->groups[0], planned->groups[1], planned->groups[2], planned->writeBuffers, planned->writeImages), text);
                }
            }
        }
    }
    bool sphere = false;
    if (SphereOn() && v.info->pgm_hash == WideLoopShader2 && !no_dispatch) {
        if (v.sphere && !indirect_address && !args_buffer && buffer_infos.size()==6 &&
            image_infos.empty() && sampler_infos.empty() && gds_inits.empty()) {
            std::array<frame_passes::u64,6> sizes{};
            u32 writes=0;
            for (unsigned i=0;i<sizes.size();++i) {
                const auto offset=push.buf_offsets[i];
                const auto& b=buffer_infos[i];
                if (b.buffer && b.range>offset && !(offset%4)) sizes[i]=b.range-offset;
                if (v.info->buffers[i].is_written) writes|=1u<<i;
            }
            const auto planned=frame_passes::Plan(WideLoopShader2,sizes,{});
            sphere=planned && planned->groups==std::array<u32,3>{x,y,z} && planned->writeBuffers==writes;
        }
        if (!sphere) sphere_fallback.fetch_add(1,std::memory_order_relaxed);
    }
    bool facing = false;
    const u32 few = std::min(Core::TestDelay::Fewer(), 3u);
    if (FacingOn() && (v.info->pgm_hash & 0xffffffffull) == WideLoopShaders[0] && !no_dispatch && !Core::TestDelay::M4Facing()) {
        facing_off.fetch_add(1,std::memory_order_relaxed);
    } else if (FacingOn() && (v.info->pgm_hash & 0xffffffffull) == WideLoopShaders[0] && !no_dispatch) {
        if (v.facing && !indirect_address && !args_buffer && buffer_infos.size()==10 && image_infos.empty() && sampler_infos.empty() &&
            gds_inits.empty() && y==1 && z==1 && (x==1 || x==v.grid_x)) {
            std::array<frame_passes::u64,10> sizes{};
            u32 writes=0;
            for (unsigned i=0;i<sizes.size();++i) {
                const auto offset=push.buf_offsets[i];
                const auto& b=buffer_infos[i];
                if (b.buffer && b.range>offset && !(offset%4)) sizes[i]=b.range-offset;
                if (v.info->buffers[i].is_written) writes|=1u<<i;
            }
            const auto planned=frame_passes::Plan(frame_passes::OwnFacing,sizes,{});
            facing=planned && planned->groups==std::array<u32,3>{1,1,1} && planned->writeBuffers==writes;
        }
        if (facing) x = 1; // (ours walks the whole list in one group)
        else facing_fallback.fetch_add(1,std::memory_order_relaxed);
    }
    Core::SceneCapture::TapCopy tap; // (offline cave dataset, TLG_SCENE_CAPTURE: what the skinning read and wrote)
    if (Core::SceneCapture::g_tapping.load(std::memory_order_relaxed)) [[unlikely]] {
        boost::container::small_vector<Core::SceneCapture::TapBinding, 16> bindings;
        for (u32 i = 0; i < buffer_infos.size(); ++i) {
            const bool known = i < guest_of.size();
            bindings.push_back({known ? guest_of[i].first : 0, i < v.info->buffers.size() ? push.buf_offsets[i] : 0u, i < v.info->buffers.size() && v.info->buffers[i].is_written});
        }
        Core::SceneCapture::TapRest rest;
        std::vector<Core::SceneCapture::TapImage> tap_images;
        std::vector<std::string> tap_samplers;
        const bool whole = Core::SceneCapture::WantsWhole(v.info->pgm_hash,x);
        if (whole) {
            for (u32 i = 0; i < v.images.size(); ++i) tap_images.push_back({Rd<u64>(ObjectOf(d, v, d.images, i, v.images[i]), 0x10), static_cast<u32>(v.image_types[i]), v.info->images[i].is_written, i<image_infos.size() ? image_infos[i].imageView : vk::ImageView{}});
            for (const auto& s : sampler_infos) tap_samplers.push_back(Core::SceneCapture::SamplerJson(s.sampler));
            rest = {.images = tap_images, .samplers = tap_samplers, .push = {reinterpret_cast<const u8*>(&push), sizeof push}, .push_offsets_at = offsetof(VkbShader::PushData, buf_offsets),
                    .push_offsets = static_cast<u32>(sizeof push.buf_offsets), .module = sphere ? v.sphere_module : facing ? v.facing_module : v.tap_module, .subgroup = instance->IsSubgroupSize64Supported() ? 64u : 0u, .args = args_buffer, .args_at = args_offset, .args_address = indirect_address, .reference_module = sphere || facing ? v.tap_module : std::string{}};
        }
        if(whole && particle_cmd) {
            rest.particle_constants=particle_cmd->constants;
            rest.particle_owned=particle;
            rest.particle_source=particle_source;
        }
        if (tap = Core::SceneCapture::TapDispatch(v.info->pgm_hash, x, y, z, v.async, bindings, buffer_infos, whole ? &rest : nullptr); tap) {
            Stream::NoPrerecordNext();
        }
    }
    const auto tap_queued = tap.queued;
    std::vector<std::array<u32, 2>> inputs; // (GPU costs armed: which buffers it only reads, and how many bytes of each are the program's)
    if (Core::Vkb::GpuCosts::Level() != 0) [[unlikely]] {
        for (u32 i = 0; i < buffer_infos.size() && i < v.info->buffers.size() && i < guest_of.size(); ++i) {
            if (!v.info->buffers[i].is_written) {
                inputs.push_back({i, static_cast<u32>(std::min<u64>(guest_of[i].second, ~0u))});
            }
        }
    }
    Core::LightingOwn::Pair trial;
    if (Core::LightingOwn::Checking() && !no_dispatch) [[unlikely]] {
        trial=Core::LightingOwn::Attach(static_cast<u32>(v.info->pgm_hash),v.async,
            {image_infos.data(),image_infos.size()},args_buffer,args_offset,
            {buffer_infos.data(),buffer_infos.size()},{sampler_infos.data(),sampler_infos.size()},
            &push.buf_offsets[0],x,y,z);
        if (trial.run) {
            Stream::NoPrerecordNext();
            declared.clear(); // opaque composite, including transfer and readback
        }
    }
    // A branch-dependent footprint is never sent to the ordinary
    // coordinator. Hold only provides M5 evidence. No change to release.
    struct More final : Stream::UseSink {
        std::vector<Stream::Use> items;
        void Add(const Stream::Use& u) override { items.push_back(u); }
    } possible;
    const bool combine=v.info->pgm_hash==Core::Vkb::Aa::CombineCs;
    const bool contract=(trial.run || combine) && CoordTrace::Boundaries() &&
        CoordTrace::Inputs::Active() && Core::Vkb::Coord::DeclareOn() &&
        !no_dispatch && !no_barrier && !tap.before && !tap.copy && !dump_buffers &&
        dump_views.empty() && gds_inits.empty() &&
        (combine ? render::publication::PlainCombine(aa_combine,fg_combine,Core::Vkb::Aa::SwitchDue())
                 : trial.Describe(possible));
    std::vector<Stream::Use> ordinary;
    if (contract) ordinary.assign(uses.begin(),uses.end());
    std::vector<vk::DescriptorImageInfo> bound_images;
    if (observe && !declared.empty()) bound_images.assign(image_infos.begin(),image_infos.end());
    std::shared_ptr<CoordTrace::SnapshotsForJob> snapshots;
    if (observe && CoordTrace::Snapshots()!=CoordTrace::SnapshotMode::Off &&
        !declared.empty() && observed.size()==declared.size() && !no_dispatch && !no_barrier &&
        !contract && !trial.run && !tap.before && !tap.copy && !dump_buffers && dump_views.empty() &&
        !indirect_address && !particle) {
        snapshots=std::make_shared<CoordTrace::SnapshotsForJob>();
        for (u32 slot=0;slot<use_of.size() && slot<buffer_infos.size();++slot) {
            const auto idx=use_of[slot];
            if (idx>=image_start || idx>=declared.size() || declared[idx].write) continue;
            const auto& b=buffer_infos[slot];
            const u64 offset=push.buf_offsets[slot];
            if (b.range<=offset || b.offset+offset!=declared[idx].begin ||
                b.range-offset!=guest_of[slot].second ||
                Stream::BufferUse(b.buffer,b.offset,b.range,false).handle!=declared[idx].handle) continue;
            snapshots->Capture(static_cast<u32>(v.info->pgm_hash),idx,slot,
                guest_of[slot].first,guest_of[slot].second,declared[idx],alignment);
        }
        if (snapshots->entries.empty()) snapshots.reset();
    }
    auto record=[snapshots,contract, trial=std::move(trial), tap_before = std::move(tap.before), tap = std::move(tap.copy), aa_jitter, aa_cut, fg_camera = std::move(fg_camera), dump_views = std::move(dump_views), dump_buffers, uses = std::move(uses), gds_inits = std::move(gds_inits), buffer_infos = std::move(buffer_infos), image_infos = std::move(image_infos),
                                           sampler_infos = std::move(sampler_infos), image_types = std::move(image_types), sphere, facing, pipeline = sphere ? v.sphere : facing ? (few != 0 && v.fewer[few - 1] ? v.fewer[few - 1] : v.facing) : v.pipeline, layout = v.pipeline_layout, push,
                                           args_buffer, args_offset, x, y, z, particle, sid = Rd<u64>(shader, 0x10), hash = v.info->pgm_hash,
                                           stageable = std::move(stageable), lantern, job_async = v.async, inputs = std::move(inputs), typed = d.native != nullptr, program_hash = u64{v.info->pgm_hash}](vk::CommandBuffer cmd) mutable {
        if (snapshots) snapshots->Record(buffer_infos,push);
        // the async context's append / consume counters that start at a value: our GDS gets it in front of the dispatch (the engine's DMA packet on the console)
        for (const auto& [offset, init] : gds_inits) {
            Stream::Hazard(cmd, {Stream::BufferUse(Stream::GdsBuffer(), offset, 4, true)}, Stream::Agent::Transfer);
            cmd.fillBuffer(Stream::GdsBuffer(), offset, 4, init);
        }
        const bool extraAA=hash == Core::Vkb::Aa::CombineCs &&
            (Core::Vkb::Aa::FgInputsWanted() || Core::Vkb::Aa::SwitchDue());
        if (extraAA) [[unlikely]] { // F1: native AA writes the scene colour the combine reads
            Core::Vkb::Aa::BeforeCombine(cmd, aa_jitter, aa_cut, fg_camera);
        }
        // V4d: a barrier only when the dispatch touches what earlier work since the last barrier wrote (or writes what it read)
        if (!no_barrier) {
            Stream::SetHazardTag(hash);
            Stream::SetLanternFootprint(lantern.known || Stream::IsLanternShader(hash) ? &lantern : nullptr);
            Stream::SetJobAsync(job_async);
            // (one dispatch and nothing else follows, except where native AA, a capture or a dump adds work of its own)
            const bool only_a_dispatch = !trial.run && hash != Core::Vkb::Aa::CombineCs && !tap && dump_views.empty() && !dump_buffers;
            Stream::Hazard(cmd, std::span<const Stream::Use>{uses.data(), uses.size()}, only_a_dispatch ? Stream::Agent::Compute : Stream::Agent::Current);
            Stream::SetJobAsync(false);
            Stream::SetLanternFootprint(nullptr);
        }
        u32 stamp=~0u;
        const bool replaced=trial.run && trial.Replace(cmd,stamp);
        if (!replaced) {
            if (trial.run) trial.Before(cmd);
            if (tap_before) [[unlikely]] {
                tap_before(cmd, buffer_infos);
            }
            cmd.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline);
            for (u32 i = 0; i < buffer_infos.size() && i < stageable.size(); ++i) {
                if (stageable[i] != 0) {
                    (void)Stream::StageRead(buffer_infos[i].buffer, buffer_infos[i].offset, buffer_infos[i].range);
                }
            }
            boost::container::small_vector<vk::WriteDescriptorSet, 32> writes;
            u32 binding = 0;
            for (u32 i = 0; i < buffer_infos.size(); ++i) {
                writes.push_back({.dstBinding = binding++, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &buffer_infos[i]});
            }
            for (u32 i = 0; i < image_infos.size(); ++i) {
                writes.push_back({.dstBinding = binding++, .descriptorCount = 1, .descriptorType = image_types[i], .pImageInfo = &image_infos[i]});
            }
            for (u32 i = 0; i < sampler_infos.size(); ++i) {
                writes.push_back({.dstBinding = binding++, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampler, .pImageInfo = &sampler_infos[i]});
            }
            if (!writes.empty()) {
                cmd.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, layout, 0, writes);
            }
            cmd.pushConstants(layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(push), &push);
            stamp = Stream::Stamp(cmd);
            if (no_dispatch || render::NoDispatches(program_hash)) {
            } else if (args_buffer) {
                cmd.dispatchIndirect(args_buffer, args_offset);
                c_indirect.fetch_add(1, std::memory_order_relaxed);
            } else {
                cmd.dispatch(x, y, z);
                if (sphere) sphere_recorded.fetch_add(1,std::memory_order_relaxed);
                if (facing) facing_recorded.fetch_add(1,std::memory_order_relaxed);
                if (particle) {
                    particle_recorded.fetch_add(1,std::memory_order_relaxed);
                    if(x>1)particle_large.fetch_add(1,std::memory_order_relaxed);
                }
            }
        }
        if (trial.run) trial.After(cmd);
        if (contract && CoordTrace::Inputs::Watching(CoordTrace::Current())) {
            const auto id=CoordTrace::Current();
            More selected;
            u32 path=extraAA ? 4 : !trial.run ? 3 : trial.Comparing() ? 2 : replaced ? 1 : 0;
            if ((path==1 || path==2) && !trial.Describe(selected)) path=4;
            for (const auto& u:selected.items) CoordTrace::Inputs::Note(CoordTrace::SelectedUse,id,u);
            CoordTrace::Ev(CoordTrace::Selected,id,hash,path,selected.items.size());
        }
        if (tap) [[unlikely]] {
            tap(cmd, buffer_infos);
        }
        for (const auto& [id, name] : dump_views) {
            Core::Vkb::DumpView(cmd, id, name);
        }
        if (dump_buffers) {
            for (u32 i = 0; i < buffer_infos.size(); ++i) {
                Core::Vkb::DumpBuffer(cmd, buffer_infos[i].buffer, buffer_infos[i].offset, buffer_infos[i].range == VK_WHOLE_SIZE ? 0 : buffer_infos[i].range, fmt::format("cs_b{}", i));
            }
        }
        if (stamp != ~0u && Stream::Stamp(cmd) == stamp + 1) {
            std::scoped_lock timed_lock{timed_mutex};
            frame_timed.push_back({Stream::Generation(), sid, hash, stamp, x, y, z, args_buffer ? true : false, static_cast<u8>(sphere ? 1 : facing ? 2 : 0), typed});
            if (Stream::Costing() != 0) [[unlikely]] {
                Stream::CostLabel(Core::Vkb::GpuCosts::Dispatch, hash, args_buffer ? 0 : u64{x} | u64{y} << 20 | u64{z} << 40, static_cast<u32>(sid));
                for (const auto& [i, bytes] : inputs) {
                    const vk::DeviceSize at = buffer_infos[i].offset + push.buf_offsets[i];
                    Core::Vkb::GpuCosts::NoteInput(i, bytes <= 16384 ? Stream::HostBytes(buffer_infos[i].buffer, at, bytes) : nullptr, bytes);
                }
            }
        }
    };
    switch (static_cast<u32>(v.info->pgm_hash)) { // (testdata/frame-loop/async_overlap.py)
    case 0x1171c360: case 0xa4f2ed2d: case 0x82c47ba4: case 0x7a83ef95: case 0x3720723f: case 0x13c0900c: Stream::SlackNext(1); break; // particles: drawn late in the frame
    case 0x08d09057: case 0x3cc5f11c: case 0xcdb2ad36: case 0x07d8296d: Stream::SlackNext(2); break; // wetness: read by the next frame's feathers and water
    default: break;
    }
    if (contract) {
        Stream::Enqueue(std::make_unique<CoordTrace::Composite<decltype(record)>>(
            std::move(record),static_cast<u32>(v.info->pgm_hash),std::move(ordinary),std::move(possible.items)));
    } else if (observe && !declared.empty() && observed.size()==declared.size() && !no_dispatch && !no_barrier) {
        auto job=std::make_unique<CoordTrace::ProducerDispatch<decltype(record)>>(std::move(record));
        job->Bind(std::move(declared),observed,bound_images,image_start);
        if (snapshots) {
            job->ring_pins.mask=std::exchange(snapshots->pins.mask,0);
            job->snapshots=std::move(snapshots);
        }
        Stream::Enqueue(std::move(job));
    } else {
        Stream::DeferDeclared(Stream::Work::Dispatch,std::move(declared),std::move(record));
    }
    if (tap_queued) [[unlikely]] {
        tap_queued();
    }
    c_recorded.fetch_add(1, std::memory_order_relaxed);
    if (v.async) {
        c_async_recorded.fetch_add(1, std::memory_order_relaxed);
    }
    Core::Vkb::Census::Work(v.async ? 2 : 1, v.info ? v.info->pgm_hash : 0, x, y, z);
    // the glitch marker's and the frame walk's draw table: one row per dispatch (count / instances = groups x / y; draw class 3 compute)
    if (Core::Marker::Enabled()) {
        Core::Marker::NoteRow({.vs_hash = v.info ? v.info->pgm_hash : 0ull,
                               .frame = static_cast<u32>(Core::DebugServer::PresentCount()),
                               .count = x,
                               .instances = y,
                               .kind = static_cast<u8>(indirect_address != 0 ? 3 : 2),
                               .draw_class = 3,
                               .flags = static_cast<u8>(2 | (v.async ? 4 : 0))});
    }
    if (DispatchTimesOn()) {
        c_record_ns.fetch_add(NowNs() - t0, std::memory_order_relaxed);
    }
    return true;
}
/// C8f verify: the captured dispatch's canonical record
void ReferenceRecord(const Decoded& d, const Variant& v, Core::C8::PassRecord& sink);
/// A dispatch of the device context (mutex held): decoded (its context, shader and groups), noted for the reference sink in verify, then submitted
void Record(u64 ctx, u64 shader, Variant& v, u32 x, u32 y, u32 z, u64 indirect_address) {
    Decoded& d = t_decoded;
    d.Reset();
    d.ctx = ctx, d.shader = shader, d.async = v.async, d.x = x, d.y = y, d.z = z, d.indirect_address = indirect_address;
    if (t_reference_sink != nullptr && v.async == t_reference_async) [[unlikely]] {
        ReferenceRecord(d, v, *t_reference_sink);
    }
    (void)Submit(d, v);
}

// ---- C8f: the typed compute entry (native plan/c8/c8f-dispatch-native-contract.md, sections 2 and 3) ----------------------------------------------------
/// The description's binding of a slot (null: not named); `slots` is sorted by (kind, slot)
const SlotRef* FindRef(const DispatchDesc& in, u32 kind, u32 slot) {
    return slot_replay::find(in.slots, {0, kind, slot});
}
u64 GuardedObject(u64 object) {
    return object != 0 && IsHeapPointer(object) && (object & 7) == 0 ? object : 0;
}
/// The engine object a description names in a slot (a constant buffer: its `buffer`, for an owned range too); 0: not named
u64 DescObject(const DispatchDesc& in, u32 kind, u32 slot) {
    const SlotRef* s = FindRef(in, kind, slot);
    return s == nullptr ? 0 : kind == 3 ? s->cb.buffer.object : s->object.object;
}
/// The variant key's slot words from a description (VariantKeyCore: the same value as for a context holding the same objects)
struct DescKeySlots {
    const DispatchDesc& in;
    u64 Srv(u32 slot) const {
        return DescObject(in, 1, slot);
    }
    u64 Uav(u32 slot) const {
        return DescObject(in, 4, slot);
    }
};
/// The flat stage's slots, in usage-table order: every slot of the direct inputs and every slot the engine's masks name for the table inputs (the slots the
/// shader reads through the tables the layout builder fills)
template <typename Fn>
void ForEachFlatSlot(u64 shader, Fn&& fn) {
    const u64 gnm = Rd<u64>(shader, 0x120);
    const u32 count = Rd<u8>(gnm, 3);
    for (u32 i = 0; i < count && i < 40; ++i) {
        const u64 e = gnm + 0x28 + i * 4;
        const u32 type = Rd<u8>(e, 0);
        const u32 slot = Rd<u8>(e, 1);
        switch (type) {
        case 0: fn(1u, slot); break;
        case 1: fn(2u, slot); break;
        case 2: fn(3u, slot); break;
        case 4: fn(4u, slot); break;
        case 19:
        case 21:
        case 22:
        case 25: {
            const u32 limit = type == 19 ? 128u : type == 25 ? 8u : 16u;
            const u32 kind = type == 19 ? 1u : type == 21 ? 2u : type == 22 ? 3u : 4u;
            const std::array<u64, 2> used = Core::NativeDraw::UsedSlotsOf(shader, type);
            for (u32 s = 0; s < limit; ++s) {
                if (((used[s >> 6] >> (s & 63)) & 1) != 0) {
                    fn(kind, s);
                }
            }
            break;
        }
        default:
            break;
        }
    }
}
/// The usage table holds only inputs the layout builder places without a device context (18 and 23 are stage-0 inputs, 26 the global table)
bool FlatTypesKnown(u64 shader) {
    const u64 gnm = Rd<u64>(shader, 0x120);
    const u32 count = Rd<u8>(gnm, 3);
    for (u32 i = 0; i < count && i < 40; ++i) {
        switch (Rd<u8>(gnm + 0x28 + i * 4, 0)) {
        case 0: case 1: case 2: case 4: case 19: case 21: case 22: case 25: case 27: break;
        default: return false;
        }
    }
    return true;
}
/// The object of a flat slot as the layout builder's guards see it: a captured dispatch's context slot (SlotObject's limits and guards), or the description's
u64 FlatObject(const Decoded& d, u32 kind, u32 slot) {
    if (d.ctx != 0) {
        return SlotObject(d.ctx, kind, slot, false);
    }
    const u32 limit = kind == 1 ? 128u : kind == 4 ? 8u : 16u;
    return d.native != nullptr && slot < limit ? GuardedObject(DescObject(*d.native, kind, slot)) : 0;
}
/// C8 async: the slots of the async layout, in BuildAsyncLayout's order: the shader's sampler mask (+ 0xe4), constant buffer mask (+ 0xe0), resource mask
/// (+ 0xf0) and unordered access mask (+ 0x100)
template <typename Fn>
void ForEachAsyncSlot(u64 shader, Fn&& fn) {
    static constexpr std::array<std::pair<u32, u32>, 4> masks{{{0xe4, 2}, {0xe0, 3}, {0xf0, 1}, {0x100, 4}}};
    for (const auto& [offset, kind] : masks) {
        for (u32 mask = Rd<u32>(shader, offset), index = 0; mask != 0; mask >>= 1, ++index) {
            if ((mask & 1) != 0) {
                fn(kind, index);
            }
        }
    }
}
/// C8 async: the staging table the async layout copies (the shader's table size; a description's copy, or the context's at + 0x138). `dwords`: how many
/// words are there (a description's copy may be shorter: refused by DecodeFromDesc).
const u32* AsyncStaging(const Decoded& d, u32& dwords) {
    dwords = std::min<u32>(Rd<u16>(d.shader + 0x130, 0), 0x600);
    if (d.ctx != 0) {
        return reinterpret_cast<const u32*>(d.ctx + 0x138);
    }
    if (d.native == nullptr) {
        dwords = 0;
        return nullptr;
    }
    dwords = std::min<u32>(dwords, static_cast<u32>(d.native->staging.size()));
    return d.native->staging.data();
}
/// C8 async: the canonical identity of the async layout (pointer-free but for the global table's value): every masked slot's object id, in layout order
/// (`n` of them), the staging table's words, the counter range, the immediate and the global table, from the context or from the description
u64 AsyncFlatIdentity(const Decoded& d, u32& n) {
    u64 h = 0xcbf29ce484222325ull;
    const auto mix = [&](u64 value) { h = (h ^ value) * 0x100000001b3ull; };
    n = 0;
    ForEachAsyncSlot(d.shader, [&](u32 kind, u32 slot) {
        const u64 object = d.ctx != 0 ? SlotObject(d.ctx, kind, slot, true) : d.native != nullptr ? GuardedObject(DescObject(*d.native, kind, slot)) : 0;
        mix(u64{kind} << 8 | slot);
        mix(object != 0 ? Rd<u64>(object, 0x10) : 0);
        ++n;
    });
    u32 dwords = 0;
    const u32* staging = AsyncStaging(d, dwords);
    mix(dwords);
    mix(staging != nullptr && dwords != 0 ? Core::C8::Hash64(staging, dwords * sizeof(u32)) : 0);
    if (d.ctx != 0) {
        mix(Rd<u32>(d.ctx, 0x1940)), mix(Rd<u32>(d.ctx, 0x1944)), mix(Rd<u64>(d.ctx, 0x118));
    } else if (d.native != nullptr) {
        mix(d.native->counter_range), mix(d.native->immediate), mix(d.native->global_table);
    }
    return h;
}
/// Package 4 (L1) for compute: the object named is still the one the producer took (its pointer's generation, and its id when given)
bool Fresh(const ObjectRef& r) {
    if (r.object == 0) {
        return true;
    }
    const bool heap = IsHeapPointer(r.object);
    return Core::Vkb::ObjectPointerGen(r.object) == r.pointer_gen && (r.id == 0 || (heap && Rd<u64>(r.object, 0x10) == r.id));
}
/// The description's slot reader for BuildUserLayoutFrom (the raw object of a named slot; 0 when not named)
u64 DescSlotWord(const void* self, u32 kind, u32 slot) {
    return DescObject(*static_cast<const DispatchDesc*>(self), kind, slot);
}
thread_local Core::NativeDraw::UserLayout t_native_flat; ///< the flat user data of the native dispatch being submitted (its tables are what the sgpr point at)
std::array<std::atomic<u64>, static_cast<size_t>(NativeWhy::Count)> c_native_refused{};
constexpr std::array<const char*, static_cast<size_t>(NativeWhy::Count)> NativeWhyNames{
    "not_ready", "no_shader", "variant_missing", "slot_missing", "flat_unresolved", "unsupported", "hand_over", "object_stale", "queue_mismatch", "zero_groups"};
/// What DispatchNative checks before it decodes (mutex held): no side effect. `out`: the variant; `key`: its key.
bool CanDispatchNativeLocked(const DispatchDesc& in, Variant*& out, u64& key, NativeWhy& why) {
    const auto refuse = [&](NativeWhy w) {
        why = w;
        return false;
    };
    if (instance == nullptr) {
        return refuse(NativeWhy::NotReady);
    }
    const bool async = in.queue == DispatchDesc::Queue::Async;
    if (async && in.args.object != 0) {
        return refuse(NativeWhy::Unsupported); // (the async context has no indirect dispatch here)
    }
    const u64 cs = in.cs.object;
    if (cs == 0 || !IsHeapPointer(cs) || Rd<u64>(cs, 0x120) == 0) {
        return refuse(NativeWhy::NoShader);
    }
    if (in.args.object == 0 && (in.x == 0 || in.y == 0 || in.z == 0)) {
        return refuse(NativeWhy::ZeroGroups);
    }
    bool fresh = Fresh(in.cs) && Fresh(in.args);
    for (const SlotRef& s : in.slots) {
        fresh = fresh && Fresh(s.kind == 3 ? s.cb.buffer : s.object);
    }
    if (!fresh) {
        return refuse(NativeWhy::ObjectStale);
    }
    if (!async && FullComputeKey()) {
        return refuse(NativeWhy::Unsupported); // (the debug key reads descriptor words of every slot)
    }
    key = async ? AsyncVariantKeyCore(DescKeySlots{in}, cs) : VariantKeyCore(DescKeySlots{in}, cs);
    const auto it = variants.find(key);
    if (it == variants.end() || !it->second || !it->second->ok) { // no Compile here: it reads a device context (the legacy run compiles it)
        return refuse(NativeWhy::VariantMissing);
    }
    Variant& v = *it->second;
    if (v.async != async) {
        return refuse(NativeWhy::QueueMismatch); // (the key of one context's variant found the other's)
    }
    if (v.multi_binding) {
        return refuse(NativeWhy::Unsupported);
    }
    if (v.info && v.info->pgm_hash == Core::Vkb::Aa::CombineCs) {
        return refuse(NativeWhy::HandOver); // (the AA and frame generation hand-over)
    }
    out = &v;
    return true;
}
/// The description decoded against variant `v` (mutex held): per Source its object or owned bytes, the counter starts (Record's filter), the indirect argument
/// address (TagDispatchIndirect's), and with `build_flat` the flat user data. False: a Source cannot be bound from it (`why` set); nothing was resolved.
// Re-read mutable shader masks, counter views and flat user data after
// pending maps and batches have been flushed, including on a prepared hit.
bool FinishDispatchDecode(const DispatchDesc& in, const Variant& v, bool build_flat, Decoded& d, NativeWhy& why) {
    const auto refuse = [&](NativeWhy w) { why=w; return false; };
    d.gds_inits.clear();
    d.flat=nullptr;
    // the counters that start at a value: Record's filter (the shader's UAV mask, a buffer view with a counter, inside the 64 KiB GDS)
    for (u32 mask = Rd<u32>(d.shader, 0x100), index = 0; mask != 0 && index < 8; mask >>= 1, ++index) {
        const SlotRef* s = (mask & 1) != 0 ? FindRef(in, 4, index) : nullptr;
        const u64 view = s != nullptr ? GuardedObject(s->object.object) : 0;
        if (view == 0 || Rd<u32>(view, 0x44) != 1 || (Rd<u8>(view, 0x50) & 2) == 0) {
            continue;
        }
        if (s->initial_count != 0xffffffffu && in.gds_base + index * 4ull + 4 <= (64u << 10)) {
            d.gds_inits.push_back({in.gds_base + index * 4ull, s->initial_count});
        }
    }
    if (v.has_flat && v.async) { // C8 async: every slot of the shader's masks named, the staging table at least the shader's size
        bool named = static_cast<u32>(in.staging.size()) >= std::min<u32>(Rd<u16>(d.shader + 0x130, 0), 0x600);
        ForEachAsyncSlot(d.shader, [&](u32 kind, u32 slot) { named = named && GuardedObject(DescObject(in, kind, slot)) != 0; });
        if (!named) {
            return refuse(NativeWhy::FlatUnresolved);
        }
        if (build_flat) {
            const Core::NativeDraw::AsyncLayoutInputs inputs{.shader = d.shader,
                                                             .staging = in.staging.data(),
                                                             .staging_dwords = static_cast<u32>(in.staging.size()),
                                                             .counter_range = in.counter_range,
                                                             .gds_base = in.gds_base,
                                                             .immediate = in.immediate,
                                                             .global_table = in.global_table,
                                                             .slot = &DescSlotWord,
                                                             .self = &in};
            Core::NativeDraw::BuildAsyncLayoutFrom(inputs, false, t_native_flat);
            if (t_native_flat.unsupported_types != 0) {
                return refuse(NativeWhy::FlatUnresolved);
            }
            d.flat = &t_native_flat;
            c_native_flat_built.fetch_add(1, std::memory_order_relaxed);
        }
    } else if (v.has_flat) {
        bool named = FlatTypesKnown(d.shader);
        ForEachFlatSlot(d.shader, [&](u32 kind, u32 slot) { named = named && DescObject(in, kind, slot) != 0; });
        if (!named) {
            return refuse(NativeWhy::FlatUnresolved); // (a slot the tables hold that the description does not name, or an input that needs a context)
        }
        if (build_flat) {
            Core::NativeDraw::SlotReader reader{};
            reader.slot = &DescSlotWord, reader.self = &in;
            Core::NativeDraw::BuildUserLayoutFrom(reader, 5, d.shader, 0x28, false, t_native_flat);
            if (t_native_flat.unsupported_types != 0) {
                return refuse(NativeWhy::FlatUnresolved);
            }
            d.flat = &t_native_flat;
            c_native_flat_built.fetch_add(1, std::memory_order_relaxed);
        }
    }
    return true;
}
bool DecodeFromDesc(const DispatchDesc& in, const Variant& v, bool build_flat, Decoded& d, NativeWhy& why) {
    const auto refuse = [&](NativeWhy w) {
        why = w;
        return false;
    };
    d.Reset();
    d.native = &in;
    d.shader = in.cs.object;
    d.async = v.async;
    d.gds_base = in.gds_base;
    if (in.args.object != 0) {
        const u64 buffer = GuardedObject(in.args.object);
        const u64 args = buffer != 0 ? (static_cast<u64>(Rd<u32>(buffer, 0x30)) & 0xfffffff8ull) | (static_cast<u64>(Rd<u32>(buffer, 0x34)) & 0xff) << 32 : 0;
        if (args == 0) {
            return refuse(NativeWhy::SlotMissing);
        }
        d.indirect_address = args + in.args_offset;
    } else {
        d.x = in.x, d.y = in.y, d.z = in.z;
    }
    for (const Source& src : v.buffers) {
        u64 object = 0;
        std::span<const u8> owned{};
        if (src.cls == Source::Class::Slot) {
            const SlotRef* s = FindRef(in, src.kind, src.slot);
            if (s == nullptr) {
                return refuse(NativeWhy::SlotMissing);
            }
            if (src.kind == 3) {
                object = GuardedObject(s->cb.buffer.object);
                if (s->cb.kind == ConstRange::Kind::Owned) {
                    if (s->cb.size == 0 || static_cast<u64>(s->cb.offset) + s->cb.size > in.constants.size()) {
                        return refuse(NativeWhy::Unsupported);
                    }
                    owned = std::span<const u8>{in.constants.data() + s->cb.offset, s->cb.size};
                } else if (s->cb.kind == ConstRange::Kind::Engine && object != 0) {
                    ++d.engine_cbs; // (still the engine's renamed memory)
                } else {
                    return refuse(NativeWhy::SlotMissing);
                }
            } else if ((object = GuardedObject(s->object.object)) == 0) {
                return refuse(NativeWhy::SlotMissing);
            }
        } else if (src.cls != Source::Class::ProgramConstant && src.cls != Source::Class::Special) {
            return refuse(NativeWhy::Unsupported); // (unmapped: a captured dispatch is skipped for it)
        }
        d.buffers.push_back(object);
        d.owned.push_back(owned);
    }
    for (const Source& src : v.images) {
        const SlotRef* s = src.cls == Source::Class::Slot ? FindRef(in, src.kind, src.slot) : nullptr;
        const u64 object = s != nullptr ? GuardedObject(s->object.object) : 0;
        if (object == 0) {
            return refuse(src.cls == Source::Class::Slot ? NativeWhy::SlotMissing : NativeWhy::Unsupported);
        }
        d.images.push_back(object);
    }
    for (const Source& src : v.samplers) {
        const SlotRef* s = src.cls == Source::Class::Slot ? FindRef(in, src.kind, src.slot) : nullptr;
        const u64 object = s != nullptr ? GuardedObject(s->object.object) : 0;
        if (object == 0) {
            return refuse(src.cls == Source::Class::Slot ? NativeWhy::SlotMissing : NativeWhy::Unsupported);
        }
        d.samplers.push_back(object);
    }
    return FinishDispatchDecode(in,v,build_flat,d,why);
}
thread_local Decoded t_skin_issue;
bool SameBindings(const Decoded& a, const Decoded& b) {
    if(a.shader!=b.shader || a.async!=b.async || a.native!=b.native || a.indirect_address!=b.indirect_address ||
       a.x!=b.x || a.y!=b.y || a.z!=b.z || a.gds_base!=b.gds_base || a.engine_cbs!=b.engine_cbs ||
       a.buffers!=b.buffers || a.images!=b.images || a.samplers!=b.samplers || a.owned.size()!=b.owned.size())return false;
    for(size_t i=0;i<a.owned.size();++i)
        if(a.owned[i].data()!=b.owned[i].data() || a.owned[i].size()!=b.owned[i].size())return false;
    return true;
}
/// A decoded native dispatch forgets its description on every exit (no span into the caller's constants outlives the call)
struct ForgetNative {
    Decoded& d;
    ~ForgetNative() {
        d.native = nullptr, d.flat = nullptr;
        d.owned.clear();
    }
};
/// The C8 record's dispatch arguments: groups (x, y; z in `groups_z`) or, indirect, none (the arguments' address is a binding). `groups_z` and `kind` exist
/// once native_c8.h has the dispatch form of DrawArgs (contract section 3); until then z and the kind are in the state words only.
template <typename A>
void SetDispatchArgs(A& a, bool indirect, u32 x, u32 y, u32 z) {
    a.vertices = indirect ? 0u : x;
    a.instances = indirect ? 0u : y;
    a.first = 0;
    if constexpr (requires { a.groups_z; a.kind; }) {
        a.groups_z = indirect ? 0u : z;
        a.kind = static_cast<decltype(a.kind)>(indirect ? 2 : 1);
    }
}
/// C8f: the canonical record of a decoded dispatch (contract section 3), built before anything is resolved; it reads engine objects and constant bytes only.
/// Both sides read the same things: a captured dispatch's slots through SlotObject (the context), a native one's from the description. Content only.
thread_local std::vector<u8> t_canonical_bytes;
void Canonical(const Decoded& d, const Variant& v, u64 variant_key, Core::C8::DrawRecord& r) {
    using Core::C8::BindKind;
    const bool indirect = d.indirect_address != 0;
    // the counter starts: Record's filter over the context, or the decoded ones
    boost::container::small_vector<std::pair<u64, u32>, 8> gds;
    u32 gds_base = d.gds_base;
    if (d.ctx != 0) { // (the async context: base + 0x22f8, views + 0x2118, starts + 0x2158, as Submit reads them)
        gds_base = Rd<u32>(d.ctx, d.async ? 0x22f8 : 0x130b8);
        const u64 uavs = d.async ? 0x2118 : 0x2098, inits = d.async ? 0x2158 : 0x20d8;
        for (u32 mask = Rd<u32>(d.shader, 0x100), index = 0; mask != 0 && index < 8; mask >>= 1, ++index) {
            const u64 view = (mask & 1) != 0 ? Rd<u64>(d.ctx, uavs + index * 8) : 0;
            if (view == 0 || !IsHeapPointer(view) || Rd<u32>(view, 0x44) != 1 || (Rd<u8>(view, 0x50) & 2) == 0) {
                continue;
            }
            if (const u32 init = Rd<u32>(d.ctx, inits + index * 4); init != 0xffffffffu && gds_base + index * 4ull + 4 <= (64u << 10)) {
                gds.push_back({gds_base + index * 4ull, init});
            }
        }
    } else {
        gds.assign(d.gds_inits.begin(), d.gds_inits.end());
    }
    r.vs = v.info ? v.info->pgm_hash : 0ull;
    r.ps = 0;
    std::array<u32, 24> w{};
    w[0] = 0x10u | (indirect ? 1u : 0u);
    w[1] = indirect ? 0u : d.x, w[2] = indirect ? 0u : d.y, w[3] = indirect ? 0u : d.z; // (the game's groups, before the wide-loop patches)
    w[4] = d.async ? 1u : 0u;
    w[5] = gds.empty() ? 0u : gds_base;
    w[6] = static_cast<u32>(variant_key), w[7] = static_cast<u32>(variant_key >> 32);
    for (u32 k = 0; k < gds.size() && k < 8; ++k) {
        w[8 + k * 2] = static_cast<u32>(gds[k].first), w[9 + k * 2] = gds[k].second;
    }
    r.SetState(w.data(), static_cast<u32>(w.size()));
    r.state_hash = Core::C8::Hash64(w.data(), sizeof(w));
    r.binding_count = 0;
    r.overflow = false;
    const auto id_of = [](u64 object) -> u64 { return object != 0 ? Rd<u64>(object, 0x10) : 0; };
    const auto gen_of = [](u64 object) -> u64 { return object != 0 ? Core::Vkb::ObjectPointerGen(object) : 0; };
    const auto add = [&](u32 slot, BindKind kind, u64 handle, u64 generation, u64 offset, u64 size) {
        (void)r.AddBinding(Core::C8::Binding{static_cast<u16>(slot), static_cast<u8>(kind), handle, generation, offset, size});
    };
    std::vector<u8>& bytes = t_canonical_bytes;
    bytes.clear();
    boost::container::small_vector<u64, 8> range_ids; ///< per constant range: the engine object's id (MixRangeIdentity)
    for (u32 i = 0; i < v.buffers.size(); ++i) {
        const Source& src = v.buffers[i];
        const bool written = v.info && i < v.info->buffers.size() && v.info->buffers[i].is_written;
        if (src.cls == Source::Class::ProgramConstant) {
            add(0x900, BindKind::Other, src.address, 0, 0, src.size);
            continue;
        }
        if (src.cls == Source::Class::Special) {
            const auto type = v.info && i < v.info->buffers.size() ? v.info->buffers[i].buffer_type : VkbShader::BufferType::Guest;
            if (type == VkbShader::BufferType::GdsBuffer) {
                add(0x700, BindKind::Other, 0, 0, 0, 64u << 10);
            } else if (type == VkbShader::BufferType::Flatbuf && d.async) {
                u32 n = 0;
                const u64 h = AsyncFlatIdentity(d, n);
                add(0x800, BindKind::Other, h, 0, 0, n);
            } else if (type == VkbShader::BufferType::Flatbuf) { // pointer-free: the identity of every slot the tables hold for the shader, in usage order
                u64 h = 0xcbf29ce484222325ull;
                u32 n = 0;
                ForEachFlatSlot(d.shader, [&](u32 kind, u32 slot) {
                    const u64 id = id_of(FlatObject(d, kind, slot));
                    h = (h ^ (u64{kind} << 8 | slot)) * 0x100000001b3ull;
                    h = (h ^ id) * 0x100000001b3ull;
                    ++n;
                });
                add(0x800, BindKind::Other, h, 0, 0, n);
            } // (shared memory: derived from the groups, not recorded)
            continue;
        }
        if (src.cls != Source::Class::Slot) {
            continue;
        }
        const u64 object = ObjectOf(d, v, d.buffers, i, src);
        if (src.kind == 3) {
            const std::span<const u8> owned = i < d.owned.size() ? d.owned[i] : std::span<const u8>{};
            const u8* data = nullptr;
            u32 size = 0;
            if (!owned.empty()) {
                data = owned.data(), size = static_cast<u32>(owned.size());
            } else if (object != 0) { // where the engine renamed it (Submit's address and size)
                const u64 address = static_cast<u64>(Rd<u32>(object, 0x60)) | static_cast<u64>(Rd<u32>(object, 0x64) & 0xffu) << 32;
                const u32 n = Rd<u32>(object, 0x180);
                if (address != 0 && n != 0 && n <= 65536) {
                    data = reinterpret_cast<const u8*>(address), size = n;
                }
            }
            add(3u << 8 | src.slot, BindKind::UniformBuffer, 0, 0, 0, size);
            const size_t at = bytes.size();
            bytes.resize(at + sizeof(u32) + size);
            std::memcpy(bytes.data() + at, &size, sizeof(u32));
            if (size != 0) {
                std::memcpy(bytes.data() + at + sizeof(u32), data, size);
            }
            range_ids.push_back(id_of(object));
            continue;
        }
        u64 offset = 0, size = 0;
        const bool view = object != 0 && ((src.kind == 1 && (Rd<u32>(object, 0x44) == 1 || Rd<u32>(object, 0x44) == 0xb)) || (src.kind == 4 && Rd<u32>(object, 0x44) == 1));
        if (view) { // the view's range of its buffer (Submit's bind_object)
            const u64 buffer = Rd<u64>(object, 0x30);
            const u64 buffer_bytes = buffer != 0 ? Rd<u32>(buffer, 0x180) : 0;
            size = buffer_bytes;
            Core::Vkb::ViewRange(object, src.kind == 1, buffer, buffer_bytes, offset, size);
        }
        add(u32{src.kind} << 8 | src.slot, BindKind::StorageBuffer, id_of(object), gen_of(object), offset | (written ? 1ull << 63 : 0), size);
    }
    for (u32 i = 0; i < v.images.size(); ++i) {
        const Source& src = v.images[i];
        const u64 object = src.cls == Source::Class::Slot ? ObjectOf(d, v, d.images, i, src) : 0;
        const bool written = v.info && i < v.info->images.size() && v.info->images[i].is_written;
        add(u32{src.kind} << 8 | src.slot, BindKind::Texture, id_of(object), gen_of(object), written ? 1 : 0, 0);
    }
    for (u32 i = 0; i < v.samplers.size(); ++i) {
        const Source& src = v.samplers[i];
        const u64 object = src.cls == Source::Class::Slot ? ObjectOf(d, v, d.samplers, i, src) : 0;
        const bool compare = v.info && i < v.info->samplers.size() && v.info->samplers[i].is_depth;
        add(2u << 8 | src.slot, BindKind::Sampler, id_of(object), gen_of(object), compare ? 1 : 0, 0);
    }
    if (indirect) {
        add(0xa00, BindKind::Other, d.indirect_address, 0, 0, 12);
    }
    r.SetConstants(bytes.data(), static_cast<u32>(bytes.size()));
    for (u32 k = 0; k < range_ids.size(); ++k) {
        (void)r.MixRangeIdentity(k, range_ids[k]); // (a different engine object is a difference even with equal bytes; owned ranges name it in ConstRange::buffer)
    }
    SetDispatchArgs(r.args, indirect, d.x, d.y, d.z);
}
void ReferenceRecord(const Decoded& d, const Variant& v, Core::C8::PassRecord& sink) {
    Canonical(d, v, v.async ? AsyncVariantKey(d.ctx, d.shader) : VariantKey(d.ctx, d.shader), sink.AddDraw());
    c_native_reference_records.fetch_add(1, std::memory_order_relaxed);
}
/// The debug kill switches of Dispatch (TLG_VKB_TEST_SKIP_HASHES, TestDelay::SkipDispatch, TLG_VKB_NO_RECORD), in that order. True: the dispatch is not recorded.
bool DebugSkip(const Variant& v, u32 x, u32 y, u32 z, bool indirect) {
    static const bool no_record = [] { const char* e = std::getenv("TLG_VKB_NO_RECORD"); return e != nullptr && *e == '1'; }(); // kill experiment: compile only (V3a)
    // note 71 bound only: TLG_VKB_TEST_SKIP_HASHES=hex,... skips the device-context dispatches of those shaders (the async ones: TLG_VKB_TEST_SKIP_ASYNC_HASHES); the picture is wrong
    static const std::vector<u64> skip_device = [] {
        std::vector<u64> out;
        if (const char* e = std::getenv("TLG_VKB_TEST_SKIP_HASHES")) {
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
    if (!skip_device.empty() && v.info && std::find(skip_device.begin(), skip_device.end(), v.info->pgm_hash) != skip_device.end()) {
        return true;
    }
    if (Core::TestDelay::SkipDispatch(u64{x} * y * z, indirect, v.info ? v.info->pgm_hash : 0)) { // K3 kill experiment only (off unless set)
        return true;
    }
    return no_record;
}
/// note 34 bound only (TLG_VKB_NO_ASYNC_DISPATCH=1): no dispatch of the async context is recorded
bool NoAsyncDispatch() {
    static const bool no_async = [] { const char* e = std::getenv("TLG_VKB_NO_ASYNC_DISPATCH"); return e != nullptr && e[0] == '1'; }();
    return no_async;
}
/// The debug kill switches of DispatchAsync after its variant (TLG_VKB_TEST_SKIP_ASYNC_HASHES, TestDelay::SkipDispatch), in that order. True: not recorded.
bool DebugSkipAsync(const Variant& v, u32 x, u32 y, u32 z) {
    // note 39 bound only: TLG_VKB_TEST_SKIP_ASYNC_HASHES=hex,hex,... skips the async dispatches of those shaders (the picture is wrong)
    static const std::vector<u64> skip_hashes = [] {
        std::vector<u64> out;
        if (const char* e = std::getenv("TLG_VKB_TEST_SKIP_ASYNC_HASHES")) {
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
    if (!skip_hashes.empty() && v.info && std::find(skip_hashes.begin(), skip_hashes.end(), v.info->pgm_hash) != skip_hashes.end()) {
        return true;
    }
    return Core::TestDelay::SkipDispatch(u64{x} * y * z, false, v.info ? v.info->pgm_hash : 0); // K3 kill experiment only (off unless set)
}

} // namespace

void Dispatch(u64 ctx, u32 x, u32 y, u32 z, u64 indirect_address) {
    c_dispatches.fetch_add(1, std::memory_order_relaxed);
    const u64 shader = Rd<u64>(ctx, 0x4670);
    if (shader == 0 || Rd<u64>(shader, 0x120) == 0) {
        c_no_shader.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (indirect_address == 0 && (x == 0 || y == 0 || z == 0)) {
        return;
    }
    const u64 k0 = DispatchTimesOn() ? NowNs() : 0;
    const u64 key = VariantKey(ctx, shader);
    if (DispatchTimesOn()) {
        c_key_ns.fetch_add(NowNs() - k0, std::memory_order_relaxed);
    }
    std::scoped_lock lock{mutex};
    if (!Ready()) {
        return;
    }
    auto [it, fresh] = variants.try_emplace(key);
    if (!fresh) {
        c_found.fetch_add(1, std::memory_order_relaxed);
    } else {
        it->second = std::make_unique<Variant>();
        if (++variants_per_shader[Rd<u64>(shader, 0x10)] == 1) {
            DevLog::Count(DevLog::Kind::ComputeShaderBindings); // the shaders the developer dump "vkb bindings" describes
        }
        Compile(ctx, shader, *it->second);
    }
    if (!it->second->ok) {
        c_skip_not_compiled.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (Core::FrameWalk::DebuggerMode() && it->second->info) [[unlikely]] { // note 89: the shaders of the scene for the freeze
        Core::Vkb::ShaderDump::NoteDispatch(it->second->info->pgm_hash, it->second->async);
    }
    if (!DebugSkip(*it->second, x, y, z, indirect_address != 0)) { // (the skip list, the K3 skip, TLG_VKB_NO_RECORD: in that order)
        Record(ctx, shader, *it->second, x, y, z, indirect_address);
    }
}

void DispatchAsync(u64 jcc, u32 x, u32 y, u32 z) {
    c_async_dispatches.fetch_add(1, std::memory_order_relaxed);
    if (NoAsyncDispatch()) { // note 34 bound only: what overlap could hide
        return;
    }
    const u64 shader = Rd<u64>(jcc, 0x1d10);
    if (shader == 0 || !IsHeapPointer(shader) || Rd<u64>(shader, 0x120) == 0 || x == 0 || y == 0 || z == 0) {
        c_no_shader.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const u64 key = AsyncVariantKey(jcc, shader);
    std::scoped_lock lock{mutex};
    if (!Ready()) {
        return;
    }
    auto [it, fresh] = variants.try_emplace(key);
    if (!fresh) {
        c_found.fetch_add(1, std::memory_order_relaxed);
    } else {
        it->second = std::make_unique<Variant>();
        it->second->async = true;
        if (++variants_per_shader[Rd<u64>(shader, 0x10)] == 1) {
            DevLog::Count(DevLog::Kind::ComputeShaderBindings); // the shaders the developer dump "vkb bindings" describes
        }
        Compile(jcc, shader, *it->second);
        if (!it->second->ok && (it->second->layout.unsupported_types >> 31) != 0) {
            c_async_unsupported.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (!it->second->ok) {
        c_skip_not_compiled.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (Core::FrameWalk::DebuggerMode() && it->second->info) [[unlikely]] { // note 89: the shaders of the scene for the freeze
        Core::Vkb::ShaderDump::NoteDispatch(it->second->info->pgm_hash, it->second->async);
    }
    if (DebugSkipAsync(*it->second, x, y, z)) { // (the async skip list, the K3 skip: in that order)
        return;
    }
    Record(jcc, shader, *it->second, x, y, z, 0);
}

/// (with TLG_VKB_STAMPS=1: the timed dispatches of one cull program, the game's and ours apart)
nlohmann::json CullTimeReport(u32 program) {
    std::scoped_lock lock{timed_mutex};
    const auto& c = cull_time[program];
    return {{"game_ns", c[0].ns}, {"game_n", c[0].n}, {"ours_ns", c[1].ns}, {"ours_n", c[1].n}};
}
/// (with TLG_VKB_STAMPS=1: the timed dispatches of the occlusion's four programs, the game's commands and ours apart)
nlohmann::json OcclusionTimeReport() {
    std::scoped_lock lock{timed_mutex};
    static constexpr std::array<const char*, 4> names{"tile_cull", "capsules", "blur_x", "blur_y"};
    nlohmann::json out = nlohmann::json::object();
    for (u32 i = 0; i < 4; ++i) {
        const auto& c = occlusion_time[i];
        out[names[i]] = {{"game_ns", c[0].ns}, {"game_n", c[0].n}, {"ours_ns", c[1].ns}, {"ours_n", c[1].n}};
    }
    return out;
}
/// (with TLG_VKB_STAMPS=1: the timed dispatches of the fog's three programs, the game's and ours apart)
nlohmann::json FogTimeReport() {
    std::scoped_lock lock{timed_mutex};
    static constexpr std::array<const char*, 3> names{"volume", "rasterize", "aberration"};
    nlohmann::json out = nlohmann::json::object();
    for (u32 i = 0; i < 3; ++i) {
        const auto& c = fog_time[i];
        out[names[i]] = {{"game_ns", c[0].ns}, {"game_n", c[0].n}, {"ours_ns", c[1].ns}, {"ours_n", c[1].n}};
    }
    return out;
}
nlohmann::json PostTimeReport() {
    std::scoped_lock lock{timed_mutex};
    static constexpr std::array<const char*, 8> names{"bright", "x", "y", "add", "dof_y", "dof_x", "post1", "post2"};
    nlohmann::json out = nlohmann::json::object();
    for (u32 i = 0; i < names.size(); ++i) {
        const auto& c = post_time[i];
        out[names[i]] = {{"game_ns", c[0].ns}, {"game_n", c[0].n}, {"ours_ns", c[1].ns}, {"ours_n", c[1].n}};
    }
    return out;
}
nlohmann::json GpuTimeReport() {
    std::scoped_lock lock{timed_mutex};
    std::vector<std::pair<u64, ShaderTime>> all(shader_time.begin(), shader_time.end());
    std::sort(all.begin(), all.end(), [](const auto& a, const auto& b) { return a.second.ns > b.second.ns; });
    nlohmann::json top = nlohmann::json::array();
    const double frames = static_cast<double>(std::max<u64>(Core::Vkb::GraphicsSubmits(), 1));
    for (size_t i = 0; i < all.size() && i < (Core::Vkb::Census::On() ? 200u : 15u); ++i) {
        const ShaderTime& st = all[i].second;
        top.push_back({{"shader_id", all[i].first}, {"pgm_hash", fmt::format("{:#x}", st.pgm_hash)}, {"ms_per_frame", static_cast<double>(st.ns) / 1e6 / frames},
                       {"dispatches", st.count}, {"indirect", st.indirect}, {"us_mean", static_cast<double>(st.ns) / 1e3 / static_cast<double>(st.count)},
                       {"us_max", static_cast<double>(st.max_ns) / 1e3}, {"groups_of_max", fmt::format("{}x{}x{}", st.max_x, st.max_y, st.max_z)}});
    }
    return {{"frames", Core::Vkb::GraphicsSubmits()}, {"timed_submissions", timed_submits}, {"dispatch_ms_per_frame", static_cast<double>(timed_ns) / 1e6 / frames},
            {"worst_submission_ms", static_cast<double>(timed_submit_max_ns) / 1e6}, {"top_shaders", top}};
}

nlohmann::json ArmFrameDump(u32 submits, u32 min_width, u32 max_images) {
    std::scoped_lock lock{frame_dump.mutex};
    frame_dump.from = Core::Vkb::GraphicsSubmits() + 1;
    frame_dump.to = frame_dump.from + std::max(submits, 1u);
    frame_dump.min_width = min_width, frame_dump.max_images = std::max(max_images, 1u);
    frame_dump.images = 0, frame_dump.dispatches = 0;
    frame_dump.seen.clear();
    frame_dump.log.clear();
    frame_dump.armed.store(true, std::memory_order_relaxed);
    return {{"armed_from_submit", frame_dump.from}, {"to_submit", frame_dump.to}, {"min_width", min_width}, {"max_images", frame_dump.max_images},
            {"folder", (Common::FS::GetUserPath(Common::FS::PathType::LogDir) / "vkb_image_dump").string()}};
}

void FrameDone() {
    if (!Stream::Ready()) {
        return;
    }
    const std::vector<Stream::Stamps> finished = Stream::FinishedStamps();
    if (finished.empty()) {
        return;
    }
    std::scoped_lock lock{timed_mutex};
    for (const Stream::Stamps& f : finished) {
        u64 ns_total = 0;
        for (const Timed& t : frame_timed) {
            if (t.generation != f.generation || t.begin + 1 >= f.ns.size() || f.ns[t.begin + 1] < f.ns[t.begin]) {
                continue;
            }
            const u64 ns = f.ns[t.begin + 1] - f.ns[t.begin];
            ns_total += ns;
            ShaderTime& st = shader_time[t.shader_id];
            st.pgm_hash = t.pgm_hash;
            st.ns += ns;
            ++st.count;
            st.indirect += t.indirect ? 1 : 0;
            if (ns > st.max_ns) {
                st.max_ns = ns, st.max_x = t.x, st.max_y = t.y, st.max_z = t.z;
            }
            if (const u64 low = t.pgm_hash & 0xffffffffull; low == WideLoopShader2 || low == WideLoopShaders[0]) {
                CullTime& c = cull_time[low == WideLoopShaders[0]][t.own != 0];
                c.ns += ns, ++c.n;
            } else if (const auto it = std::find(OcclusionPrograms.begin(), OcclusionPrograms.end(), static_cast<u32>(low)); it != OcclusionPrograms.end()) {
                CullTime& c = occlusion_time[it - OcclusionPrograms.begin()][t.typed];
                c.ns += ns, ++c.n;
            } else if (const auto f = std::find(FogPrograms.begin(), FogPrograms.end(), static_cast<u32>(low)); f != FogPrograms.end()) {
                CullTime& c = fog_time[f - FogPrograms.begin()][t.typed];
                c.ns += ns, ++c.n;
            } else if (const auto p = std::find(PostPrograms.begin(), PostPrograms.end(), static_cast<u32>(low)); p != PostPrograms.end()) {
                CullTime& c = post_time[p - PostPrograms.begin()][t.typed];
                c.ns += ns, ++c.n;
            }
        }
        std::erase_if(frame_timed, [&](const Timed& t) { return t.generation <= f.generation; });
        timed_ns += ns_total;
        timed_submit_max_ns = std::max(timed_submit_max_ns, ns_total);
        ++timed_submits;
    }
}

u64 VariantsWithAWindow() {
    std::scoped_lock lock{mutex};
    u64 n = 0;
    for (const auto& [key, var] : variants) {
        if (var) {
            for (const auto& w : var->windows) {
                if (w.valid) {
                    ++n;
                    break;
                }
            }
        }
    }
    return n;
}

namespace {
/// C8f: the typed entry's counters (compute report "native")
nlohmann::json NativeReport() {
    nlohmann::json refused = nlohmann::json::object();
    for (u32 i = 0; i < NativeWhyNames.size(); ++i) {
        refused[NativeWhyNames[i]] = c_native_refused[i].load();
    }
    return {{"dispatches", c_native_dispatches.load()},
            {"async_dispatches", c_native_async_dispatches.load()},
            {"refused", refused},
            {"submit_failed", c_native_submit_failed.load()},
            {"injected_drops", c_native_injected.load()},
            {"drop_by", [] { nlohmann::json j; for (size_t i = 1; i < c_native_drop_by.size(); ++i) { j[DispatchDropName(static_cast<DispatchDrop>(i))] = c_native_drop_by[i].load(); } return j; }()},
            {"owned_bytes", c_native_owned_bytes.load()},
            {"engine_constants", c_native_engine_constants.load()},
            {"flat_built", c_native_flat_built.load()},
            {"reference_records", c_native_reference_records.load()}};
}
} // namespace

nlohmann::json Report() {
    const u64 compiled = c_compiled.load(), dispatches = c_dispatches.load();
    u64 shaders = 0, most = 0;
    {
        std::scoped_lock lock{mutex};
        shaders = variants_per_shader.size();
        for (const auto& [id, n] : variants_per_shader) {
            most = std::max<u64>(most, n);
        }
    }
    return {{"dispatches", dispatches},
            {"variant_found", c_found.load()},
            {"shaders", shaders},
            {"most_variants_of_one_shader", most},
            {"compiled", compiled},
            {"native_cull", {{"on", NativeCullOn()}, {"modules", c_native_cull_modules.load()}, {"dispatches", c_native_cull_dispatches.load()}, {"failed", c_native_cull_failed.load()}}},
            {"wide_cull2", {{"patched", WideCull2Patch()}, {"live", Core::TestDelay::WideCull2()}, {"modules", c_wide2_modules.load()}, {"dispatches", c_wide2_dispatches.load()}, {"failed", c_wide2_failed.load()}}},
            {"failed", c_failed.load()},
            {"failed_unsupported_input_type", c_failed_unsupported_input.load()},
            {"failed_translation", c_failed_translation.load()},
            {"failed_pipeline", c_failed_pipeline.load()},
            {"failed_too_many_bindings", c_too_many_bindings.load()},
            {"compile_ms_mean", compiled ? static_cast<double>(c_compile_ns.load()) / 1e6 / static_cast<double>(compiled) : 0.0},
            {"variant_key_us_mean", dispatches ? static_cast<double>(c_key_ns.load()) / 1e3 / static_cast<double>(dispatches) : 0.0},
            {"no_shader", c_no_shader.load()},
            {"buffers", {{"slot", c_buf_slot.load()}, {"special", c_buf_special.load()}, {"program_constant", c_buf_constant.load()}, {"unmapped", c_buf_unmapped.load()}}},
            {"images", {{"slot", c_img_slot.load()}, {"unmapped", c_img_unmapped.load()}}},
            {"samplers", {{"slot", c_smp_slot.load()}, {"unmapped", c_smp_unmapped.load()}}},
            {"recorded", c_recorded.load()},
            {"recorded_indirect", c_indirect.load()},
            {"write_windows", {{"on", WriteWindowsOn()}, {"narrowed", c_window_narrowed.load()}, {"kept_whole", c_window_whole.load()}, {"empty", c_window_empty.load()}, {"variants_with_a_window", VariantsWithAWindow()}}},
            {"m4_sphere", {{"on",SphereOn()},{"recorded",sphere_recorded.load()},{"fallback",sphere_fallback.load()},{"gpu",CullTimeReport(0)}}},
            {"m4_ao", [] { auto j = Core::OcclusionOwn::Report(); j["gpu"] = OcclusionTimeReport(); return j; }()},
            {"m4_post", [] { auto j = Core::PostOwn::Report(); if (Core::PostOwn::Mode()) j["gpu"] = PostTimeReport(); return j; }()},
            {"m4_fog", [] { auto j = Core::FogOwn::Report(); j["gpu"] = FogTimeReport(); return j; }()},
            {"m4_facing", {{"on",FacingOn()},{"live",Core::TestDelay::M4Facing()},{"recorded",facing_recorded.load()},{"fallback",facing_fallback.load()},{"off",facing_off.load()},{"gpu",CullTimeReport(1)}}},
            {"m4_plan", [] {
                 nlohmann::json j{{"on", PlanOn()}};
                 if (SurveyCounts()) j["count_sources"]=CountsSeen().Report();
                 for (std::size_t i = 0; i < PlannedPrograms.size(); ++i) {
                     const PlanCount& c = plan_counts[i];
                     if (c.agree.load() + c.differ.load() + c.refused.load() + c.indirect.load() == 0) continue;
                     auto& row = j["programs"][fmt::format("{:08x}", PlannedPrograms[i])];
                     row = {{"agree", c.agree.load()}, {"differ", c.differ.load()}, {"refused", c.refused.load()}, {"indirect", c.indirect.load()}};
                     if (frame_passes::IsParticle(PlannedPrograms[i])) row["multi_agree"] = c.multi_agree.load();
                 }
                 for (std::size_t i=0; i<extra_counts.size(); ++i) {
                     const auto& c=extra_counts[i];
                     if (!(c.agree.load() || c.refused.load() || c.differ.load() || c.indirect.load())) continue;
                     const auto& rule=compute_extra::Programs[i];
                     auto& row=j["extra_shapes"][fmt::format("{:08x}",rule.hash)];
                     row={{"agree",c.agree.load()},{"refused",c.refused.load()},{"differ",c.differ.load()},
                          {"indirect",c.indirect.load()}};
                     if (rule.basis==compute_extra::Basis::Batch) row["multi_agree"]=c.multi_agree.load();
                 }
                 return j;
             }()},
            {"m4_shapes", [] {
                 nlohmann::json j{{"dispatches_of_programs_left_out", plan_shapes.LeftOut()}};
                 for (const auto& [program, p] : plan_shapes.Programs()) {
                     auto& out = j["programs"][fmt::format("{:08x}", program)] = {{"dispatches", p.dispatches}, {"in_more_shapes", p.beyond}};
                     for (const auto& [shape, n] : p.shapes) out["shapes"][shape] = n;
                 }
                 return j;
             }()},
            {"async_census", Core::Vkb::Census::Report()},
            {"m4_particles", {{"on",ParticlesOn()},{"recorded",particle_recorded.load()},{"multi",particle_large.load()},
                              {"unpublished",particle_unpublished.load()},{"unsupported",particle_refused.load()},{"disagreed",particle_disagreed.load()}}},
            {"async", {{"dispatches", c_async_dispatches.load()}, {"recorded", c_async_recorded.load()}, {"layouts_not_known", c_async_unsupported.load()},
                       {"gds_counter_inits", c_gds_inits.load()}}},
            {"record_us_mean", c_recorded.load() ? static_cast<double>(c_record_ns.load()) / 1e3 / static_cast<double>(c_recorded.load()) : 0.0},
            {"flat_user_data_rebuilt", c_flat_rebuilt.load()},
            {"skipped", {{"not_compiled", c_skip_not_compiled.load()}, {"image_per_mip_bindings", c_skip_multi_binding.load()}, {"buffer", c_skip_buffer.load()},
                         {"image", c_skip_image.load()}, {"image_view_type", c_skip_image_type.load()}, {"sampler", c_skip_sampler.load()},
                         {"indirect_arguments", c_skip_indirect_args.load()}, {"shared_memory", c_skip_shared_memory.load()}, {"other_special", c_skip_special.load()}}},
            {"stream", Stream::Report()},
            {"gpu_time", GpuTimeReport()},
            {"native", NativeReport()}};
}

namespace {
thread_local DispatchResult t_last_dispatch_result{};
DispatchResult DispatchNativeExImpl(const DispatchDesc& desc, const Site& site);
} // namespace
const char* DispatchDropName(DispatchDrop d) {
    constexpr const char* n[] = {"none", "multi_binding", "special", "shared_memory", "buffer", "image", "sampler", "indirect_args", "injected"};
    static_assert(std::size(n) == static_cast<size_t>(DispatchDrop::Count));
    return d < DispatchDrop::Count ? n[static_cast<size_t>(d)] : "?";
}
Graphics::DropClass DispatchResult::Class() const {
    if (outcome != Graphics::DrawOutcome::Dropped) {
        return Graphics::DropClass::None;
    }
    return injected ? Graphics::DropClass::Injected : drop == DispatchDrop::Image ? Graphics::DropClass::Tolerated : Graphics::DropClass::Failure;
}
DispatchResult DispatchNativeEx(const DispatchDesc& desc, const Site& site) {
    t_last_dispatch_result = DispatchNativeExImpl(desc, site);
    if (t_last_dispatch_result.outcome == Graphics::DrawOutcome::Dropped) {
        c_native_drop_by[static_cast<size_t>(t_last_dispatch_result.drop)].fetch_add(1, std::memory_order_relaxed);
    }
    return t_last_dispatch_result;
}
DispatchResult LastDispatchResult() {
    return t_last_dispatch_result;
}
u64 NativeInjectedDrops() {
    return c_native_injected.load(std::memory_order_relaxed);
}
bool DispatchNative(const DispatchDesc& desc, Site site) {
    return DispatchNativeEx(desc, site).Issued();
}
namespace {
DispatchResult DispatchNativeExImpl(const DispatchDesc& desc, const Site& site) {
    DispatchResult r{};
    t_dispatch_drop = DispatchDrop::None;
    if (Graphics::ConsumeInjectDrop()) [[unlikely]] { // the test hook (per thread, shared with draws): the checks run; then a drop, nothing resolved or enqueued
        NativeWhy w = NativeWhy::Unsupported;
        if (!CanDispatchNative(desc, &w)) {
            c_native_refused[std::min<size_t>(static_cast<size_t>(w), c_native_refused.size() - 1)].fetch_add(1, std::memory_order_relaxed);
            r.why = w;
            return r;
        }
        c_native_submit_failed.fetch_add(1, std::memory_order_relaxed);
        c_native_injected.fetch_add(1, std::memory_order_relaxed);
        r.outcome = Graphics::DrawOutcome::Dropped, r.drop = DispatchDrop::Injected, r.injected = true, r.job_key = Graphics::NextNativeKey();
        return r;
    }
    const auto recorded = [&r](bool killed) {
        r.outcome = Graphics::DrawOutcome::Recorded, r.killed = killed, r.job_key = Graphics::NextNativeKey();
        return r;
    };
    const bool async = desc.queue == DispatchDesc::Queue::Async;
    // issue 74: the device context's queue, as TakeDispatchImpl sets it; an async dispatch's game queue, as TagAsc sets it (its jobs are held until that
    // queue's submit, in stream order, as the captured dispatch's)
    const Core::Vkb::QueueScope queue_scope{async ? desc.async_queue : Core::Vkb::GraphicsQueue};
    if (async && NoAsyncDispatch()) {
        return recorded(true); // (a kill experiment: skipped as a captured async dispatch would be)
    }
    const u64 base = Core::NativeDraw::ImageBase();
    Core::Vkb::WorkCensus::Note("dispatch_native", base != 0 && site.ghidra != 0 ? base + site.ghidra - 0x1000000 : 0); // ("dispatch" stays the bypass count)
    std::scoped_lock lock{mutex};
    Variant* v = nullptr;
    u64 key = 0;
    NativeWhy why = NativeWhy::NotReady;
    // Always check generations and the current variant under the lock.
    const bool ready=Ready() && CanDispatchNativeLocked(desc,v,key,why);
    auto* cached=binding_trial::Pending::current;
    bool use=ready && cached && cached->desc==&desc && cached->variant==v && cached->key==key &&
             t_skin_issue.native==&desc && !desc.args.object;
    if(use && binding_trial::verify) {
        Decoded baseline;
        ++binding_trial::checked;
        if(!DecodeFromDesc(desc,*v,false,baseline,why) || !SameBindings(t_skin_issue,baseline)){
            ++binding_trial::wrong;
            use=false;
        }
    }
    Decoded& issued=use?t_skin_issue:t_decoded;
    const ForgetNative forget{issued};
    binding_trial::Timer watch(binding_trial::decode,cached && cached->desc==&desc);
    const bool ok=ready && (use ? FinishDispatchDecode(desc,*v,true,issued,why) : DecodeFromDesc(desc,*v,true,issued,why));
    watch.stop();
    if(use && binding_trial::meters)++binding_trial::reused;
    if (!ok) {
        c_native_refused[std::min<size_t>(static_cast<size_t>(why), c_native_refused.size() - 1)].fetch_add(1, std::memory_order_relaxed);
        r.why = why;
        return r; // nothing was resolved, allocated or enqueued
    }
    c_native_engine_constants.fetch_add(issued.engine_cbs, std::memory_order_relaxed);
    if (async ? DebugSkipAsync(*v, issued.x, issued.y, issued.z) : DebugSkip(*v, issued.x, issued.y, issued.z, issued.indirect_address != 0)) {
        return recorded(true); // (a kill experiment: skipped as a captured dispatch would be)
    }
    if (!Submit(issued, *v)) {
        c_native_submit_failed.fetch_add(1, std::memory_order_relaxed); // (dropped as a captured dispatch would be; the caller must not issue it again)
        r.outcome = Graphics::DrawOutcome::Dropped, r.drop = t_dispatch_drop == DispatchDrop::None ? DispatchDrop::Special : t_dispatch_drop;
        r.job_key = Graphics::NextNativeKey();
        return r;
    }
    c_native_dispatches.fetch_add(1, std::memory_order_relaxed);
    c_native_async_dispatches.fetch_add(async ? 1 : 0, std::memory_order_relaxed);
    return recorded(false);
}
} // namespace
bool InspectBuffers(const DispatchDesc& desc, BufferWrites& out, NativeWhy& why) {
    std::scoped_lock lock{mutex};
    Variant* v = nullptr;
    u64 key = 0;
    auto* p=binding_trial::Pending::current;
    const bool prepare=p && p->prepare && p->desc==&desc && !desc.args.object;
    if(prepare) {
        p->variant=nullptr;
        p->clear=[](){ t_skin_issue.Reset(); };
    }
    const ForgetNative forget{t_probe};
    if (!Ready() || !CanDispatchNativeLocked(desc, v, key, why) ||
        !DecodeFromDesc(desc, *v, false, prepare?t_skin_issue:t_probe, why)) return false;
    if(prepare){ p->variant=v; p->key=key; }
    why = NativeWhy::Unsupported;
    if (!v->info || v->buffers.size() > 31 || v->buffers.size() != v->info->buffers.size()) return false;
    out = {v->info->pgm_hash, u32(v->buffers.size()), u32(v->images.size()), u32(v->samplers.size())};
    for (const auto& image : v->info->images) if (image.is_written) return false;
    for (u32 i = 0; i < out.buffers; ++i) {
        if (!v->info->buffers[i].is_written) continue;
        const auto& src = v->buffers[i];
        if (src.cls != Source::Class::Slot || src.kind != 4 || src.slot >= 8) return false;
        out.mask |= 1u << i;
        out.uavs |= 1u << src.slot;
    }
    return out.mask != 0;
}
bool CanDispatchNative(const DispatchDesc& desc, NativeWhy* why) {
    std::scoped_lock lock{mutex};
    Variant* v = nullptr;
    u64 key = 0;
    NativeWhy w = NativeWhy::Unsupported;
    const ForgetNative forget{t_probe};
    const bool ok = CanDispatchNativeLocked(desc, v, key, w) && DecodeFromDesc(desc, *v, false, t_probe, w);
    if (!ok && why != nullptr) {
        *why = w;
    }
    return ok;
}
bool DescribeNative(const DispatchDesc& desc, Core::C8::DrawRecord& out) {
    std::scoped_lock lock{mutex};
    Variant* v = nullptr;
    u64 key = 0;
    NativeWhy why = NativeWhy::Unsupported;
    const ForgetNative forget{t_probe};
    if (!CanDispatchNativeLocked(desc, v, key, why) || !DecodeFromDesc(desc, *v, false, t_probe, why)) {
        return false;
    }
    Canonical(t_probe, *v, key, out);
    return true;
}
void SetReferenceSink(Core::C8::PassRecord* sink, bool async) {
    t_reference_sink = sink;
    t_reference_async = sink != nullptr && async;
}
u64 NativeSubmitFailed() {
    return c_native_submit_failed.load(std::memory_order_relaxed);
}

bool LanternCensusActive() {
    return LanternCensusOn();
}
void LanternDrawRead(u64 address, u64 size, u64 vs_hash, u64 ps_hash, u32 stage, u32 slot) {
    LanternDrawReadImpl(address, size, vs_hash, ps_hash, stage, slot);
}
} // namespace Core::Vkb::Compute
