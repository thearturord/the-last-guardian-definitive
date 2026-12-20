// SPDX-License-Identifier: GPL-2.0-or-later
#include "native/fog_live/own.h"
#include "native/frame_passes/fullscreen.h"
#include "native/fog_live/stage.h"
#include "native/fog_live/issue.h"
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
#include "native/native_c8.h"
#include "native/native_debug_server.h"
#include "native/native_draw.h"
#include "native/native_test_delay.h"
#include "native/native_vkb_compute.h"
#include "native/native_vkb_graphics.h"
#include "native/native_vkb_objects.h"
#include "native/native_vkb_stream.h"

namespace Core::FogOwn {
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
using FrameFullscreen::Ref;

/// Entry hooks in RenderDev_RenderScene (census only). 01c68052 starts S23.
constexpr std::array<u64, Commands> Sites{0x01c63c52, 0x01c67866, 0x01c67866};
constexpr u32 ConstantBytes = 16;

struct Counters {
    std::array<std::atomic<u64>, Commands> recovered{};
    std::atomic<u64> frames{}, switched_off{}, ours_whole{}, ours_part{}, game_whole{}, followers_missing{};
    std::array<std::atomic<u64>, Commands> ours{}, game{}, dropped{};
    std::atomic<u64> planned{}, barriers{};
    std::array<std::atomic<u64>, 2> checks{}, complete{}, incomplete{}, controls{}; ///< [the volume, the followers]
    std::array<std::atomic<u64>, 2> verified{}, verify_incomplete{};                ///< own mode, TLG_M4_FOG_VERIFY: [the volume, the followers]
    std::array<std::atomic<u64>, Commands> same{}, differs{}, undescribed{};
    std::mutex mutex;
    std::map<std::string, u64> refused; ///< why a command was left to the game
    std::string first_difference;
    std::string first_refusal; ///< the facts of the first frame the planner refused (shapes and sizes)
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
    static const u32 n = [] { const char* e = std::getenv("TLG_M4_FOG_EVERY"); return e != nullptr && e[0] != 0 ? std::max<u32>(std::strtoul(e, nullptr, 10), 1) : 4u; }();
    return n;
}
/// TLG_M4_FOG_VERIFY=1 with TLG_M4_FOG=1: on every TLG_M4_FOG_EVERY-th frame our issued dispatches (the frame's real output) are compared with the
/// same descriptions run once more right after them. A difference means our issued run depends on when it ran (an order it lacks).
bool VerifyOwn() {
    static const bool on = [] { const char* e = std::getenv("TLG_M4_FOG_VERIFY"); return e != nullptr && e[0] == '1'; }();
    return on;
}
u32 ControlKind() {
    static const u32 n = [] { const char* e = std::getenv("TLG_M4_FOG_CONTROL"); return e != nullptr ? static_cast<u32>(std::strtoul(e, nullptr, 10)) & 7u : 0u; }();
    return n;
}

/// What the stage is made from: engine objects read at its sites, never the async context's slots
struct Facts {
    u64 rd{}, jcc{}, env{}, h{};
    u32 index{};
    std::array<u64, Commands> cs{};
    std::array<u64, 12> srvs{};          ///< the volume's SRV slots (0..3 the shaft views as the translated S15 converted them)
    u64 volume_uav{}, volume_srv{}, history_srv{};
    std::array<u64, 10> globals{};       ///< CB 0..9 (the render device's ten global blocks)
    u64 constants{};                     ///< CB 12 (H + 0x40): named for the records, its bytes are our copy
    std::array<u8, ConstantBytes> block{}; ///< H + 0x30, what the game's update of CB 12 sends
    u64 raster_uav{}, raster_srv{}, aberrated_uav{}, aberrated_srv{};
    u64 depth{};
};
struct Run {
    bool open{}, ours{}, followers_seen{};
    std::array<bool, 2> check{}, control{}; ///< [the volume, the followers]
    std::array<bool, 2> verify{};           ///< own mode: ours run once more after the issued ones and compared
    u32 queue{};
    Facts f;
    std::optional<Stage> stage;
    std::array<CP::DispatchDesc, Commands> d;
    std::array<u32, Commands> x{}, y{}; ///< the game's groups at each site
    std::array<bool, Commands> built{}, issued{};
    u32 by_game{};
    u32 exercise{Commands};
    bool discarded{};
    std::array<O::Check*, 2> outcheck{};
    std::array<Core::C8::PassRecord, 2> ref;
};
thread_local Run t;
std::atomic<u64> frame_seq{};

/// The frame's engine object behind a role: as a resource view, or (`uav`) as an unordered access view
u64 ObjectOf(const Facts& f, Role role, bool uav) {
    switch (role) {
    case Role::Shaft0: case Role::Shaft1: case Role::Shaft2: case Role::Shaft3:
        return f.srvs[static_cast<u32>(role) - static_cast<u32>(Role::Shaft0)];
    case Role::Shadow0: case Role::Shadow1: case Role::Shadow2: case Role::Shadow3:
        return f.srvs[4 + static_cast<u32>(role) - static_cast<u32>(Role::Shadow0)];
    case Role::Spots: return f.srvs[8];
    case Role::Gobos: return f.srvs[9];
    case Role::Unread: return f.srvs[10];
    case Role::History: return f.history_srv;
    case Role::Volume: return uav ? f.volume_uav : f.volume_srv;
    case Role::Depth: return f.depth;
    case Role::Raster: return uav ? f.raster_uav : f.raster_srv;
    case Role::Aberrated: return uav ? f.aberrated_uav : f.aberrated_srv;
    default: return 0;
    }
}

/// One command of the table as a dispatch of the async context: the table says what goes in which slot, the facts which engine
/// object that is this frame. The context's layout words and samplers are the ones the game's code left there (inherited).
bool Describe(const Facts& f, const Command& c, u32 queue, CP::DispatchDesc& d) {
    const u64 jcc = f.jcc, cs = f.cs[c.step];
    d.Clear();
    if (cs == 0 || R<u64>(cs + 0x120) == 0) {
        return false;
    }
    d.queue = CP::DispatchDesc::Queue::Async;
    d.async_queue = queue;
    d.x = c.groups[0], d.y = c.groups[1], d.z = c.groups[2];
    d.cs = Ref(cs);
    d.gds_base = R<u32>(jcc + 0x22f8);
    d.counter_range = R<u32>(jcc + 0x1940);
    d.immediate = R<u32>(jcc + 0x1944);
    d.global_table = R<u64>(jcc + 0x118);
    const u32 staging = std::min<u32>(R<u16>(cs + 0x130), 0x600);
    d.staging.resize(staging);
    std::memcpy(d.staging.data(), reinterpret_cast<const void*>(jcc + 0x138), staging * sizeof(u32));
    d.constants.assign(f.block.begin(), f.block.end());
    for (u32 s = 0; s < c.srv_count; ++s) {
        if (const u64 object = ObjectOf(f, c.srvs[s], false); object != 0) {
            d.slots.push_back({.kind = 1, .slot = static_cast<u8>(s), .object = Ref(object)});
        }
    }
    for (u32 s = 0; s < 16; ++s) {
        if (const u64 object = R<u64>(jcc + 0x2178 + s * 8); object != 0) {
            d.slots.push_back({.kind = 2, .slot = static_cast<u8>(s), .object = Ref(object)});
        }
    }
    for (u32 s = 0; s < 10; ++s) {
        if (f.globals[s] != 0) {
            d.slots.push_back({.kind = 3, .slot = static_cast<u8>(s), .cb = {.kind = CG::ConstRange::Kind::Engine, .buffer = Ref(f.globals[s])}});
        }
    }
    d.slots.push_back({.kind = 3, .slot = 12, .cb = {.kind = CG::ConstRange::Kind::Owned, .offset = 0, .size = ConstantBytes, .buffer = Ref(f.constants)}});
    const u64 uav = ObjectOf(f, c.uav, true);
    if (uav == 0) {
        return false;
    }
    d.slots.push_back({.kind = 4, .slot = 0, .object = Ref(uav), .initial_count = ~0u});
    return true;
}

const char* DispatchWhy(CP::NativeWhy w) {
    static constexpr const char* n[] = {"not_ready", "no_shader", "variant_missing", "slot_missing", "flat_unresolved", "unsupported", "hand_over", "object_stale",
                                        "queue_mismatch", "zero_groups", "?"};
    return n[std::min<size_t>(static_cast<size_t>(w), std::size(n) - 1)];
}
/// Issues one described command. `effects`: with what a captured dispatch of the async context leaves in it and in the engine's
/// objects (not for the check's second run). False: nothing was issued (`why` set).
bool IssueDescribed(Run& run, u32 step, const CP::DispatchDesc& d, bool effects, std::string& why) {
    const u64 jcc = run.f.jcc;
    if (R<u8>(jcc + 0x1c7c) == 0) {
        why = std::string{Names[step]} + ":context_not_recording"; // (the captured path records nothing then either)
        return false;
    }
    Core::C8::DrawRecord record;
    if (!CP::DescribeNative(d, record)) {
        CP::NativeWhy w{};
        (void)CP::CanDispatchNative(d, &w);
        why = std::string{Names[step]} + ":" + DispatchWhy(w);
        return false;
    }
    if (static_cast<u32>(record.vs) != Programs[step]) {
        why = std::string{Names[step]} + ":other_program"; // (the game set a shader the table is not for)
        return false;
    }
    const CG::Site site{.ghidra = Sites[step], .family = static_cast<u8>(Core::C8::Pass::Count)};
    NativeDraw::FlushPendingMaps();
    const char* failure = IssuePrivate(run.queue, [&] {
        const auto result = CP::DispatchNativeEx(d, site);
        if (result.outcome == CG::DrawOutcome::Dropped) {
            C().dropped[step].fetch_add(1, std::memory_order_relaxed);
        }
        return result;
    }, [&] {
        if (effects) NativeDraw::AsyncContextEffects(jcc, run.x[step], run.y[step], 1, true);
    }, effects && run.exercise == step);
    if (failure) {
        if (effects && run.exercise == step && std::string_view(failure) == "exercise_discard") run.discarded = true;
        why = std::string{Names[step]} + ":" + failure;
        return false;
    }
    return true;
}

/// A view object's picture: shape and storage (0 storage: not a picture the backend knows)
frame_passes::FogFacts::Picture Picture(u64 view) {
    Core::Vkb::ViewImage image;
    if (view == 0 || !Core::Vkb::ViewImageFor(R<u64>(view + 0x10), image) || image.range.levelCount != 1 || image.range.layerCount != 1) {
        return {};
    }
    return {{image.width, image.height, static_cast<u32>(image.format), image.type == vk::ImageType::e3D ? image.depth : 1u}, image.texture_id};
}
/// A buffer view's bytes and storage (its buffer's number, in a range no texture number has)
std::pair<u64, u64> BufferOf(u64 view) {
    if (view == 0 || (R<u32>(view + 0x44) != 1 && R<u32>(view + 0x44) != 0xb)) {
        return {};
    }
    const u64 buffer = R<u64>(view + 0x30);
    if (buffer == 0) {
        return {};
    }
    const u64 bytes = R<u32>(buffer + 0x180);
    u64 offset = 0, size = bytes;
    Core::Vkb::ViewRange(view, true, buffer, bytes, offset, size);
    return {size, (1ull << 62) | R<u64>(buffer + 0x10)};
}

void GatherTargets(Facts& f) {
    const u64 targets = f.h != 0 ? R<u64>(f.h + 0x28) : 0;
    const u64 raster = targets != 0 ? R<u64>(targets + 0x20) : 0, aberrated = targets != 0 ? R<u64>(targets + 0x28) : 0;
    f.raster_uav = raster != 0 ? R<u64>(raster + 0x50) : 0, f.raster_srv = raster != 0 ? R<u64>(raster + 0x48) : 0;
    f.aberrated_uav = aberrated != 0 ? R<u64>(aberrated + 0x50) : 0, f.aberrated_srv = aberrated != 0 ? R<u64>(aberrated + 0x48) : 0;
}
/// The facts at S15. False: the views the translated code put on the context are not the objects the engine's fields name (`why`)
bool Gather(Facts& f, u64 rd, u64 jcc, u64 env, u64 cs, const u64* views, const char*& why) {
    f = Facts{};
    f.rd = rd, f.jcc = jcc, f.env = env, f.cs[VolumeStep] = cs;
    f.h = R<u64>(env + 0x50);
    if (f.h == 0) {
        why = "object_missing";
        return false;
    }
    f.index = R<u32>(f.h + 0x14) & 1;
    const u64 volume = R<u64>(f.h + 0x18 + 8ull * f.index), history = R<u64>(f.h + 0x18 + 8ull * (f.index ^ 1));
    if (volume == 0 || history == 0) {
        why = "object_missing";
        return false;
    }
    f.volume_uav = R<u64>(volume + 0x50), f.volume_srv = R<u64>(volume + 0x48), f.history_srv = R<u64>(history + 0x48);
    for (u32 k = 0; k < 4; ++k) {
        f.srvs[k] = views[k];                         // (the shaft textures' views: converted by the translated S15, GpuView)
        f.srvs[4 + k] = R<u64>(rd + 0x4188 + 8ull * k); // the shadow maps' views
    }
    f.srvs[8] = R<u64>(rd + 0x4450), f.srvs[9] = R<u64>(rd + 0x4470);
    const u64 e7 = R<u64>(env + 0x38);
    f.srvs[10] = e7 != 0 ? R<u64>(e7 + 0x68) : 0;
    f.srvs[11] = f.history_srv;
    for (u32 k = 4; k < 12; ++k) {
        if (f.srvs[k] != views[k]) {
            why = "inputs_disagree"; // (the slots the translated S15 filled are not the objects named here: a translation or a history index out of step)
            return false;
        }
    }
    f.globals = {R<u64>(rd + 0x2bc0), R<u64>(rd + 0x2d00), R<u64>(rd + 0x2db0), 0, R<u64>(rd + 0x2e10), R<u64>(rd + 0x3170),
                 R<u64>(rd + 0x3240), R<u64>(rd + 0x34b0), R<u64>(rd + 0x3500), R<u64>(rd + 0x3640)};
    f.constants = R<u64>(f.h + 0x40);
    std::memcpy(f.block.data(), reinterpret_cast<const void*>(f.h + 0x30), ConstantBytes);
    GatherTargets(f);
    const u64 before = R<u64>(rd + 0x3a8);
    f.depth = before != 0 && R<u64>(before + 0x50) != 0 ? R<u64>(R<u64>(before + 0x50) + 0x48) : 0;
    return true;
}
/// The frame's facts in the planner's words. False: something the stage needs does not exist (`why`).
bool PlannerFacts(const Facts& f, frame_passes::FogFacts& out, const char*& why) {
    if (f.volume_uav == 0 || f.volume_srv == 0 || f.history_srv == 0 || f.constants == 0 || f.globals[0] == 0 || f.globals[6] == 0 || f.globals[7] == 0 ||
        f.raster_uav == 0 || f.raster_srv == 0 || f.aberrated_uav == 0 || f.depth == 0) {
        why = "object_missing";
        return false;
    }
    for (u32 k = 0; k < 4; ++k) {
        out.shafts[k] = Picture(f.srvs[k]);
        out.shadows[k] = Picture(f.srvs[4 + k]);
    }
    out.history = Picture(f.history_srv);
    out.volume = Picture(f.volume_uav);
    out.depth = Picture(f.depth);
    out.raster = Picture(f.raster_uav);
    out.aberrated = Picture(f.aberrated_uav);
    out.viewBytes = R<u32>(f.globals[0] + 0x180), out.lightBytes = R<u32>(f.globals[6] + 0x180), out.postBytes = R<u32>(f.globals[7] + 0x180);
    out.constantBytes = R<u32>(f.constants + 0x180);
    std::tie(out.spotBytes, out.spots) = BufferOf(f.srvs[8]);
    std::tie(out.goboBytes, out.gobos) = BufferOf(f.srvs[9]);
    out.shadowed = true, out.followers = true;
    // (the views the commands bind must be views of the pictures planned: a second view of a target could be another picture)
    if (Picture(f.volume_srv).storage != out.volume.storage || Picture(f.raster_srv).storage != out.raster.storage ||
        (f.aberrated_srv != 0 && Picture(f.aberrated_srv).storage != out.aberrated.storage)) {
        why = "views_of_other_pictures";
        return false;
    }
    return true;
}
std::optional<Stage> PlanStage(const Facts& f, const char*& why, u32 fault = 0) {
    frame_passes::FogFacts facts;
    if (!PlannerFacts(f, facts, why)) {
        return {};
    }
    auto stage = StageFor(facts, why, fault);
    if (!stage && fault == 0) {
        std::scoped_lock lock{C().mutex};
        if (C().first_refusal.empty()) {
            const auto p = [](const frame_passes::FogFacts::Picture& x) {
                return fmt::format("{}x{}x{}:{}@{}", x.shape.width, x.shape.height, x.shape.depth, x.shape.format, x.storage);
            };
            C().first_refusal = fmt::format("{}: shafts {} {} {} {}, shadows {} {} {} {}, history {}, volume {}, depth {}, raster {}, aberrated {}, blocks {} {} {} {} {} {}",
                                            why != nullptr ? why : "?", p(facts.shafts[0]), p(facts.shafts[1]), p(facts.shafts[2]), p(facts.shafts[3]),
                                            p(facts.shadows[0]), p(facts.shadows[1]), p(facts.shadows[2]), p(facts.shadows[3]), p(facts.history), p(facts.volume),
                                            p(facts.depth), p(facts.raster), p(facts.aberrated), facts.viewBytes, facts.lightBytes, facts.postBytes,
                                            facts.constantBytes, facts.spotBytes, facts.goboBytes);
        }
    }
    return stage;
}

/// The check's comparison of one part (0 the volume, 1 the followers), after the game's dispatches: each description against
/// the game's, then ours from the same contents (with the control's fault when this is a control)
void RunCheck(Run& run, u32 part) {
    Counters& c = C();
    CP::SetReferenceSink(nullptr);
    O::Check* check = run.outcheck[part];
    run.outcheck[part] = nullptr;
    run.check[part] = false;
    if (check == nullptr) {
        return;
    }
    const u32 first = part == 0 ? VolumeStep : Rasterize, last = part == 0 ? VolumeStep : Aberration;
    bool complete = run.stage.has_value() && run.ref[part].draws.size() == last - first + 1;
    for (u32 s = first; complete && s <= last; ++s) {
        complete = run.built[s];
    }
    const auto drop = [&](const char* why) {
        O::Reference(check); // (R saved, then the abort puts it back: the frame keeps the game's output)
        O::Abort(check, why);
        c.incomplete[part].fetch_add(1, std::memory_order_relaxed);
        Refuse(std::string{"check:"} + why);
    };
    if (!complete) {
        drop("stage_incomplete");
        return;
    }
    for (u32 s = first; s <= last; ++s) {
        Core::C8::DrawRecord ours;
        const Core::C8::DrawRecord& game = run.ref[part].draws[s - first];
        if (!CP::DescribeNative(run.d[s], ours)) {
            c.undescribed[s].fetch_add(1, std::memory_order_relaxed);
        } else if (Core::C8::SameContent(ours, game)) {
            c.same[s].fetch_add(1, std::memory_order_relaxed);
        } else {
            c.differs[s].fetch_add(1, std::memory_order_relaxed);
            std::scoped_lock lock{c.mutex};
            if (c.first_difference.empty()) {
                c.first_difference = fmt::format("{}: program {:#x}/{:#x} state {:#x}/{:#x} bindings {}/{} constants {:#x}/{:#x} ({}/{} bytes)", Names[s], game.vs, ours.vs,
                                                 game.state_hash, ours.state_hash, game.binding_count, ours.binding_count, game.const_hash, ours.const_hash,
                                                 game.const_size, ours.const_size);
            }
        }
    }
    O::Reference(check);
    // The control: ours wrong on purpose by the table's own faults (stage.h), the descriptions made from the faulted table
    const u32 fault = run.control[part] ? ControlKind() & (part == 0 ? (Fault::ShortVolume | Fault::SwappedShadows) : Fault::OldVolume) : 0;
    std::array<CP::DispatchDesc, Commands> spoiled;
    const char* why = nullptr;
    const auto faulted = fault != 0 ? PlanStage(run.f, why, fault) : std::nullopt;
    std::string failed;
    bool ok = fault == 0 || faulted.has_value();
    for (u32 s = first; ok && s <= last; ++s) {
        const CP::DispatchDesc* d = &run.d[s];
        if (faulted) {
            ok = Describe(run.f, faulted->commands[s], run.queue, spoiled[s]);
            d = &spoiled[s];
        }
        ok = ok && IssueDescribed(run, s, *d, false, failed);
    }
    if (!ok) {
        O::Abort(check, "native_failed");
        c.incomplete[part].fetch_add(1, std::memory_order_relaxed);
        Refuse("check:" + failed);
        return;
    }
    O::Finish(check);
    c.complete[part].fetch_add(1, std::memory_order_relaxed);
}
/// Starts the check of one part, before the game's dispatches: the targets as they are now (S0), the game's into the reference
bool BeginCheck(Run& run, u32 part, std::span<const O::Target> targets) {
    const O::Meta meta{.frame = Core::DebugServer::PresentCount(), .view = 0x0f0u + part, .seq = frame_seq.load(std::memory_order_relaxed),
                       .control = run.control[part], .queue = run.queue, .keep_reference = true};
    const char* why = nullptr;
    run.outcheck[part] = O::Begin(targets, meta, why);
    if (run.outcheck[part] == nullptr) {
        run.check[part] = false;
        Refuse(std::string{"check:begin:"} + (why != nullptr ? why : "?"));
        return false;
    }
    C().checks[part].fetch_add(1, std::memory_order_relaxed);
    C().controls[part].fetch_add(run.control[part] ? 1 : 0, std::memory_order_relaxed);
    run.ref[part] = {};
    CP::SetReferenceSink(&run.ref[part], true);
    return true;
}

/// Own mode's verify: the targets saved before our issued dispatches (S0); the frame keeps our issued output (R)
void VerifyBegin(Run& run, u32 part, std::span<const O::Target> targets) {
    const u32 label = run.exercise < Commands ? 0x1b0u + run.exercise : 0x0f2u + part;
    const O::Meta meta{.frame = Core::DebugServer::PresentCount(), .view = label, .seq = frame_seq.load(std::memory_order_relaxed),
                       .queue = run.queue, .keep_reference = true};
    const char* why = nullptr;
    run.outcheck[part] = O::Begin(targets, meta, why);
    if (run.outcheck[part] == nullptr) {
        run.verify[part] = false;
        Refuse(std::string{"verify:begin:"} + (why != nullptr ? why : "?"));
    }
}
/// After our issued dispatches of a part: R saved, S0 back, the same descriptions once more (N), compared
void VerifyEnd(Run& run, u32 part) {
    O::Check* check = run.outcheck[part];
    run.outcheck[part] = nullptr;
    run.verify[part] = false;
    if (check == nullptr) {
        return;
    }
    const u32 first = part == 0 ? VolumeStep : Rasterize, last = part == 0 ? VolumeStep : Aberration;
    bool ok = true;
    for (u32 s = first; s <= last; ++s) {
        ok = ok && run.built[s] && (run.issued[s] || (run.discarded && s >= run.exercise));
    }
    O::Reference(check);
    std::string failed = "not_ours";
    for (u32 s = first; ok && s <= last; ++s) {
        ok = IssueDescribed(run, s, run.d[s], false, failed);
    }
    if (!ok) {
        O::Abort(check, "verify_incomplete");
        C().verify_incomplete[part].fetch_add(1, std::memory_order_relaxed);
        Refuse("verify:" + failed);
        return;
    }
    O::Finish(check);
    if (run.discarded) ++C().recovered[run.exercise];
    else ++C().verified[part];
}

/// The frame's stage ends (the followers' site, or a new volume before it): counted
void Close(Run& run) {
    if (!run.open) {
        return;
    }
    run.open = false;
    for (u32 part = 0; part < 2; ++part) {
        if (run.outcheck[part] != nullptr) {
            CP::SetReferenceSink(nullptr);
            O::Reference(run.outcheck[part]);
            O::Abort(run.outcheck[part], "stage_abandoned");
            run.outcheck[part] = nullptr;
            C().incomplete[part].fetch_add(1, std::memory_order_relaxed);
            Refuse("check:stage_abandoned");
        }
    }
    if (!run.followers_seen) {
        C().followers_missing.fetch_add(1, std::memory_order_relaxed);
    }
    if (Mode() != 1) {
        return;
    }
    u32 ours = 0;
    for (const bool issued : run.issued) {
        ours += issued ? 1 : 0;
    }
    (ours == Commands ? C().ours_whole : ours == 0 ? C().game_whole : C().ours_part).fetch_add(1, std::memory_order_relaxed);
}
bool Game(Run& run, u32 step) {
    ++run.by_game;
    C().game[step].fetch_add(1, std::memory_order_relaxed);
    return false;
}
} // namespace

int Mode() {
    static const int mode = [] {
        const char* e = std::getenv("TLG_M4_FOG");
        return e == nullptr ? 0 : std::string_view{e} == "check" ? 2 : e[0] == '1' ? 1 : 0;
    }();
    return mode;
}

void BeginView() {
    if (Mode() != 0) Close(t);
}

bool Volume(u64 rd, u64 jcc, u64 env, u64 cs, const u64* views, u32 x, u32 y) {
    if (Mode() == 0) {
        return false;
    }
    Run& run = t;
    Close(run);
    run.open = true, run.followers_seen = false;
    run.stage.reset();
    run.built = {}, run.issued = {}, run.by_game = 0;
    run.discarded = false;
    run.x = {}, run.y = {};
    run.x[VolumeStep] = x, run.y[VolumeStep] = y;
    run.outcheck = {};
    run.queue = NativeDraw::AsyncContextQueue(jcc);
    const u64 seq = frame_seq.fetch_add(1, std::memory_order_relaxed);
    run.ours = Mode() == 1 && Core::TestDelay::M4Fog();
    static const bool exercise = [] {
        const char* e = std::getenv("TLG_M4_FOG_EXERCISE");
        return e && std::string_view{e} == "1";
    }();
    run.exercise = run.ours && exercise && seq % 8 == 3 ? static_cast<u32>((seq / 8) % Commands) : Commands;
    const bool check = Mode() == 2 && seq % Every() == 0;
    const bool control = check && ControlKind() != 0 && (seq / Every()) % 2 == 1;
    run.check = {check, check}, run.control = {control && (ControlKind() & 3) != 0, control && (ControlKind() & 4) != 0};
    run.verify = {run.ours && VerifyOwn() && seq % Every() == 0, run.ours && VerifyOwn() && seq % Every() == 0};
    if (run.exercise < Commands && VerifyOwn()) {
        // Exercise one segment at a time. When the rasterizer falls
        // back, its second dispatch must also run on the game path.
        run.verify = {run.exercise == VolumeStep, run.exercise != VolumeStep};
    }
    C().frames.fetch_add(1, std::memory_order_relaxed);
    if (Mode() == 1 && !run.ours) {
        C().switched_off.fetch_add(1, std::memory_order_relaxed);
    }
    if (!run.ours && !check) {
        return Game(run, VolumeStep);
    }
    const char* why = nullptr;
    if (Gather(run.f, rd, jcc, env, cs, views, why)) {
        run.stage = PlanStage(run.f, why);
    }
    if (run.stage && run.stage->commands[VolumeStep].groups != std::array<u32, 3>{x, y, 1}) {
        run.stage.reset(), why = "groups_differ"; // (the plan's groups from the shapes are not the game's from its size field)
    }
    if (!run.stage) {
        Refuse(std::string{"plan:"} + (why != nullptr ? why : "?"));
        if (check) {
            O::Skip("fog_not_planned");
        }
        run.ours = false, run.check = {};
        return Game(run, VolumeStep);
    }
    C().planned.fetch_add(1, std::memory_order_relaxed);
    C().barriers.fetch_add(run.stage->plan.barriers, std::memory_order_relaxed);
    run.built[VolumeStep] = Describe(run.f, run.stage->commands[VolumeStep], run.queue, run.d[VolumeStep]);
    if (run.check[0]) {
        const std::array<O::Target, 1> targets{O::Target{.view_id = R<u64>(run.f.volume_uav + 0x10), .label = VolumeStep}}; // (3D: all 128 slices)
        BeginCheck(run, 0, targets);
        return Game(run, VolumeStep);
    }
    std::string refused = "volume:not_described";
    if (run.ours && run.built[VolumeStep] && run.verify[0]) {
        const std::array<O::Target, 1> targets{O::Target{.view_id = R<u64>(run.f.volume_uav + 0x10), .label = VolumeStep}};
        VerifyBegin(run, 0, targets);
    }
    if (run.ours && run.built[VolumeStep] && IssueDescribed(run, VolumeStep, run.d[VolumeStep], true, refused)) {
        run.issued[VolumeStep] = true;
        C().ours[VolumeStep].fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    if (run.ours) {
        Refuse(refused);
    }
    run.ours = false; // (this one and the rest of the stage by the game)
    return Game(run, VolumeStep);
}

void VolumeDone() {
    Run& run = t;
    if (run.open && run.outcheck[0] != nullptr) {
        if (run.verify[0]) {
            VerifyEnd(run, 0);
        } else {
            RunCheck(run, 0);
        }
    }
}

bool Follower(u32 step, u64 rd, u64 jcc, u64 env, u64 cs, u64 depth, u32 x, u32 y) {
    Run& run = t;
    if (Mode() == 0 || step < Rasterize || step > Aberration) {
        return false;
    }
    if (!run.open) { // (no fog volume this frame: the followers stay the game's)
        if (step == Rasterize) {
            Refuse("followers:no_volume_this_frame");
        }
        C().game[step].fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    run.followers_seen = true;
    const bool observe_tail = step == Aberration && run.discarded && run.exercise == Rasterize && run.outcheck[1];
    if (!run.ours && !run.check[1] && !observe_tail) {
        return Game(run, step);
    }
    const u64 h = R<u64>(env + 0x50);
    const u64 volume = h && h == run.f.h ? R<u64>(h + 0x18 + 8ull * run.f.index) : 0;
    if (!volume || run.f.jcc != jcc || run.f.rd != rd ||
        NativeDraw::AsyncContextQueue(jcc) != run.queue || R<u32>(run.f.h + 0x14) != run.f.index ||
        R<u64>(run.f.h + 0x40) != run.f.constants || R<u64>(volume + 0x48) != run.f.volume_srv ||
        R<u64>(volume + 0x50) != run.f.volume_uav) {
        Refuse(std::string{Names[step]} + ":objects_changed"); // (another context, device or history pair than the volume's)
        run.ours = false, run.check[1] = false;
        return Game(run, step);
    }
    run.x[step] = x, run.y[step] = y;
    run.f.cs[step] = cs;
    if (step == Rasterize) {
        // the targets may have been made again since S15 (a new size): gathered and planned again
        GatherTargets(run.f);
        run.f.depth = depth;
        if ((run.ours || run.check[1]) && run.stage) {
            const char* why = nullptr;
            run.stage = PlanStage(run.f, why);
            if (!run.stage) {
                Refuse(std::string{"plan:followers:"} + (why != nullptr ? why : "?"));
                run.ours = false, run.check[1] = false;
            }
        }
    }
    if (!run.stage || (!run.ours && !run.check[1] && !observe_tail)) {
        return Game(run, step);
    }
    if (run.stage->commands[step].groups != std::array<u32, 3>{x, y, 1}) {
        Refuse(std::string{Names[step]} + ":groups_differ");
        run.ours = false, run.check[1] = false;
        if (run.outcheck[1] != nullptr) {
            CP::SetReferenceSink(nullptr);
            O::Reference(run.outcheck[1]);
            O::Abort(run.outcheck[1], "groups_differ");
            run.outcheck[1] = nullptr;
            C().incomplete[1].fetch_add(1, std::memory_order_relaxed);
        }
        return Game(run, step);
    }
    run.built[step] = Describe(run.f, run.stage->commands[step], run.queue, run.d[step]);
    if (run.check[1]) {
        if (step == Rasterize) {
            const std::array<O::Target, 2> targets{O::Target{.view_id = R<u64>(run.f.raster_uav + 0x10), .label = Rasterize},
                                                   O::Target{.view_id = R<u64>(run.f.aberrated_uav + 0x10), .label = Aberration}};
            BeginCheck(run, 1, targets);
        }
        return Game(run, step);
    }
    if (!run.ours || (step == Aberration && !run.issued[Rasterize])) {
        return Game(run, step);
    }
    std::string refused = std::string{Names[step]} + ":not_described";
    if (step == Rasterize && run.verify[1] && run.built[step]) {
        const std::array<O::Target, 2> targets{O::Target{.view_id = R<u64>(run.f.raster_uav + 0x10), .label = Rasterize},
                                               O::Target{.view_id = R<u64>(run.f.aberrated_uav + 0x10), .label = Aberration}};
        VerifyBegin(run, 1, targets);
    }
    if (run.built[step] && IssueDescribed(run, step, run.d[step], true, refused)) {
        run.issued[step] = true;
        C().ours[step].fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    Refuse(refused);
    run.ours = false; // (this one and the rest of the stage by the game)
    return Game(run, step);
}

void FollowersDone() {
    Run& run = t;
    if (!run.open) {
        return;
    }
    if (run.outcheck[1] != nullptr) {
        if (run.verify[1]) {
            VerifyEnd(run, 1);
        } else {
            RunCheck(run, 1);
        }
    }
    Close(run);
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
                       {"live", Core::TestDelay::M4Fog()},
                       {"frames", v(c.frames)},
                       {"ours_whole", v(c.ours_whole)},
                       {"ours_part", v(c.ours_part)},
                       {"game_whole", v(c.game_whole)},
                       {"switched_off", v(c.switched_off)},
                       {"followers_missing", v(c.followers_missing)},
                       {"ours", each(c.ours)},
                       {"game", each(c.game)},
                       {"dropped", each(c.dropped)},
                       {"planned", v(c.planned)},
                       {"barriers", v(c.barriers)},
                       {"refused", refused},
                       {"first_refusal", [&] { std::scoped_lock lock{c.mutex}; return c.first_refusal; }()}};
    if (Mode() == 1 && VerifyOwn()) {
        out["verify"] = {{"fallback_replayed", each(c.recovered)}, {"every", Every()}, {"volume", v(c.verified[0])}, {"followers", v(c.verified[1])}, {"volume_incomplete", v(c.verify_incomplete[0])},
                         {"followers_incomplete", v(c.verify_incomplete[1])}, {"pictures", O::Report()}};
    }
    if (Mode() == 2) {
        const auto part = [&](u32 p) {
            return nlohmann::json{{"begun", v(c.checks[p])}, {"complete", v(c.complete[p])}, {"incomplete", v(c.incomplete[p])}, {"controls", v(c.controls[p])}};
        };
        out["check"] = {{"every", Every()}, {"control", ControlKind()}, {"volume", part(0)}, {"followers", part(1)}, {"same_command", each(c.same)},
                        {"different_command", each(c.differs)}, {"undescribed", each(c.undescribed)}, {"first_difference", first}, {"pictures", O::Report()}};
    }
    return out;
}
} // namespace Core::FogOwn
