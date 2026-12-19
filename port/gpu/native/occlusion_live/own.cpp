// SPDX-License-Identifier: GPL-2.0-or-later
#include "native/occlusion_live/own.h"
#include "native/occlusion_live/stage.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <fmt/format.h>
#include <nlohmann/json.hpp>
#include "native/frame_passes/occlusion.h"
#include "native/native_c8.h"
#include "native/native_debug_server.h"
#include "native/native_draw.h"
#include "native/native_test_delay.h"
#include "native/native_vkb_compute.h"
#include "native/native_vkb_graphics.h"
#include "native/native_vkb_objects.h"
#include "native/native_vkb_stream.h"

namespace Core::OcclusionOwn {
namespace {
namespace CG = Core::Vkb::Graphics;
namespace CP = Core::Vkb::Compute;
namespace O = Core::Vkb::Stream::Outcheck;

template <typename T>
T R(u64 address) {
    T value;
    std::memcpy(&value, reinterpret_cast<const void*>(address), sizeof(T));
    return value;
}
u64 Global(u64 ghidra) {
    return NativeDraw::ImageBase() + (ghidra - 0x1000000);
}
CG::ObjectRef Ref(u64 object) {
    if (object == 0) {
        return {};
    }
    return {.object = object, .id = R<u64>(object + 0x10), .pointer_gen = Core::Vkb::ObjectPointerGen(object)};
}
u32 FloatBits(u32 n) {
    const float f = static_cast<float>(n);
    u32 bits;
    std::memcpy(&bits, &f, 4);
    return bits;
}

constexpr std::array<bool, Commands> IsDraw{true, false, false, true, false, false, true};
constexpr u32 ConstantBytes = 0x1140;
constexpr u64 StageSite = 0x01c650a3; ///< S17b in the game's render function (census only)

struct Counters {
    std::atomic<u64> stages{}, ours_whole{}, ours_part{}, game_whole{}, switched_off{};
    std::array<std::atomic<u64>, Commands> ours{}, game{}, dropped{};
    std::atomic<u64> planned{}, barriers{};
    std::atomic<u64> checks{}, check_complete{}, check_incomplete{}, controls{};
    std::array<std::atomic<u64>, Commands> same{}, differs{}, undescribed{};
    std::mutex mutex;
    std::map<std::string, u64> refused; ///< why a stage, or one command of it, was left to the game
    std::string first_difference;
};
Counters& C() {
    static Counters c;
    return c;
}
void Refuse(const std::string& why) {
    std::scoped_lock lock{C().mutex};
    ++C().refused[why];
}
u32 Every() {
    static const u32 n = [] { const char* e = std::getenv("TLG_M4_AO_EVERY"); return e != nullptr && e[0] != 0 ? std::max<u32>(std::strtoul(e, nullptr, 10), 1) : 4u; }();
    return n;
}
u32 ControlKind() {
    static const u32 n = [] { const char* e = std::getenv("TLG_M4_AO_CONTROL"); return e != nullptr && (e[0] == '1' || e[0] == '2') ? static_cast<u32>(e[0] - '0') : 0u; }();
    return n;
}

/// What the stage is made from: engine objects read at its start, never the device context's slots
struct Facts {
    u64 rd{}, ctx{}, fog{};
    u64 depth{}, half_depth_dsv{};                    ///< the half-depth draw's source view and target view
    u64 half_depth{}, normals{};                      ///< sampled by the rest
    std::array<u64, 2> tables{};
    u64 constants{};                                  ///< the engine's block object (named for the records; the bytes are our copy)
    u64 capsule_texture{}, tile_buffer{}, tile_srv{}, tile_uav{};
    u64 half{}, blur{}, lit{};                        ///< the three render textures
    std::array<u64, 5> other{};                       ///< the last draw's other inputs (slots 3, 4, 5, 6 and 8)
    u32 shadowed{};
    std::array<u8, ConstantBytes> block{};
    /// Every object the stage names (two gatherings of one stage must agree)
    std::array<u64, 18> Objects() const {
        return {half_depth_dsv, half_depth, normals, tables[0], tables[1], constants, capsule_texture, tile_buffer, tile_srv, tile_uav, half, blur, lit,
                other[0], other[1], other[2], other[3], other[4]};
    }
};
struct Run {
    bool half_window{}, stage_open{}, ours{}, check{}, control{}, begun{};
    u64 env_texture{};
    std::array<u64, 18> first_objects{}; ///< as gathered in front of the first command
    Facts f;
    std::optional<Stage> stage;          ///< the frame's seven commands (stage.h), planned in front of the first one and again once the occluders are known
    std::array<CG::DrawDesc, 3> draws;
    std::array<CP::DispatchDesc, 4> dispatches;
    std::array<bool, Commands> built{}, issued{};
    u32 by_game{};
    O::Check* outcheck{};
    Core::C8::PassRecord ref_draws, ref_dispatches;
};
thread_local Run t;
std::atomic<u64> stage_seq{};

constexpr u32 DrawOf(u32 command) { return command == HalfDepthDraw ? 0 : command == Screen ? 1 : 2; }
constexpr u32 DispatchOf(u32 command) { return command == TileCull ? 0 : command == Capsules ? 1 : command == BlurX ? 2 : 3; }


/// A fullscreen draw of the stage: its own bindings by name, what earlier stages left in the context for the rest
struct DrawFacts {
    u64 ps{}, target{}, dsv{};
    u32 width{}, height{};
    u64 depth_state_field{}, factors{};
    std::array<u64, 9> inputs{};
    u32 input_count{};
    bool own_constants{};
};
bool DescribeDraw(const Facts& f, const DrawFacts& in, CG::DrawDesc& d) {
    const u64 rd = f.rd, ctx = f.ctx;
    d.Clear();
    d.kind = 1, d.count = 3, d.first = 0, d.instances = 1;
    d.vs = Ref(R<u64>(rd + 0x838));
    d.ps = Ref(in.ps);
    NativeDraw::FixedInputs fixed;
    fixed.blend = R<u64>(rd + 0x3ca8);
    fixed.raster = R<u64>(rd + 0x3bf8);
    fixed.depth_stencil = R<u64>(rd + in.depth_state_field);
    fixed.dsv = in.dsv;
    fixed.ps = in.ps;
    fixed.topology = 5;
    fixed.target7 = R<u64>(ctx + 0x130e0) != 0;
    fixed.stencil_ref = 0;
    for (u32 i = 0; i < 4; ++i) {
        fixed.blend_factor[i] = R<u32>(Global(in.factors) + i * 4);
    }
    fixed.viewport = {0, 0, FloatBits(in.width), FloatBits(in.height), 0, 0x3f800000u};
    d.fixed = NativeDraw::FixedStateFrom(fixed, &d.fixed_key);
    if (d.fixed == nullptr) {
        return false;
    }
    d.rtv_count = 1;
    d.rtv[0] = Ref(in.target);
    d.rtv[7] = Ref(R<u64>(ctx + 0x130e0));
    d.dsv = Ref(in.dsv);
    if (in.own_constants) {
        d.constants.assign(f.block.begin(), f.block.end());
    }
    for (u8 s = 0; s < 2; ++s) {
        for (u32 i = 0; i < 128; ++i) {
            const u64 object = s == 1 && i < in.input_count ? in.inputs[i] : R<u64>(ctx + 0x580 + s * 0x400 + i * 8);
            if (object != 0) {
                d.slots.push_back({.stage = s, .kind = 1, .slot = static_cast<u8>(i), .object = Ref(object)});
            }
        }
        for (u32 i = 0; i < 16; ++i) {
            if (const u64 object = R<u64>(ctx + 0x1d80 + s * 0x80 + i * 8); object != 0) {
                d.slots.push_back({.stage = s, .kind = 2, .slot = static_cast<u8>(i), .object = Ref(object)});
            }
        }
        for (u32 i = 0; i < 16; ++i) {
            CG::SlotBinding b{.stage = s, .kind = 3, .slot = static_cast<u8>(i)};
            if (i == 2 && in.own_constants) {
                b.cb.kind = CG::ConstRange::Kind::Owned, b.cb.offset = 0, b.cb.size = ConstantBytes, b.cb.buffer = Ref(f.constants);
            } else if (const u64 object = R<u64>(ctx + 0x280 + s * 0x80 + i * 8); object != 0) {
                b.cb.kind = CG::ConstRange::Kind::Engine, b.cb.buffer = Ref(object);
            }
            d.slots.push_back(b);
        }
    }
    return true;
}
/// A dispatch of the stage: `srvs` from slot 0 and `uavs` from slot 0 are the stage's (0: nothing there), the block is our copy
bool DescribeDispatch(const Facts& f, u64 shader, const std::array<u32, 3>& groups, std::span<const u64> srvs, std::span<const u64> uavs, bool constants,
                      CP::DispatchDesc& d) {
    const u64 ctx = f.ctx;
    d.Clear();
    if (shader == 0) {
        return false;
    }
    d.queue = CP::DispatchDesc::Queue::Graphics;
    d.x = groups[0], d.y = groups[1], d.z = groups[2];
    d.cs = Ref(shader);
    d.gds_base = R<u32>(ctx + 0x130b8);
    if (constants) {
        d.constants.assign(f.block.begin(), f.block.end());
    }
    for (u32 s = 0; s < 128; ++s) {
        if (const u64 object = s < srvs.size() ? srvs[s] : R<u64>(ctx + 0x1980 + s * 8); object != 0) {
            d.slots.push_back({.kind = 1, .slot = static_cast<u8>(s), .object = Ref(object)});
        }
    }
    for (u32 s = 0; s < 16; ++s) {
        if (const u64 object = R<u64>(ctx + 0x2000 + s * 8); object != 0) {
            d.slots.push_back({.kind = 2, .slot = static_cast<u8>(s), .object = Ref(object)});
        }
    }
    for (u32 s = 0; s < 16; ++s) {
        if (s == 2 && constants) {
            d.slots.push_back({.kind = 3, .slot = 2, .cb = {.kind = CG::ConstRange::Kind::Owned, .offset = 0, .size = ConstantBytes, .buffer = Ref(f.constants)}});
        } else if (const u64 object = R<u64>(ctx + 0x500 + s * 8); object != 0) {
            d.slots.push_back({.kind = 3, .slot = static_cast<u8>(s), .cb = {.kind = CG::ConstRange::Kind::Engine, .buffer = Ref(object)}});
        }
    }
    for (u32 s = 0; s < 8; ++s) {
        if (const u64 object = s < uavs.size() ? uavs[s] : R<u64>(ctx + 0x2098 + s * 8); object != 0) {
            d.slots.push_back({.kind = 4, .slot = static_cast<u8>(s), .object = Ref(object), .initial_count = s < uavs.size() ? ~0u : R<u32>(ctx + 0x20d8 + 4 * s)});
        }
    }
    return true;
}

/// The frame's engine object behind a name of the stage's table: as a resource view, as an unordered access view, as a colour target
u64 ReadObject(const Facts& f, Role role) {
    switch (role) {
    case Role::Depth: return f.depth;
    case Role::HalfDepth: return f.half_depth;
    case Role::Normals: return f.normals;
    case Role::Table0: return f.tables[0];
    case Role::Table1: return f.tables[1];
    case Role::Tiles: return f.tile_srv;
    case Role::Capsules: return R<u64>(f.capsule_texture + 0x48);
    case Role::BlurA: return R<u64>(f.half + 0x48);
    case Role::BlurB: return R<u64>(f.blur + 0x48);
    case Role::Other0: case Role::Other1: case Role::Other2: case Role::Other3: case Role::Other4:
        return f.other[static_cast<size_t>(role) - static_cast<size_t>(Role::Other0)];
    default: return 0;
    }
}
u64 WriteObject(const Facts& f, Role role) {
    return role == Role::Capsules ? R<u64>(f.capsule_texture + 0x50) : role == Role::Tiles ? f.tile_uav : role == Role::BlurA ? R<u64>(f.half + 0x50)
           : role == Role::BlurB ? R<u64>(f.blur + 0x50) : 0;
}
u64 TargetObject(const Facts& f, Role role) {
    return role == Role::BlurA ? R<u64>(f.half + 0x60) : role == Role::Lit ? R<u64>(f.lit + 0x60) : 0;
}
/// One command of the stage's table as a description: the table says what goes where, the facts say which engine object that is this frame
bool Describe(Run& run, const Command& c, std::pair<u32, u32> half_depth_size = {}) {
    const Facts& f = run.f;
    const u64 rd = f.rd;
    if (!c.draw) {
        std::array<u64, 9> srvs{};
        std::array<u64, 2> uavs{};
        for (u32 i = 0; i < c.read_count; ++i) {
            srvs[i] = ReadObject(f, c.reads[i]);
        }
        for (u32 i = 0; i < c.write_count; ++i) {
            uavs[i] = WriteObject(f, c.writes[i]);
        }
        const u64 shader = R<u64>(rd + (c.step == TileCull ? 0x1818 : c.step == Capsules ? 0x1808 : c.step == BlurX ? 0x13e8 : 0x13f8));
        return DescribeDispatch(f, shader, c.groups, {srvs.data(), c.read_count}, {uavs.data(), c.write_count}, c.constants, run.dispatches[DispatchOf(c.step)]);
    }
    DrawFacts in;
    for (u32 i = 0; i < c.read_count; ++i) {
        in.inputs[i] = ReadObject(f, c.reads[i]);
    }
    in.input_count = c.read_count, in.own_constants = c.constants;
    in.target = TargetObject(f, c.target);
    in.dsv = c.depth_target == Role::HalfDepth ? f.half_depth_dsv : 0;
    if (c.step == HalfDepthDraw) {
        // the downsample's own state (0x01c6fd40): pixel shader + 0xe38, depth state + 0x3c20, its blend factors
        in.ps = R<u64>(rd + 0xe38), in.depth_state_field = 0x3c20, in.factors = 0x02523aa0, in.width = half_depth_size.first, in.height = half_depth_size.second;
    } else {
        const u64 texture = c.step == Screen ? f.half : f.lit;
        in.ps = c.step == Screen ? R<u64>(rd + 0xef8) : R<u64>(rd + 0x8e8 + 0x10ull * (0x62u | (f.shadowed != 0 ? 1u : 0u)));
        in.depth_state_field = 0x3c10, in.factors = 0x02523930, in.width = R<u32>(texture + 0x2c), in.height = R<u32>(texture + 0x30);
    }
    return DescribeDraw(f, in, run.draws[DrawOf(c.step)]);
}
const Command* CommandOf(const Stage& stage, u32 step) {
    for (u32 i = 0; i < stage.count; ++i) {
        if (stage.commands[i].step == step) {
            return &stage.commands[i];
        }
    }
    return nullptr;
}

const char* DrawWhy(CG::NativeWhy w) {
    static constexpr const char* n[] = {"not_ready", "kind", "no_fixed", "variant_missing", "flat_stage", "record_stage", "attributes", "slot_missing", "unsupported",
                                        "hand_over", "object_stale", "fetch_missing", "flat_slot_missing", "flat_input", "?"};
    return n[std::min<size_t>(static_cast<size_t>(w), std::size(n) - 1)];
}
const char* DispatchWhy(CP::NativeWhy w) {
    static constexpr const char* n[] = {"not_ready", "no_shader", "variant_missing", "slot_missing", "flat_unresolved", "unsupported", "hand_over", "object_stale",
                                        "queue_mismatch", "zero_groups", "?"};
    return n[std::min<size_t>(static_cast<size_t>(w), std::size(n) - 1)];
}
/// Issues one described command. `effects`: with what a captured command leaves in the context and the engine's objects (not for the check's second run).
/// False: nothing was issued (`why` set).
bool IssueDescribed(Run& run, u32 command, bool effects, std::string& why) {
    const u64 ctx = run.f.ctx;
    const CG::Site site{.ghidra = StageSite, .family = static_cast<u8>(Core::C8::Pass::Post)};
    NativeDraw::FlushPendingMaps(); // (as the captured command takes this thread's pending Map: the constants were sent just before)
    if (IsDraw[command]) {
        const CG::DrawDesc& d = run.draws[DrawOf(command)];
        CG::NativeWhy w{};
        if (!CG::CanDrawNative(d, &w)) {
            why = std::string{Names[command]} + ":" + DrawWhy(w);
            return false;
        }
        if (effects) {
            const std::array<u64, 7> views{d.rtv[0].object};
            NativeDraw::TargetSideEffects(1, views.data(), d.dsv.object, R<u32>(ctx + 0x47ac));
        }
        const CG::DrawResult result = CG::DrawNativeEx(d, site);
        if (!result.Issued()) {
            why = std::string{Names[command]} + ":refused_at_draw";
            return false;
        }
        if (result.outcome == CG::DrawOutcome::Dropped) {
            C().dropped[command].fetch_add(1, std::memory_order_relaxed); // (dropped while resolved, as a captured draw would be: not issued again)
        }
        if (effects) {
            NativeDraw::DrawContextEffects(ctx, 1, 3, 0, 0, true);
        }
        return true;
    }
    const CP::DispatchDesc& d = run.dispatches[DispatchOf(command)];
    CP::NativeWhy w{};
    if (!CP::CanDispatchNative(d, &w)) {
        why = std::string{Names[command]} + ":" + DispatchWhy(w);
        return false;
    }
    const CP::DispatchResult result = CP::DispatchNativeEx(d, site);
    if (!result.Issued()) {
        why = std::string{Names[command]} + ":refused_at_dispatch";
        return false;
    }
    if (result.outcome == CG::DrawOutcome::Dropped) {
        C().dropped[command].fetch_add(1, std::memory_order_relaxed);
    }
    if (effects) {
        NativeDraw::DispatchContextEffects(ctx, d.x, d.y, d.z, false, true);
    }
    return true;
}

/// A view object's picture: shape and storage (0 storage: not a picture the backend knows)
frame_passes::OcclusionFacts::Picture Picture(u64 view) {
    Core::Vkb::ViewImage image;
    if (view == 0 || !Core::Vkb::ViewImageFor(R<u64>(view + 0x10), image) || image.range.levelCount != 1 || image.range.layerCount != 1) {
        return {};
    }
    return {{image.width, image.height, static_cast<u32>(image.format), image.type == vk::ImageType::e3D ? image.depth : 1u}, image.texture_id};
}
/// Any bound object's storage: a picture's texture, else the object's own number (in a range no texture number has)
u64 StorageOf(u64 object) {
    if (object == 0) {
        return 0;
    }
    const auto picture = Picture(object);
    return picture.storage != 0 ? picture.storage : (1ull << 62) | R<u64>(object + 0x10);
}

void Gather(Run& run, u64 rd, u64 fog, u64 env_texture, u32 shadowed) {
    Facts& f = run.f;
    const u64 env = R<u64>(env_texture);
    f.rd = rd, f.ctx = R<u64>(rd + 0x2d8), f.fog = fog;
    f.half_depth_dsv = R<u64>(rd + 0x40b8);
    f.half_depth = R<u64>(rd + 0x40c8);
    f.normals = env != 0 && R<u64>(env + 0x20) != 0 ? R<u64>(R<u64>(env + 0x20) + 0x48) : 0;
    f.tables = {R<u64>(fog + 0x1498), R<u64>(fog + 0x14a0)};
    f.constants = R<u64>(fog + 0x1450);
    f.capsule_texture = R<u64>(fog + 0x1478);
    f.tile_buffer = R<u64>(fog + 0x1480), f.tile_srv = R<u64>(fog + 0x1488), f.tile_uav = R<u64>(fog + 0x1490);
    f.half = R<u64>(fog + 0x1460), f.blur = R<u64>(fog + 0x1468), f.lit = R<u64>(fog + 0x1470);
    const u64 history = R<u64>(env_texture + 0x20), before = R<u64>(rd + 0x3a8);
    f.other = {history != 0 && R<u64>(history + 0x20) != 0 ? R<u64>(R<u64>(history + 0x20) + 0x48) : 0,
               env != 0 && R<u64>(env + 0x38) != 0 ? R<u64>(R<u64>(env + 0x38) + 0x48) : 0, R<u64>(rd + 0x4060), R<u64>(rd + 0x4448),
               before != 0 && R<u64>(before + 0x50) != 0 ? R<u64>(R<u64>(before + 0x50) + 0x48) : 0};
    f.shadowed = shadowed;
    std::memcpy(f.block.data(), reinterpret_cast<const void*>(fog + 0x310), ConstantBytes);
}
/// The frame's facts in the planner's words. False: something the stage needs does not exist (`why`).
bool PlannerFacts(const Facts& f, s32 samples, frame_passes::OcclusionFacts& out, const char*& why) {
    if (f.capsule_texture == 0 || f.tile_buffer == 0 || f.tile_srv == 0 || f.tile_uav == 0 || f.half == 0 || f.blur == 0 || f.lit == 0 || f.constants == 0 ||
        f.half_depth == 0 || f.normals == 0 || f.tables[0] == 0 || f.tables[1] == 0) {
        why = "object_missing";
        return false;
    }
    out.depth = Picture(f.depth);
    out.normals = Picture(f.normals);
    out.halfDepth = Picture(f.half_depth);
    out.capsules = Picture(R<u64>(f.capsule_texture + 0x48));
    out.lit = Picture(R<u64>(f.lit + 0x48));
    out.blur = {Picture(R<u64>(f.half + 0x48)), Picture(R<u64>(f.blur + 0x48))};
    out.tables = {Picture(f.tables[0]), Picture(f.tables[1])};
    out.constantBytes = R<u32>(f.constants + 0x180);
    out.tileBytes = R<u32>(f.tile_buffer + 0x180);
    out.constants = 0; // (our own copy)
    out.tiles = (1ull << 62) | R<u64>(f.tile_buffer + 0x10);
    out.occluders = samples > 0;
    out.lighting.clear();
    for (const u64 object : f.other) {
        if (object != 0) {
            out.lighting.push_back(StorageOf(object));
        }
    }
    // (the views the commands bind must be views of the pictures planned: a second view of a target could be another picture)
    if (Picture(R<u64>(f.capsule_texture + 0x50)).storage != out.capsules.storage || Picture(R<u64>(f.half + 0x50)).storage != out.blur[0].storage ||
        Picture(R<u64>(f.half + 0x60)).storage != out.blur[0].storage || Picture(R<u64>(f.blur + 0x50)).storage != out.blur[1].storage ||
        Picture(R<u64>(f.lit + 0x60)).storage != out.lit.storage || Picture(f.half_depth_dsv).storage != out.halfDepth.storage) {
        why = "views_of_other_pictures";
        return false;
    }
    return true;
}

u32 FaultOf(u32 control) { return control == 1 ? Fault::NoBlurY : control == 2 ? Fault::HalfBlurred : 0; }
/// The frame's stage from what was gathered (`samples`: the occluders, known at Begin)
std::optional<Stage> PlanStage(const Facts& f, s32 samples, const char*& why, u32 fault = 0) {
    frame_passes::OcclusionFacts facts;
    if (!PlannerFacts(f, samples, facts, why)) {
        return {};
    }
    return StageFor(facts, why, fault);
}

void CloseCheck(Run& run, const char* why) {
    CG::SetReferenceSink(nullptr);
    CP::SetReferenceSink(nullptr);
    if (run.outcheck != nullptr) {
        O::Reference(run.outcheck); // (R saved, then the abort puts it back: the frame keeps the game's output)
        O::Abort(run.outcheck, why);
        run.outcheck = nullptr;
        C().check_incomplete.fetch_add(1, std::memory_order_relaxed);
        Refuse(std::string{"check:"} + why);
    }
}
/// Check mode, after the game's stage: each description against the game's command, then ours from the same contents, compared
void RunCheck(Run& run) {
    Counters& c = C();
    CG::SetReferenceSink(nullptr);
    CP::SetReferenceSink(nullptr);
    bool complete = run.stage.has_value() && run.stage->count == Commands && run.ref_draws.draws.size() == 3 && run.ref_dispatches.draws.size() == 4;
    for (u32 i = 0; complete && i < Commands; ++i) {
        complete = run.built[i];
    }
    if (!complete) {
        CloseCheck(run, "stage_incomplete");
        return;
    }
    for (u32 i = 0; i < Commands; ++i) {
        Core::C8::DrawRecord ours;
        const bool described = IsDraw[i] ? CG::DescribeNative(run.draws[DrawOf(i)], ours) : CP::DescribeNative(run.dispatches[DispatchOf(i)], ours);
        const Core::C8::DrawRecord& game = IsDraw[i] ? run.ref_draws.draws[DrawOf(i)] : run.ref_dispatches.draws[DispatchOf(i)];
        if (!described) {
            c.undescribed[i].fetch_add(1, std::memory_order_relaxed);
        } else if (Core::C8::SameContent(ours, game)) {
            c.same[i].fetch_add(1, std::memory_order_relaxed);
        } else {
            c.differs[i].fetch_add(1, std::memory_order_relaxed);
            std::scoped_lock lock{c.mutex};
            if (c.first_difference.empty()) {
                c.first_difference = fmt::format("{}: vs {:#x}/{:#x} ps {:#x}/{:#x} state {:#x}/{:#x} bindings {}/{} constants {:#x}/{:#x} ({}/{} bytes)", Names[i], game.vs,
                                                 ours.vs, game.ps, ours.ps, game.state_hash, ours.state_hash, game.binding_count, ours.binding_count, game.const_hash,
                                                 ours.const_hash, game.const_size, ours.const_size);
            }
        }
    }
    O::Check* check = run.outcheck;
    run.outcheck = nullptr;
    O::Reference(check);
    // The control: ours wrong on purpose, by one of the table's faults (stage.h); the output check must see it. The descriptions stay those of the
    // sites: only what the fault names is changed.
    const u32 fault = run.control ? FaultOf(ControlKind()) : 0;
    CG::DrawDesc changed;
    if ((fault & Fault::HalfBlurred) != 0) {
        changed = run.draws[2];
        for (auto& slot : changed.slots) {
            if (slot.stage == 1 && slot.kind == 1 && slot.slot == 7) {
                slot.object = Ref(ReadObject(run.f, Role::BlurB));
            }
        }
        std::swap(changed, run.draws[2]);
    }
    std::string why;
    bool ok = true;
    for (u32 i = 0; ok && i < run.stage->count; ++i) {
        const u32 step = run.stage->commands[i].step;
        if ((fault & Fault::NoBlurY) != 0 && step == BlurY) {
            continue;
        }
        ok = IssueDescribed(run, step, false, why);
    }
    if ((fault & Fault::HalfBlurred) != 0) {
        std::swap(changed, run.draws[2]);
    }
    if (!ok) {
        O::Abort(check, "native_failed");
        c.check_incomplete.fetch_add(1, std::memory_order_relaxed);
        Refuse("check:" + why);
        return;
    }
    O::Finish(check);
    c.check_complete.fetch_add(1, std::memory_order_relaxed);
}
} // namespace

int Mode() {
    static const int mode = [] {
        const char* e = std::getenv("TLG_M4_AO");
        return e == nullptr ? 0 : std::string_view{e} == "check" ? 2 : e[0] == '1' ? 1 : 0;
    }();
    return mode;
}

void Arm(u64 rd, u64 env_texture) {
    if (Mode() == 0) {
        return;
    }
    Run& run = t;
    if (run.stage_open) {
        Abandon();
    }
    run.half_window = true, run.stage_open = true, run.begun = false;
    run.stage.reset();
    run.built = {}, run.issued = {};
    run.by_game = 0;
    run.outcheck = nullptr;
    run.f = Facts{};
    run.env_texture = env_texture;
    run.first_objects = {};
    run.f.rd = rd, run.f.ctx = R<u64>(rd + 0x2d8), run.f.fog = R<u64>(env_texture + 0x48);
    const u64 seq = stage_seq.fetch_add(1, std::memory_order_relaxed);
    run.ours = Mode() == 1 && Core::TestDelay::M4Ao();
    run.check = Mode() == 2 && seq % Every() == 0;
    run.control = run.check && ControlKind() != 0 && (seq / Every()) % 2 == 1;
    C().stages.fetch_add(1, std::memory_order_relaxed);
    if (Mode() == 1 && !run.ours) {
        C().switched_off.fetch_add(1, std::memory_order_relaxed);
    }
}
void HalfDepthDone() {
    t.half_window = false;
}

bool HalfDepth(u64 rd, u64 ctx, u64 target, u64 source, u32 w, u32 h) {
    Run& run = t;
    if (!run.half_window || rd != run.f.rd || ctx != run.f.ctx) {
        return false;
    }
    run.half_window = false;
    Facts& f = run.f;
    if (!run.ours && !run.check) {
        return false;
    }
    const auto game = [&] {
        ++run.by_game;
        C().game[HalfDepthDraw].fetch_add(1, std::memory_order_relaxed);
        return false;
    };
    // The decision comes before the first command: the stage's objects as they are now, and would the seven be planned with them? (Its constants and
    // whether the frame has occluders come after this draw: gathered and planned again at Begin, where the objects must still be these.)
    Gather(run, rd, f.fog, run.env_texture, 0);
    f.depth = source;
    run.first_objects = f.Objects();
    const char* why = nullptr;
    if (f.half_depth_dsv != target) {
        why = "half_depth_target";
    } else {
        run.stage = PlanStage(f, 1, why);
    }
    if (!run.stage) {
        Refuse(std::string{"plan:"} + (why != nullptr ? why : "?"));
        if (run.check) {
            O::Skip("occlusion_not_planned");
        }
        const bool was_ours = run.ours;
        run.ours = false, run.check = false; // (the whole stage is the game's)
        return was_ours ? game() : false;
    }
    // (the context holds what the rest of this draw reads: its samplers, the blocks of earlier stages)
    run.built[HalfDepthDraw] = Describe(run, *CommandOf(*run.stage, HalfDepthDraw), {w, h});
    if (run.check) {
        // the five pictures the stage writes as they are now (S0), and the game's seven commands into the reference records. (The tile list is a buffer the
        // CPU sees in place, which the output check does not take: the occlusion reads it, so a different list shows in the pictures.)
        const std::array<O::Target, 5> targets{O::Target{.view_id = R<u64>(target + 0x10), .depth = true, .label = HalfDepthDraw},
                                               O::Target{.view_id = R<u64>(R<u64>(f.capsule_texture + 0x48) + 0x10), .label = Capsules},
                                               O::Target{.view_id = R<u64>(R<u64>(f.half + 0x48) + 0x10), .label = BlurY},
                                               O::Target{.view_id = R<u64>(R<u64>(f.blur + 0x48) + 0x10), .label = BlurX},
                                               O::Target{.view_id = R<u64>(R<u64>(f.lit + 0x48) + 0x10), .label = Lighting}};
        // (the frame keeps the game's output whatever ours gives: a control's wrong picture is never shown)
        const O::Meta meta{.frame = Core::DebugServer::PresentCount(), .view = 0x0a0, .seq = stage_seq.load(std::memory_order_relaxed), .control = run.control,
                           .keep_reference = true};
        run.outcheck = O::Begin(targets, meta, why);
        if (run.outcheck == nullptr) {
            run.check = false;
            return false;
        }
        C().checks.fetch_add(1, std::memory_order_relaxed);
        C().controls.fetch_add(run.control ? 1 : 0, std::memory_order_relaxed);
        run.ref_draws = {}, run.ref_dispatches = {};
        CG::SetReferenceSink(&run.ref_draws);
        CP::SetReferenceSink(&run.ref_dispatches);
        return false;
    }
    std::string refused = "half_depth:no_fixed";
    if (run.built[HalfDepthDraw] && IssueDescribed(run, HalfDepthDraw, true, refused)) {
        run.issued[HalfDepthDraw] = true;
        C().ours[HalfDepthDraw].fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    Refuse(refused);
    run.ours = false; // (this one and the rest of the stage by the game)
    return game();
}

void Begin(u64 rd, u64 fog, u64 env_texture, s32 samples, u32 shadowed) {
    Run& run = t;
    if (!run.stage_open || run.begun) {
        return;
    }
    run.begun = true;
    if (!run.ours && !run.check) {
        return;
    }
    const u64 depth = run.f.depth;
    Gather(run, rd, fog, env_texture, shadowed);
    run.f.depth = depth;
    const char* why = nullptr;
    run.stage.reset();
    if (run.f.Objects() != run.first_objects) {
        why = "objects_changed_in_the_stage"; // (made or replaced after the half-depth draw: a first frame, a new size)
    } else {
        run.stage = PlanStage(run.f, samples, why);
    }
    if (!run.stage) {
        Refuse(std::string{"plan:"} + (why != nullptr ? why : "?"));
        run.ours = false; // (the six that follow are the game's; a check ends as incomplete)
        return;
    }
    C().planned.fetch_add(1, std::memory_order_relaxed);
    C().barriers.fetch_add(run.stage->plan.barriers, std::memory_order_relaxed);
}

bool Issue(Step step) {
    Run& run = t;
    if (!run.stage_open) {
        return false;
    }
    const u32 command = static_cast<u32>(step) + 1;
    const auto game = [&] {
        ++run.by_game;
        C().game[command].fetch_add(1, std::memory_order_relaxed);
        return false;
    };
    const Command* c = run.stage ? CommandOf(*run.stage, command) : nullptr;
    if (c == nullptr || (!run.ours && !run.check)) {
        return game();
    }
    run.built[command] = Describe(run, *c);
    if (!run.ours) {
        return game();
    }
    std::string why = std::string{Names[command]} + ":not_described";
    if (run.built[command] && IssueDescribed(run, command, true, why)) {
        run.issued[command] = true;
        C().ours[command].fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    Refuse(why);
    run.ours = false; // (this one and the rest of the stage by the game)
    return game();
}

void End() {
    Run& run = t;
    if (!run.stage_open) {
        return;
    }
    run.stage_open = false, run.half_window = false;
    if (run.check) {
        RunCheck(run);
        return;
    }
    if (Mode() != 1) {
        return;
    }
    u32 ours = 0;
    for (const bool issued : run.issued) {
        ours += issued ? 1 : 0;
    }
    (ours == Commands && run.by_game == 0 ? C().ours_whole : ours == 0 ? C().game_whole : C().ours_part).fetch_add(1, std::memory_order_relaxed);
}

void Abandon() {
    Run& run = t;
    if (!run.stage_open) {
        return;
    }
    run.stage_open = false, run.half_window = false;
    if (run.check) {
        CloseCheck(run, "stage_abandoned");
    }
    Refuse("abandoned");
}

nlohmann::json Report() {
    Counters& c = C();
    const auto v = [](const std::atomic<u64>& a) { return a.load(std::memory_order_relaxed); };
    const auto each = [&](const std::array<std::atomic<u64>, Commands>& a) {
        nlohmann::json j = nlohmann::json::object();
        for (u32 i = 0; i < Commands; ++i) {
            j[Names[i]] = v(a[i]);
        }
        return j;
    };
    nlohmann::json refused = nlohmann::json::object();
    std::string first;
    {
        std::scoped_lock lock{c.mutex};
        for (const auto& [why, n] : c.refused) {
            refused[why] = n;
        }
        first = c.first_difference;
    }
    nlohmann::json out{{"mode", Mode() == 2 ? "check" : Mode() == 1 ? "own" : "off"},
                       {"live", Core::TestDelay::M4Ao()},
                       {"stages", v(c.stages)},
                       {"ours_whole", v(c.ours_whole)},
                       {"ours_part", v(c.ours_part)},
                       {"game_whole", v(c.game_whole)},
                       {"switched_off", v(c.switched_off)},
                       {"ours", each(c.ours)},
                       {"game", each(c.game)},
                       {"dropped", each(c.dropped)},
                       {"planned", v(c.planned)},
                       {"barriers", v(c.barriers)},
                       {"refused", refused}};
    if (Mode() == 2) {
        out["check"] = {{"every", Every()}, {"control", ControlKind()}, {"begun", v(c.checks)}, {"complete", v(c.check_complete)}, {"incomplete", v(c.check_incomplete)},
                        {"controls", v(c.controls)}, {"same_command", each(c.same)}, {"different_command", each(c.differs)}, {"undescribed", each(c.undescribed)},
                        {"first_difference", first}, {"pictures", O::Report()}};
    }
    return out;
}
} // namespace Core::OcclusionOwn
