// SPDX-License-Identifier: GPL-2.0-or-later
// Engine ownership plan A5b: see native_pass_loops.h. Each pass is written from its disassembly. The engine's state writes go into the device context's
// fields as the engine does (render targets + 0x4484.., viewport + 0x44e8.., depth-stencil + 0x46c8, rasterizer + 0x46e0, blend + 0x46f0, topology + 0x4480,
// shaders + 0x4690 / + 0x4698 with their reference counts, SRV table + 0x980), the draws through the engine's draw functions (the backend's hooks).

#include <algorithm>
#include <array>
#include <cmath>
#include <immintrin.h>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <span>
#include <string>
#include <vector>
#include <nlohmann/json.hpp>

#include "native/env_once.h"
#include "common/logging/log.h"
#include "native/native_c8.h"
#include "native/native_c8_verify.h"
#include "native/native_c_path.h"
#include "native/native_ctx_trace.h"
#include "native/native_debug_server.h"
#include "native/native_draw.h"
#include "native/native_guest.h"
#include "native/native_hooks.h"
#include "native/native_pass_loops.h"
#include "native/occlusion_live/own.h"
#include "native/frame_passes/particle_live.h"
#include "native/geometry_live/capture.h"
#include "native/native_vkb_graphics.h"
#include "native/native_vkb_objects.h"
#include "native/native_vkb_stream.h"

namespace Core::NativePassLoops {
using namespace Core::NativeGuest;
namespace {

constexpr u64 Handled = 1ull << 63;
constexpr u64 DrawAutoFn = 0x02488220, DrawIndexedFn = 0x0248e080, Memset = 0x024bf4e8;

bool LegacyOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_LEGACY_PASS_LOOPS"); return e != nullptr && e[0] == '1'; }();
    return on;
}
bool Listed(const char* env, const char* name) {
    const char* v = Core::EnvOnce(env);
    if (v == nullptr) {
        return false;
    }
    const std::string list = std::string(",") + v + ",";
    return list.find(std::string(",") + name + ",") != std::string::npos;
}
bool Off(const char* name) {
    return LegacyOn() || Listed("TLG_PASS_LOOPS_OFF", name);
}
bool Verify(const char* name) {
    return Listed("TLG_PASS_LOOPS_VERIFY", name);
}

// ----- the check -----
struct Snap {
    u32 kind = 0;
    u64 a1 = 0, a2 = 0, a3 = 0;
    std::vector<u8> state;
    bool operator==(const Snap& o) const {
        return kind == o.kind && a1 == o.a1 && a2 == o.a2 && a3 == o.a3 && state == o.state;
    }
};
/// The context state a draw uses (the dirty bytes left out: the backend's draw clears them in the engine's run, not in our dry one).
constexpr std::pair<u32, u32> SnapRegions[] = {{0x58, 0x80},     {0x170, 0x174},   {0x1f0, 0x1f4},   {0x290, 0x298},   {0x2d0, 0x2d8},
                                               {0x2e0, 0x2f0}, {0x300, 0x308}, {0x310, 0x318}, {0x350, 0x358}, {0x360, 0x370}, {0x580, 0x588}, {0x980, 0xac0}, {0xbb0, 0xbc0},   {0x4480, 0x4484}, {0x4484, 0x44c8},
                                               {0x44d0, 0x44d8}, {0x44e8, 0x4504}, {0x4690, 0x46a0}, {0x46a8, 0x46ac}, {0x46c8, 0x46d0},
                                               {0x46e0, 0x46ec}, {0x46f0, 0x470c}};
/// The context state saved and put back around our dry run (dirty bytes included).
constexpr std::pair<u32, u32> SaveRegions[] = {{0x58, 0x80}, {0x170, 0x178}, {0x1f0, 0x1f8}, {0x290, 0x2a0}, {0x2d0, 0x2f0}, {0x300, 0x310},
                                               {0x310, 0x320}, {0x350, 0x370}, {0x580, 0xd80}, {0x4470, 0x4710}, {0x13040, 0x13090}};
Snap TakeSnap(u64 ctx, u32 kind, u64 a1, u64 a2, u64 a3) {
    Snap s{kind, a1, a2, a3, {}};
    for (const auto& [from, to] : SnapRegions) {
        s.state.insert(s.state.end(), reinterpret_cast<const u8*>(ctx + from), reinterpret_cast<const u8*>(ctx + to));
    }
    return s;
}
std::vector<u8> SaveState(u64 ctx) {
    std::vector<u8> v;
    for (const auto& [from, to] : SaveRegions) {
        v.insert(v.end(), reinterpret_cast<const u8*>(ctx + from), reinterpret_cast<const u8*>(ctx + to));
    }
    return v;
}
void JsRelease(u64 o);
/// The shader slots hold a counted reference (64-bit count at + 8). Putting a saved state back moves the references with it: the new
/// object referenced now, the old one released (now, or into `deferred` when it must live until the check is over: the engine's end state
/// is put back after our dry run).
constexpr u32 CountedSlots[] = {0x4690, 0x4698};
void LoadState(u64 ctx, const std::vector<u8>& v, std::vector<u64>* deferred) {
    u64 old[std::size(CountedSlots)];
    for (size_t i = 0; i < std::size(CountedSlots); ++i) {
        old[i] = R<u64>(ctx + CountedSlots[i]);
    }
    size_t at = 0;
    for (const auto& [from, to] : SaveRegions) {
        std::memcpy(reinterpret_cast<void*>(ctx + from), v.data() + at, to - from);
        at += to - from;
    }
    for (size_t i = 0; i < std::size(CountedSlots); ++i) {
        const u64 now = R<u64>(ctx + CountedSlots[i]);
        if (now == old[i]) {
            continue;
        }
        if (now != 0) {
            std::atomic_ref<u64>(*reinterpret_cast<u64*>(now + 8)).fetch_add(1);
        }
        if (old[i] != 0) {
            if (deferred != nullptr) {
                deferred->push_back(old[i]);
            } else {
                JsRelease(old[i]);
            }
        }
    }
}
thread_local std::vector<Snap>* engine_snaps = nullptr;
thread_local std::vector<Snap>* dry_snaps = nullptr; ///< set: our dry run (draws recorded, reference counts left alone)

struct Counter {
    std::atomic<u64> runs{0}, engine{0}, verify_runs{0}, verify_diffs{0};
};
std::mutex counters_mutex;
std::vector<std::pair<std::string, Counter*>> counters;
std::string first_diff;
Counter& CounterOf(const char* name) {
    std::lock_guard lock{counters_mutex};
    for (auto& [n, c] : counters) {
        if (n == name) {
            return *c;
        }
    }
    counters.emplace_back(name, new Counter);
    return *counters.back().second;
}

using Guest9 = u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64, u64, u64, u64, u64);
/// A call hook's work: ours (handled), the engine's (off), or the check (the engine's function first, then ours dry, compared).
template <class Body>
u64 Run(const char* name, const char* hook, u64 ctx, const std::array<u64, 9>& a, Body body) {
    Counter& counter = CounterOf(name);
    if (Off(name)) {
        counter.engine.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    if (Verify(name) && engine_recording == false && dry_snaps == nullptr && !NativeCtxTrace::Active()) {
        static thread_local std::string current;
        if (const u64 original = GuestHooks::OriginalEntry(hook); original != 0) {
            counter.verify_runs.fetch_add(1, std::memory_order_relaxed);
            const std::vector<u8> start = SaveState(ctx);
            std::vector<Snap> engine;
            engine_snaps = &engine;
            engine_recording = true;
            NativeCtxTrace::BeginEngine(ctx);
            const u64 result = reinterpret_cast<Guest9>(original)(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8]);
            engine_recording = false;
            engine_snaps = nullptr;
            const std::vector<u8> end = SaveState(ctx);
            std::vector<u64> deferred;
            LoadState(ctx, start, &deferred);
            std::vector<Snap> ours;
            dry_snaps = &ours;
            engine_recording = true; // engine functions inside a pass draw too: their draws are recorded and dropped (EngineDraw)
            const bool calls_same = NativeCtxTrace::Finish(name, [&] { body(); });
            engine_recording = false;
            dry_snaps = nullptr;
            const std::vector<u8> our_end = SaveState(ctx);
            LoadState(ctx, end, nullptr);
            for (const u64 o : deferred) {
                JsRelease(o);
            }
            if (!(ours == engine) || !calls_same) {
                counter.verify_diffs.fetch_add(1, std::memory_order_relaxed);
                std::lock_guard lock{counters_mutex};
                if (first_diff.empty()) {
                    size_t i = 0;
                    while (i < ours.size() && i < engine.size() && ours[i] == engine[i]) {
                        ++i;
                    }
                    first_diff = std::string(name) + ": draws engine " + std::to_string(engine.size()) + " / ours " + std::to_string(ours.size()) +
                                 ", first different draw " + std::to_string(i) + (calls_same ? "" : ", context calls differ");
                    if (i < ours.size() && i < engine.size()) {
                        for (size_t b = 0; b < ours[i].state.size(); ++b) {
                            if (ours[i].state[b] != engine[i].state[b]) {
                                first_diff += ", state byte " + std::to_string(b);
                                break;
                            }
                        }
                    }
                }
            }
            (void)our_end;
            return Handled | result;
        }
    }
    body();
    counter.runs.fetch_add(1, std::memory_order_relaxed);
    return Handled;
}

// ----- the context's state, the engine's way -----
/// A Js object reference (64-bit count at + 8; the last one destroys it, virtual + 0x10).
void JsRelease(u64 o) {
    if (std::atomic_ref<u64>(*reinterpret_cast<u64*>(o + 8)).fetch_sub(1) == 1) {
        VcallVoid(o, 0x10);
    }
}
/// A counted object put into a context slot (the old one released, the new one referenced) and its dirty bit raised; nothing when it is
/// already there. Our dry run counts too (engine functions inside a pass do; LoadState moves the references when the state is put back).
void SetCounted(u64 slot, u64 object, u64 dirty, u8 bit) {
    const u64 old = R<u64>(slot);
    if (old == object) {
        return;
    }
    if (old != 0) {
        JsRelease(old);
    }
    W<u64>(slot, object);
    if (object != 0) {
        std::atomic_ref<u64>(*reinterpret_cast<u64*>(object + 8)).fetch_add(1);
    }
    W<u8>(dirty, R<u8>(dirty) | bit);
}
void VertexShader(u64 ctx, u64 shader) {
    SetCounted(ctx + 0x4698, shader, ctx + 0x46a0, 1);
}
void PixelShader(u64 ctx, u64 shader) {
    SetCounted(ctx + 0x4690, shader, ctx + 0x46a0, 2);
}
/// Render targets: `count` slots from + 0x4488 (the first one `first`, the rest cleared), depth view + 0x44d0.
void Targets(u64 ctx, u32 count, u64 first, u64 depth) {
    W<u32>(ctx + 0x4484, count);
    std::memset(reinterpret_cast<void*>(ctx + 0x4488), 0, 0x40);
    W<u64>(ctx + 0x4488, first);
    W<u8>(ctx + 0x44c8, 1);
    W<u64>(ctx + 0x44d0, depth);
    W<u8>(ctx + 0x44d8, 1);
}
void Viewport(u64 ctx, u32 w, u32 h) {
    W<u32>(ctx + 0x44e8, 1);
    W<u32>(ctx + 0x44ec, 0);
    W<u32>(ctx + 0x44f0, 0);
    W<float>(ctx + 0x44f4, static_cast<float>(static_cast<s64>(w)));
    W<float>(ctx + 0x44f8, static_cast<float>(static_cast<s64>(h)));
    W<u32>(ctx + 0x44fc, 0);
    W<u32>(ctx + 0x4500, 0x3f800000u);
    W<u8>(ctx + 0x466c, 1);
}
void DepthStencil(u64 ctx, u64 state) {
    if (R<u64>(ctx + 0x46c8) != state) {
        W<u64>(ctx + 0x46c8, state);
        W<u8>(ctx + 0x46d8, 1);
    }
}
void Blend(u64 ctx, u64 state, u64 factors_global, u32 mask = 0xffffffffu) {
    W<u64>(ctx + 0x46f0, state);
    std::memcpy(reinterpret_cast<void*>(ctx + 0x46f8), reinterpret_cast<const void*>(Global(factors_global)), 0x10);
    W<u32>(ctx + 0x4708, mask);
    W<u8>(ctx + 0x470c, 1);
}
void Rasterizer(u64 ctx, u64 state, u32 stencil_ref) {
    W<u64>(ctx + 0x46e0, state);
    W<u32>(ctx + 0x46e8, stencil_ref);
    W<u8>(ctx + 0x46ec, 1);
}
void Topology(u64 ctx, u32 topology) {
    if (R<u32>(ctx + 0x4480) != topology) {
        W<u32>(ctx + 0x4480, topology);
        W<u8>(ctx + 0x447c, R<u8>(ctx + 0x447c) | 1);
    }
}
void DrawAuto(u64 ctx, u32 count, u32 start) {
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32)>(Global(DrawAutoFn))(ctx, count, start);
}
void ClearSrvs(u64 ctx) {
    std::memset(reinterpret_cast<void*>(ctx + 0x980), 0, 0x400);
}

// ----- the passes -----
/// 0x01c6eaa0: the sun's cascade shadow mask (when the view has cascades, + 0x334): target = the mask (its + 0x50 view), depth `depth`,
/// depth-stencil + 0x3bf0, blend + 0x3ca8 [8 + the atlas count] with the factors 0x02523a50, rasterizer + 0x3c68 (ref 0x80), the cascade
/// constants (+ 0x4018 as constant buffer 0x10) and the sampler + 0x3d68, strip, vertex shader + 0x7b8, pixel shader 0x33 / 0x34 (view
/// + 0xa24), SRVs = the depth view and the cascade shadow texture + 0x41b0, 4 vertices.
void SunShadowMask(u64 rd, u64 mask, u64 depth, u64 depth_view, u64 view) {
    if (R<u32>(view + 0x334) == 0) {
        return;
    }
    const u64 ctx = R<u64>(rd + 0x2d8);
    const u32 atlas = R<u32>(rd + 0x4400);
    Targets(ctx, 1, R<u64>(mask + 0x50), depth);
    DepthStencil(ctx, R<u64>(rd + 0x3bf0));
    Blend(ctx, R<u64>(rd + 0x3ca8 + 8ull * (atlas + 8)), 0x02523a50);
    Rasterizer(ctx, R<u64>(rd + 0x3c68), 0x80);
    W<u64>(ctx + 0x70, R<u64>(rd + 0x4018));
    W<u32>(ctx + 0x170, 0x10);
    W<u32>(ctx + 0x1f0, 0);
    W<u64>(ctx + 0x68, R<u64>(rd + 0x3d68));
    Topology(ctx, 5);
    VertexShader(ctx, R<u64>(rd + 0x7b8));
    PixelShader(ctx, R<u64>(rd + 0x8e8 + ((R<u32>(view + 0xa24) != 0 ? 0x34ull : 0x33ull) << 4)));
    W<u64>(ctx + 0x980, depth_view);
    W<u64>(ctx + 0x988, R<u64>(rd + 0x41b0));
    DrawAuto(ctx, 4, 0);
    ClearSrvs(ctx);
}
/// 0x01c6fd40: a full-screen triangle into `target` (no depth) at w x h: depth-stencil + 0x3bf8, blend + 0x3ca8 (0x02523aa0),
/// rasterizer + 0x3c20, vertex shader + 0x838, pixel shader + 0xe38, SRV `source`, no sampler, strip, 3 vertices.
void DownsampleDepth(u64 rd, u64 target, u64 source, u32 w, u32 h) {
    const u64 ctx = R<u64>(rd + 0x2d8);
    W<u32>(ctx + 0x4484, 1);
    std::memset(reinterpret_cast<void*>(ctx + 0x4488), 0, 0x40);
    W<u8>(ctx + 0x44c8, 1);
    W<u64>(ctx + 0x44d0, target);
    W<u8>(ctx + 0x44d8, 1);
    Viewport(ctx, w, h);
    DepthStencil(ctx, R<u64>(rd + 0x3bf8));
    Blend(ctx, R<u64>(rd + 0x3ca8), 0x02523aa0);
    Rasterizer(ctx, R<u64>(rd + 0x3c20), 0);
    VertexShader(ctx, R<u64>(rd + 0x838));
    PixelShader(ctx, R<u64>(rd + 0xe38));
    W<u64>(ctx + 0x980, source);
    W<u64>(ctx + 0x68, 0);
    Topology(ctx, 5);
    if (!Core::OcclusionOwn::HalfDepth(rd, ctx, target, source, w, h)) { // (M4, TLG_M4_AO: the occlusion stage's first command, when S17a armed it)
        DrawAuto(ctx, 3, 0);
    }
    W<u64>(ctx + 0x980, 0);
}
/// 0x01c71500: a full-screen triangle with pixel shader `shader` (+ 0x8e8 + 0x10 * shader) and up to four SRVs; the state set before.
void FullscreenTri(u64 rd, u32 shader, u64 s0, u64 s1, u64 s2, u64 s3) {
    const u64 ctx = R<u64>(rd + 0x2d8);
    VertexShader(ctx, R<u64>(rd + 0x838));
    PixelShader(R<u64>(rd + 0x2d8), R<u64>(rd + 0x8e8 + (u64{shader} << 4)));
    const u64 c = R<u64>(rd + 0x2d8);
    W<u64>(c + 0x980, s0);
    W<u64>(c + 0x988, s1);
    W<u64>(c + 0x990, s2);
    W<u64>(c + 0x998, s3);
    if (shader != 0x70 || s3 || !NativeZPassGen::CompositeEnabled() ||
        !NativeZPassGen::CompositeTriangle(rd, c, s0, s1, s2)) {
        DrawAuto(R<u64>(rd + 0x2d8), 3, 0);
        if (shader==0x70 && NativeZPassGen::Particles()==NativeZPassGen::ParticleMode::Exercise)
            NativeZPassGen::CheckParticleRecovery();
    }
    ClearSrvs(R<u64>(rd + 0x2d8));
}
/// 0x01c6ffa0: a debug quad of texture `srv`: constants (+ 0x4590: the 0x024fdba0 block, (0, `level`, 0, 0), the 4x4 `matrix`, the rect)
/// sent to the constant buffer + 0x4610 (bound to slots + 0x290 / + 0x310 for the draw, then + 0x2db0 again), vertex shader + 0x6f8,
/// pixel shader + 0xaf8, strip, 4 vertices.
void DebugTargetQuad(u64 rd, u64 srv, u64 matrix, u64 rect, u32 level) {
    const u64 ctx = R<u64>(rd + 0x2d8);
    VertexShader(ctx, R<u64>(rd + 0x6f8));
    PixelShader(R<u64>(rd + 0x2d8), R<u64>(rd + 0xaf8));
    Topology(R<u64>(rd + 0x2d8), 5);
    const u64 c = R<u64>(rd + 0x2d8);
    W<u64>(c + 0x980, srv);
    std::memcpy(reinterpret_cast<void*>(rd + 0x4590), reinterpret_cast<const void*>(Global(0x024fdba0)), 0x20);
    W<u32>(rd + 0x45b0, 0);
    W<float>(rd + 0x45b4, static_cast<float>(static_cast<s32>(level)));
    W<u32>(rd + 0x45b8, 0);
    W<u32>(rd + 0x45bc, 0);
    std::memcpy(reinterpret_cast<void*>(rd + 0x45c0), reinterpret_cast<const void*>(matrix), 0x40);
    std::memcpy(reinterpret_cast<void*>(rd + 0x4600), reinterpret_cast<const void*>(rect), 0x10);
    const u64 c2 = R<u64>(rd + 0x2d8);
    ::Core::NativeDraw::UpdateSubresource(c2, R<u64>(rd + 0x4610), rd + 0x4590); // (C8 JS leaves: UpdateSubresource; the switch off: the virtual as before)
    const u64 cb = R<u64>(rd + 0x4610);
    W<u64>(R<u64>(rd + 0x2d8) + 0x290, cb);
    W<u64>(R<u64>(rd + 0x2d8) + 0x310, cb);
    DrawAuto(R<u64>(rd + 0x2d8), 4, 0);
    W<u64>(R<u64>(rd + 0x2d8) + 0x980, 0);
    const u64 c3 = R<u64>(rd + 0x2d8);
    W<u64>(c3 + 0x290, R<u64>(rd + 0x2db0));
    W<u64>(c3 + 0x310, R<u64>(rd + 0x2db0));
}
/// 0x01c7f790: the render device's spare target (+ 0x4070 texture, + 0x4078 target view, + 0x4080 shader view, size + 0x4068) made
/// again when the size changes: texture desc {w, h, the 0x024ff660 block, 0x10000}, view descs from the device's defaults / 0x02524070.
void SpareTarget(u64 rd, u32 w, u32 h) {
    if (const u64 tex = R<u64>(rd + 0x4070); tex != 0) {
        if (R<u32>(rd + 0x4068) == w && R<u32>(rd + 0x406c) == h) {
            return;
        }
        JsRelease(tex);
        W<u64>(rd + 0x4070, 0);
        if (const u64 srv = R<u64>(rd + 0x4080); srv != 0) {
            JsRelease(srv);
            W<u64>(rd + 0x4080, 0);
        }
        if (const u64 rtv = R<u64>(rd + 0x4078); rtv != 0) {
            JsRelease(rtv);
            W<u64>(rd + 0x4078, 0);
        }
    }
    W<u32>(rd + 0x4068, w);
    W<u32>(rd + 0x406c, h);
    alignas(16) u8 desc[0x2c] = {};
    W<u32>(reinterpret_cast<u64>(desc), w);
    W<u32>(reinterpret_cast<u64>(desc) + 4, h);
    std::memcpy(desc + 8, reinterpret_cast<const void*>(Global(0x024ff660)), 0x20);
    W<u32>(reinterpret_cast<u64>(desc) + 0x28, 0x10000);
    if (static_cast<s32>(CallA(0x02477370, R<u64>(rd + 0x2c8), reinterpret_cast<u64>(desc), u64{0}, rd + 0x4070)) < 0) {
        LOG_ERROR(Render, "A5b: the spare target texture was not made ({}x{})", w, h);
    }
    if (static_cast<s32>(CallA(0x02491370, R<u64>(rd + 0x4070), u64{0}, rd + 0x4078)) < 0) {
        LOG_ERROR(Render, "A5b: the spare target view was not made");
    }
    alignas(16) u8 srv_desc[0x10];
    std::memcpy(srv_desc, reinterpret_cast<const void*>(Global(0x02524070)), 0x10);
    if (static_cast<s32>(CallA(0x02493620, R<u64>(rd + 0x4070), reinterpret_cast<u64>(srv_desc), rd + 0x4080)) < 0) {
        LOG_ERROR(Render, "A5b: the spare target shader view was not made");
    }
}
/// 0x01c7f9c0: the lighting set's fallback copy: the spare target at `set`'s size (+ 0x2c / + 0x30), full-screen triangle into it
/// (depth-stencil + 0x3bf8, blend + 0x3ca8 (0x02524080), rasterizer + 0x3c18, 4 targets with the spare view first, no depth), vertex
/// shader + 0x838, pixel shader + 0xdf8 (set + 0x3c == 1) or + 0xe88, the set's + 0x48 view as SRV, + 0x46a8 bits 16-21 = 8 for the draw.
void LightingFallback(u64 rd, u64 set) {
    const u32 w = R<u32>(set + 0x2c), h = R<u32>(set + 0x30);
    CallA(0x01c7f790, rd, u64{w}, u64{h});
    const u64 ctx = R<u64>(rd + 0x2d8);
    DepthStencil(ctx, R<u64>(rd + 0x3bf8));
    Blend(ctx, R<u64>(rd + 0x3ca8), 0x02524080);
    Rasterizer(ctx, R<u64>(rd + 0x3c18), 0);
    W<u64>(ctx + 0x68, 0);
    Topology(ctx, 5);
    Targets(ctx, 4, R<u64>(rd + 0x4078), 0);
    Viewport(ctx, w, h);
    VertexShader(ctx, R<u64>(rd + 0x838));
    PixelShader(ctx, R<u64>(R<u32>(set + 0x3c) == 1 ? rd + 0xdf8 : rd + 0xe88));
    W<u32>(ctx + 0x46a8, (R<u32>(ctx + 0x46a8) & 0xffc0ffffu) | 0x80000u);
    W<u8>(ctx + 0x46a4, 1);
    W<u64>(ctx + 0x980, R<u64>(set + 0x48));
    DrawAuto(ctx, 3, 0);
    W<u64>(ctx + 0x980, 0);
    W<u32>(ctx + 0x46a8, R<u32>(ctx + 0x46a8) & 0xffc0ffffu);
    W<u8>(ctx + 0x46a4, 1);
}


// ----- part 2: the primitive list passes and the sky -----
void DrawIndexed(u64 ctx, u32 count, u32 start, u32 base, u32 flag) {
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, u32, u32)>(Global(DrawIndexedFn))(ctx, count, start, base, flag);
}
/// The vertex count of a part: (primitives, kind) -> triangles x 3, strip + 2, lines x 2, points; other kinds 0.
u32 PartVertices(u32 primitives, u8 kind) {
    switch (kind) {
    case 0:
        return primitives * 3;
    case 1:
        return primitives + 2;
    case 2:
        return primitives * 2;
    case 3:
        return primitives;
    default:
        return 0;
    }
}
/// A primitive item's geometry source (item + 0x20) bound when it differs from the last one: its render holder (+ 0x38, made on first
/// use: 0x28 bytes, vtable 0x026e6e48, 0x01c45ba0, then its streams 0x01c45fb0) -> the vertex buffer (+ 0x48 -> + 0x38) as constant
/// buffer 0x10 (+ 0x70, size + 0x170) and the index buffer (+ 0x50 -> + 0x38 -> + 0x20, or none) at + 0x58 with format 0x39 (+ 0x60).
/// Returns false when the holder has no vertex buffer (the item is skipped, the last source kept).
bool BindSource(u64 rd, u64 src) {
    u64 holder = R<u64>(src + 0x38);
    if (holder == 0) {
        holder = CallA(0x024bd918, u64{0x28});
        CallA(0x01c80b60, holder);
        W<u64>(holder, Global(0x026e6e48));
        W<u64>(holder + 0x20, 0);
        CallA(0x01c45ba0, holder, src);
        W<u64>(src + 0x38, holder);
        CallA(0x01c45fb0, holder, R<u64>(rd + 0x2d8), src, u64{0});
    }
    const u64 streams = R<u64>(holder + 0x20);
    const u64 vb = R<u64>(R<u64>(streams + 0x48) + 0x38);
    if (vb == 0) {
        return false;
    }
    const u64 ib_holder = R<u64>(streams + 0x50);
    const u64 ib = ib_holder != 0 ? R<u64>(ib_holder + 0x38) : 0;
    const u64 ctx = R<u64>(rd + 0x2d8);
    W<u64>(ctx + 0x70, R<u64>(vb + 0x20));
    W<u32>(ctx + 0x170, R<u32>(vb + 0x40));
    W<u32>(ctx + 0x1f0, 0);
    W<u64>(ctx + 0x58, ib != 0 ? R<u64>(ib + 0x20) : 0);
    W<u64>(ctx + 0x60, 0x39);
    return true;
}
/// A colour constant from bytes b0..b3 at `rgba` and `scale`: (b2 s k, b1 s k, b0 s k, b3 k), k = the 1/255 at `k_global`, into render
/// device + 0x2d10 and sent to the constant buffer + 0x2db0.
void ColourConstant(u64 rd, u64 rgba, float scale, u64 k_global) {
    const float k = R<float>(Global(k_global));
    const float ks = k * scale;
    const float f[4] = {ks * static_cast<float>(R<u8>(rgba + 2)), ks * static_cast<float>(R<u8>(rgba + 1)), ks * static_cast<float>(R<u8>(rgba)),
                        k * static_cast<float>(R<u8>(rgba + 3))};
    std::memcpy(reinterpret_cast<void*>(rd + 0x2d10), f, 16);
    const u64 ctx = R<u64>(rd + 0x2d8);
    ::Core::NativeDraw::UpdateSubresource(ctx, R<u64>(rd + 0x2db0), rd + 0x2d10); // (C8 JS leaves: UpdateSubresource; the switch off: the virtual as before)
}
/// One part drawn: topology from 0x025384d0 [kind], indexed (the source has an index buffer: count, start, base = item + 0x60, 1) or auto.
void DrawPart(u64 rd, u64 part, u64 item, u64 src) {
    const u8 kind = R<u8>(part + 0x20);
    Topology(R<u64>(rd + 0x2d8), R<u32>(Global(0x025384d0) + 4ull * kind));
    const u32 n = PartVertices(R<u32>(part + 0x14), kind);
    if (R<u64>(src + 0x50) != 0) {
        DrawIndexed(R<u64>(rd + 0x2d8), n, R<u32>(part + 0x10), R<u32>(item + 0x60), 1);
    } else {
        DrawAuto(R<u64>(rd + 0x2d8), n, R<u32>(part + 0x10));
    }
}
/// 0x01c701e0: a view's primitive list `kind` (view + 0x478 + 0x18 * kind, count + 8) with the shadow slot shaders (vertex + 0x428, pixel
/// + 0x938, sampler + 0x3d90): items without a draw callback (+ 0x38) by geometry source; per part its material (+ 0x18) picks blend
/// (0x025b04f0 [+ 0x158], factors 0x02523ab0) and pixel shader (kind 5: + 0x958, 4: + 0x948, else + 0x938), its resources
/// (0x01c92b60) and its colour constants (+ 0x98 bytes, + 0x9c scale).
void ShadowSlotPass(u64 rd, u64 view, s32 kind) {
    VertexShader(R<u64>(rd + 0x2d8), R<u64>(rd + 0x428));
    PixelShader(R<u64>(rd + 0x2d8), R<u64>(rd + 0x938));
    W<u64>(R<u64>(rd + 0x2d8) + 0x68, R<u64>(rd + 0x3d90));
    const u64 list = view + 0x478 + 0x18 * static_cast<s64>(kind);
    u32 blend = 0x18;
    u64 prev = 0;
    for (u32 i = 0; i < R<u32>(list + 8); ++i) {
        const u64 item = R<u64>(R<u64>(list) + 8ull * static_cast<s32>(i));
        if (R<u64>(item + 0x38) != 0) {
            continue;
        }
        const u64 src = R<u64>(item + 0x20);
        if (src != prev) {
            if (src == 0 || !BindSource(rd, src)) {
                continue;
            }
            prev = src;
        }
        if (prev == 0) {
            continue;
        }
        CallA(0x01c932d0, R<u64>(rd + 0x2d8), item);
        for (u32 p = 0; p < R<u16>(item + 0x64); ++p) {
            const u64 part = R<u64>(item + 0x58) + 0x38ull * p;
            const u64 material = R<u64>(part + 0x18);
            const s64 mk = R<s32>(material + 0x158);
            u32 b = 0;
            u64 ps = R<u64>(rd + 0x938);
            if (static_cast<u64>(mk) < 6) {
                b = R<u32>(Global(0x025b04f0) + 4ull * static_cast<u64>(mk));
                ps = mk == 5 ? R<u64>(rd + 0x958) : mk == 4 ? R<u64>(rd + 0x948) : R<u64>(rd + 0x938);
            }
            PixelShader(R<u64>(rd + 0x2d8), ps);
            if (b != blend) {
                blend = b;
                Blend(R<u64>(rd + 0x2d8), R<u64>(rd + 0x3ca8 + 8ull * b), 0x02523ab0);
            }
            CallA(0x01c92b60, R<u64>(rd + 0x2d8), material);
            ColourConstant(rd, material + 0x98, R<float>(material + 0x9c), 0x024f1578);
            DrawPart(rd, part, item, prev);
        }
    }
    W<u64>(R<u64>(rd + 0x2d8) + 0x980, 0);
}
/// 0x01c70820: a view's primitive list `kind` drawn with the state set before; flag bit 0: per part colour constants (part bytes + 0,
/// scale + 4; constant slots + 0x290 / + 0x310 = + 0x2db0), bit 1: per part texture (part + 8 through 0x01c59060, its + 0x48 view as SRV;
/// a part without one is not drawn).
void IndexedAutoPasses(u64 rd, u64 view, s32 kind, u32 flags) {
    TLG_C_PATH("a5b_indexed_auto", "indexed / auto list pass kind {:#x} flags {}", kind, flags);
    const u64 list = view + 0x478 + 0x18 * static_cast<s64>(kind);
    if (R<u32>(list + 8) != 0) {
        u64 prev = 0;
        for (u32 i = 0; i < R<u32>(list + 8); ++i) {
            const u64 item = R<u64>(R<u64>(list) + 8ull * static_cast<s32>(i));
            if (R<u64>(item + 0x38) != 0) {
                continue;
            }
            const u64 src = R<u64>(item + 0x20);
            if (src != prev) {
                if (src == 0 || !BindSource(rd, src)) {
                    continue;
                }
            }
            prev = 0;
            if (src == 0) {
                continue;
            }
            CallA(0x01c932d0, R<u64>(rd + 0x2d8), item);
            prev = src;
            for (u32 p = 0; p < R<u16>(item + 0x64); ++p) {
                const u64 part = R<u64>(item + 0x58) + 0x38ull * p;
                if ((flags & 1) != 0) {
                    const u64 ctx = R<u64>(rd + 0x2d8);
                    W<u64>(ctx + 0x290, R<u64>(rd + 0x2db0));
                    W<u64>(ctx + 0x310, R<u64>(rd + 0x2db0));
                    ColourConstant(rd, part, R<float>(part + 4), 0x024f157c);
                }
                if ((flags & 2) != 0) {
                    const u64 tex = R<u64>(part + 8);
                    if (tex == 0) {
                        continue;
                    }
                    const u64 gpu = CallA(0x01c59060, rd, tex);
                    W<u64>(R<u64>(rd + 0x2d8) + 0x980, gpu != 0 ? R<u64>(gpu + 0x48) : 0);
                }
                DrawPart(rd, part, item, src);
            }
        }
    }
    W<u64>(R<u64>(rd + 0x2d8) + 0x980, 0);
}
/// 0x01c7fc90: the sky / cloud target: the cloud resource (name 0x0258ec5c, requested once through the resource system with the callback
/// 0x01c800c0 into render device + 0x4040; the class default of name 0x0258ec7f kept at + 0x4048), then, once the resource is loaded
/// (+ 0x16 bit 1), the target + 0x4050 made again at w x h with `samples` when it differs (format 0x1a; view kind 6 for more than one
/// sample, else 4) and cleared to 0.
void SkyboxCloud(u64 rd, u32 w, u32 h, u32 samples) {
    if (R<u64>(rd + 0x4048) == 0) {
        const u64 core = R<u64>(R<u64>(Global(App)) + 0x38);
        StaticName(0x0691f140, 0x0691f148, 0x0258ec5c, 0x22);
        W<u32>(core + 0x100, 1);
        CallA(0x01f80b30, R<u64>(core + 0xf8), Global(0x0691f148), Global(0x01c800c0), rd + 0x4040, u64{0}, u64{0});
        const u64 text = Global(0x0258ec7f);
        u32 name = static_cast<u32>(CallA(0x01e45240, text, CallA(0x01e45080, text) & 0xffffffffu, u64{0x27}, u64{1}));
        const u32 held = name;
        const u64 o = CallA(0x01d8ed90, R<u64>(Global(ClassTable)), R<u64>(Global(0x069a3410)), reinterpret_cast<u64>(&name), u64{0});
        SwapRef(rd + 0x4048, o);
        NameUnref(held);
    }
    const u64 res = R<u64>(rd + 0x4040);
    if (res == 0 || (R<u8>(res + 0x16) & 2) == 0) {
        return;
    }
    if (const u64 t = R<u64>(rd + 0x4050); t != 0) {
        if (R<u32>(t + 0x2c) == w && R<u32>(t + 0x30) == h && R<u32>(t + 0x3c) == samples) {
            return;
        }
        const s32 refs = R<s32>(t + 8);
        W<s32>(t + 8, refs - 1);
        if (refs <= 1) {
            VcallVoid(t, 8);
        }
        W<u64>(rd + 0x4050, 0);
    }
    const u64 o = CallA(0x024bd918, u64{0x68});
    CallA(0x01c80b60, o);
    std::memset(reinterpret_cast<void*>(o + 0x20), 0, 0x10);
    W<u64>(o + 0x30, 0);
    std::memset(reinterpret_cast<void*>(o + 0x40), 0, 0x20);
    W<u64>(o, Global(0x026e74c0));
    W<u64>(o + 0x60, 0);
    W<u64>(rd + 0x4050, o);
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64, u64, u64, u64, u64, u64, u64, u64, u64)>(Global(0x01c96220))(
        o, w, h, 0, 1, 0x28, 0x1a, 0x1a, 0, samples, 1, 0, 0);
    const u64 tex = R<u64>(o + 0x40);
    const u64 v = CallA(0x024bd918, u64{0x98});
    W<u64>(v, Global(0x026fe4b0));
    W<u64>(v + 8, 1);
    W<u32>(v + 0x18, 0x16);
    W<u64>(v + 0x10, std::atomic_ref<u64>(*reinterpret_cast<u64*>(Global(0x067d6b28))).fetch_add(1));
    W<u64>(v, Global(0x026fe110));
    W<u64>(v + 0x20, 0);
    W<u64>(v + 0x28, 0xffffffff00000000ull);
    std::atomic_ref<u64>(*reinterpret_cast<u64*>(R<u64>(Global(0x06b03558)) + 0x10090)).fetch_add(1);
    std::memset(reinterpret_cast<void*>(v + 0x30), 0, 0x10);
    W<u64>(v, Global(0x026fe3b0));
    W<u64>(v + 0x30, tex);
    std::atomic_ref<u64>(*reinterpret_cast<u64*>(tex + 8)).fetch_add(1);
    W<u32>(v + 0x40, 0x1a);
    W<u32>(v + 0x44, samples > 1 ? 6 : 4);
    W<u32>(v + 0x48, 0);
    W<u64>(v + 0x4c, 0); // the engine leaves 8 bytes of its stack here (unused words of the view description)
    CallA(0x02491080, v);
    W<u64>(o + 0x60, v);
    alignas(16) const u8 zero[16] = {};
    CallA(0x02483380, R<u64>(rd + 0x2d8), R<u64>(R<u64>(rd + 0x4050) + 0x60), reinterpret_cast<u64>(zero));
}


// ----- part 3: the shadowed light mask -----
/// The light mask constants (render device + 0x2dc0 .. + 0x2e0c): the light's projection (light + 0x90) inverted (identity when its
/// determinant is within 1e-5 of 0) times the view's two matrices (view + 0x210, + 0x250) and the light's rows + 0xd0 .. + 0x10c, the atlas
/// size and its inverse, the light's + 8 / + 4 words. Generated from our trace of the engine's code (float order kept, no FMA). C8c: written to `dst`
/// (0x50 bytes; LightMaskConstants: render device + 0x2dc0, the engine's place).
void LightMaskConstantsTo(u64 rd, u64 light, u64 view, u64 dst) {
    const float t3 = (R<float>(light + 0xac) * R<float>(light + 0x98)) - (R<float>(light + 0xa8) * R<float>(light + 0x9c));
    const float t6 = (R<float>(light + 0xbc) * R<float>(light + 0x98)) - (R<float>(light + 0xb8) * R<float>(light + 0x9c));
    const float t10 = (R<float>(light + 0xcc) * R<float>(light + 0x98)) - (R<float>(light + 0xc8) * R<float>(light + 0x9c));
    const float t12 = (R<float>(light + 0xbc) * R<float>(light + 0xa8)) - (R<float>(light + 0xb8) * R<float>(light + 0xac));
    const float t15 = (R<float>(light + 0xcc) * R<float>(light + 0xa8)) - (R<float>(light + 0xc8) * R<float>(light + 0xac));
    const float t18 = (R<float>(light + 0xcc) * R<float>(light + 0xb8)) - (R<float>(light + 0xc8) * R<float>(light + 0xbc));
    const float t35 = (R<float>(light + 0x94) * t12) + ((R<float>(light + 0xb4) * t3) - (R<float>(light + 0xa4) * t6));
    const float t36 = (R<float>(light + 0x94) * t15) + ((R<float>(light + 0xc4) * t3) - (R<float>(light + 0xa4) * t10));
    const float t37 = (R<float>(light + 0x94) * t18) + ((R<float>(light + 0xc4) * t6) - (R<float>(light + 0xb4) * t10));
    const float t38 = (R<float>(light + 0xc4) * t12) + ((R<float>(light + 0xa4) * t18) - (R<float>(light + 0xb4) * t15));
    const float t47 = (t36 * R<float>(light + 0xb0)) + (t38 * R<float>(light + 0x90));
    const float t48 = (t37 * R<float>(light + 0xa0)) + (t35 * R<float>(light + 0xc0));
    const float t51 = t47 - t48;
    const float t52 = t48 - t47;
    const float t56 = (R<float>(light + 0xa4) * R<float>(light + 0x90)) - (R<float>(light + 0x94) * R<float>(light + 0xa0));
    const float t59 = (R<float>(light + 0xb4) * R<float>(light + 0x90)) - (R<float>(light + 0xb0) * R<float>(light + 0x94));
    const float t61 = (R<float>(light + 0xc4) * R<float>(light + 0x90)) - (R<float>(light + 0xc0) * R<float>(light + 0x94));
    const float t65 = (R<float>(light + 0xa0) * R<float>(light + 0xb4)) - (R<float>(light + 0xb0) * R<float>(light + 0xa4));
    const float t67 = (R<float>(light + 0xa0) * R<float>(light + 0xc4)) - (R<float>(light + 0xc0) * R<float>(light + 0xa4));
    const float t70 = (R<float>(light + 0xb0) * R<float>(light + 0xc4)) - (R<float>(light + 0xc0) * R<float>(light + 0xb4));
    const float t71 = 1.0f / t51;
    const float t72 = -t71;
    const float t76 = t35 * t72;
    const float t77 = t36 * t71;
    const float t78 = t37 * t72;
    const float t79 = t38 * t71;
    const float t101 = t71 * (((R<float>(light + 0x90) * t12) - (R<float>(light + 0xa0) * t6)) + (R<float>(light + 0xb0) * t3));
    const float t102 = t72 * (((R<float>(light + 0x90) * t15) - (R<float>(light + 0xa0) * t10)) + (R<float>(light + 0xc0) * t3));
    const float t103 = t71 * (((R<float>(light + 0x90) * t18) - (R<float>(light + 0xb0) * t10)) + (R<float>(light + 0xc0) * t6));
    const float t104 = t72 * (((R<float>(light + 0xa0) * t18) - (R<float>(light + 0xb0) * t15)) + (R<float>(light + 0xc0) * t12));
    const float t109 = ((t70 * R<float>(light + 0xac)) + (t65 * R<float>(light + 0xcc))) - (t67 * R<float>(light + 0xbc));
    const float t114 = (t61 * R<float>(light + 0xbc)) - ((t70 * R<float>(light + 0x9c)) + (t59 * R<float>(light + 0xcc)));
    const float t119 = ((t67 * R<float>(light + 0x9c)) + (t56 * R<float>(light + 0xcc))) - (t61 * R<float>(light + 0xac));
    const float t129 = (t67 * R<float>(light + 0xb8)) - ((t70 * R<float>(light + 0xa8)) + (t65 * R<float>(light + 0xc8)));
    const float t134 = ((t70 * R<float>(light + 0x98)) + (t59 * R<float>(light + 0xc8))) - (t61 * R<float>(light + 0xb8));
    const float t148 = ((t65 * R<float>(light + 0x98)) + (t56 * R<float>(light + 0xb8))) - (t59 * R<float>(light + 0xa8));
    const float t156 = (((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? t76 : 0.0f);
    const float t157 = (((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? t77 : 0.0f);
    const float t158 = (((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? t78 : 0.0f);
    const float t159 = (((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? t79 : 1.0f);
    const float t161 = (((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? (t71 * t148) : 1.0f);
    const float t162 = (((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? (((t59 * R<float>(light + 0xac)) - ((t65 * R<float>(light + 0x9c)) + (t56 * R<float>(light + 0xbc)))) * t71) : 0.f);
    const float t163 = (((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? (t71 * t119) : 1.0f);
    const float t164 = (((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? (t71 * t114) : 0.f);
    const float t165 = (((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? (t71 * t109) : 0.f);
    const float t167 = (((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? t101 : 0.0f);
    const float t168 = (((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? t102 : 0.0f);
    const float t169 = (((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? t103 : 1.0f);
    const float t170 = (((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? t104 : 0.0f);
    const float t172 = (((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? (t71 * t134) : 0.f);
    const float t173 = (((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? (((t61 * R<float>(light + 0xa8)) - ((t67 * R<float>(light + 0x98)) + (t56 * R<float>(light + 0xc8)))) * t71) : 0.f);
    const float t176 = (((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? (t129 * t71) : 0.f);
    const float t238 = ((R<float>(view + 0x214) * t170) + (R<float>(view + 0x210) * t159)) + ((R<float>(view + 0x218) * t165) + (R<float>(view + 0x21c) * t176));
    const float t239 = ((R<float>(view + 0x214) * t169) + (R<float>(view + 0x210) * t158)) + ((R<float>(view + 0x218) * t164) + (R<float>(view + 0x21c) * t172));
    const float t240 = ((R<float>(view + 0x214) * t168) + (R<float>(view + 0x210) * t157)) + ((R<float>(view + 0x218) * t163) + (R<float>(view + 0x21c) * t173));
    const float t241 = ((R<float>(view + 0x214) * t167) + (R<float>(view + 0x210) * t156)) + ((R<float>(view + 0x218) * t162) + (R<float>(view + 0x21c) * t161));
    const float t242 = ((R<float>(view + 0x224) * t170) + (R<float>(view + 0x220) * t159)) + ((R<float>(view + 0x228) * t165) + (R<float>(view + 0x22c) * t176));
    const float t243 = ((R<float>(view + 0x224) * t169) + (R<float>(view + 0x220) * t158)) + ((R<float>(view + 0x228) * t164) + (R<float>(view + 0x22c) * t172));
    const float t244 = ((R<float>(view + 0x224) * t168) + (R<float>(view + 0x220) * t157)) + ((R<float>(view + 0x228) * t163) + (R<float>(view + 0x22c) * t173));
    const float t245 = ((R<float>(view + 0x224) * t167) + (R<float>(view + 0x220) * t156)) + ((R<float>(view + 0x228) * t162) + (R<float>(view + 0x22c) * t161));
    const float t294 = ((R<float>(view + 0x234) * t170) + (R<float>(view + 0x230) * t159)) + ((R<float>(view + 0x238) * t165) + (R<float>(view + 0x23c) * t176));
    const float t295 = ((R<float>(view + 0x234) * t169) + (R<float>(view + 0x230) * t158)) + ((R<float>(view + 0x238) * t164) + (R<float>(view + 0x23c) * t172));
    const float t296 = ((R<float>(view + 0x234) * t168) + (R<float>(view + 0x230) * t157)) + ((R<float>(view + 0x238) * t163) + (R<float>(view + 0x23c) * t173));
    const float t297 = ((R<float>(view + 0x234) * t167) + (R<float>(view + 0x230) * t156)) + ((R<float>(view + 0x238) * t162) + (R<float>(view + 0x23c) * t161));
    const float t298 = ((R<float>(view + 0x244) * t170) + (R<float>(view + 0x240) * t159)) + ((R<float>(view + 0x248) * t165) + (R<float>(view + 0x24c) * t176));
    const float t299 = ((R<float>(view + 0x244) * t169) + (R<float>(view + 0x240) * t158)) + ((R<float>(view + 0x248) * t164) + (R<float>(view + 0x24c) * t172));
    const float t300 = ((R<float>(view + 0x244) * t168) + (R<float>(view + 0x240) * t157)) + ((R<float>(view + 0x248) * t163) + (R<float>(view + 0x24c) * t173));
    const float t301 = ((R<float>(view + 0x244) * t167) + (R<float>(view + 0x240) * t156)) + ((R<float>(view + 0x248) * t162) + (R<float>(view + 0x24c) * t161));
    const float t350 = ((t242 * R<float>(view + 0x254)) + (t238 * R<float>(view + 0x250))) + ((t294 * R<float>(view + 0x258)) + (t298 * R<float>(view + 0x25c)));
    const float t351 = ((t243 * R<float>(view + 0x254)) + (t239 * R<float>(view + 0x250))) + ((t295 * R<float>(view + 0x258)) + (t299 * R<float>(view + 0x25c)));
    const float t352 = ((t244 * R<float>(view + 0x254)) + (t240 * R<float>(view + 0x250))) + ((t296 * R<float>(view + 0x258)) + (t300 * R<float>(view + 0x25c)));
    const float t353 = ((t241 * R<float>(view + 0x250)) + (t301 * R<float>(view + 0x25c))) + ((t245 * R<float>(view + 0x254)) + (t297 * R<float>(view + 0x258)));
    const float t354 = ((t242 * R<float>(view + 0x264)) + (t238 * R<float>(view + 0x260))) + ((t294 * R<float>(view + 0x268)) + (t298 * R<float>(view + 0x26c)));
    const float t355 = ((t243 * R<float>(view + 0x264)) + (t239 * R<float>(view + 0x260))) + ((t295 * R<float>(view + 0x268)) + (t299 * R<float>(view + 0x26c)));
    const float t356 = ((t244 * R<float>(view + 0x264)) + (t240 * R<float>(view + 0x260))) + ((t296 * R<float>(view + 0x268)) + (t300 * R<float>(view + 0x26c)));
    const float t357 = ((t245 * R<float>(view + 0x264)) + (t241 * R<float>(view + 0x260))) + ((t297 * R<float>(view + 0x268)) + (t301 * R<float>(view + 0x26c)));
    const float t406 = ((R<float>(view + 0x270) * t238) + (R<float>(view + 0x278) * t294)) + ((R<float>(view + 0x274) * t242) + (R<float>(view + 0x27c) * t298));
    const float t407 = ((R<float>(view + 0x270) * t239) + (R<float>(view + 0x278) * t295)) + ((R<float>(view + 0x274) * t243) + (R<float>(view + 0x27c) * t299));
    const float t408 = ((R<float>(view + 0x270) * t240) + (R<float>(view + 0x278) * t296)) + ((R<float>(view + 0x274) * t244) + (R<float>(view + 0x27c) * t300));
    const float t409 = ((R<float>(view + 0x270) * t241) + (R<float>(view + 0x278) * t297)) + ((R<float>(view + 0x274) * t245) + (R<float>(view + 0x27c) * t301));
    const float t410 = ((R<float>(view + 0x280) * t238) + (R<float>(view + 0x288) * t294)) + ((R<float>(view + 0x284) * t242) + (R<float>(view + 0x28c) * t298));
    const float t411 = ((R<float>(view + 0x280) * t239) + (R<float>(view + 0x288) * t295)) + ((R<float>(view + 0x284) * t243) + (R<float>(view + 0x28c) * t299));
    const float t412 = ((R<float>(view + 0x280) * t240) + (R<float>(view + 0x288) * t296)) + ((R<float>(view + 0x284) * t244) + (R<float>(view + 0x28c) * t300));
    const float t413 = ((R<float>(view + 0x280) * t241) + (R<float>(view + 0x288) * t297)) + ((R<float>(view + 0x284) * t245) + (R<float>(view + 0x28c) * t301));
    const float t430 = (R<float>(light + 0xe0) * t351) + (R<float>(light + 0xd0) * t350);
    const float t431 = (R<float>(light + 0xe4) * t351) + (R<float>(light + 0xd4) * t350);
    const float t432 = (R<float>(light + 0xe8) * t351) + (R<float>(light + 0xd8) * t350);
    const float t433 = (R<float>(light + 0xec) * t351) + (R<float>(light + 0xdc) * t350);
    const float t434 = (R<float>(light + 0xe0) * t355) + (R<float>(light + 0xd0) * t354);
    const float t435 = (R<float>(light + 0xe4) * t355) + (R<float>(light + 0xd4) * t354);
    const float t436 = (R<float>(light + 0xe8) * t355) + (R<float>(light + 0xd8) * t354);
    const float t437 = (R<float>(light + 0xec) * t355) + (R<float>(light + 0xdc) * t354);
    const float t438 = R<float>(light + 0xf0) * t352;
    const float t439 = R<float>(light + 0xf4) * t352;
    const float t440 = R<float>(light + 0xf8) * t352;
    const float t441 = R<float>(light + 0xfc) * t352;
    const float t442 = R<float>(light + 0xf0) * t356;
    const float t443 = R<float>(light + 0xf4) * t356;
    const float t444 = R<float>(light + 0xf8) * t356;
    const float t445 = R<float>(light + 0xfc) * t356;
    const float t462 = ((R<float>(light + 0x100) * t353) + t438) + t430;
    const float t463 = ((R<float>(light + 0x104) * t353) + t439) + t431;
    const float t464 = ((R<float>(light + 0x108) * t353) + t440) + t432;
    const float t465 = ((R<float>(light + 0x10c) * t353) + t441) + t433;
    const float t466 = ((R<float>(light + 0x100) * t357) + t442) + t434;
    const float t467 = ((R<float>(light + 0x104) * t357) + t443) + t435;
    const float t468 = ((R<float>(light + 0x108) * t357) + t444) + t436;
    const float t469 = ((R<float>(light + 0x10c) * t357) + t445) + t437;
    const float t518 = ((t407 * R<float>(light + 0xe0)) + (t406 * R<float>(light + 0xd0))) + ((t408 * R<float>(light + 0xf0)) + (t409 * R<float>(light + 0x100)));
    const float t519 = ((t407 * R<float>(light + 0xe4)) + (t406 * R<float>(light + 0xd4))) + ((t408 * R<float>(light + 0xf4)) + (t409 * R<float>(light + 0x104)));
    const float t520 = ((t407 * R<float>(light + 0xe8)) + (t406 * R<float>(light + 0xd8))) + ((t408 * R<float>(light + 0xf8)) + (t409 * R<float>(light + 0x108)));
    const float t521 = ((t407 * R<float>(light + 0xec)) + (t406 * R<float>(light + 0xdc))) + ((t408 * R<float>(light + 0xfc)) + (t409 * R<float>(light + 0x10c)));
    const float t522 = ((t410 * R<float>(light + 0xd0)) + (t413 * R<float>(light + 0x100))) + ((t411 * R<float>(light + 0xe0)) + (t412 * R<float>(light + 0xf0)));
    const float t523 = ((t410 * R<float>(light + 0xd4)) + (t413 * R<float>(light + 0x104))) + ((t411 * R<float>(light + 0xe4)) + (t412 * R<float>(light + 0xf4)));
    const float t524 = ((t410 * R<float>(light + 0xd8)) + (t413 * R<float>(light + 0x108))) + ((t411 * R<float>(light + 0xe8)) + (t412 * R<float>(light + 0xf8)));
    const float t525 = ((t410 * R<float>(light + 0xdc)) + (t413 * R<float>(light + 0x10c))) + ((t411 * R<float>(light + 0xec)) + (t412 * R<float>(light + 0xfc)));
    const float t526 = 1.0f / static_cast<float>(static_cast<s64>(R<u32>(rd + 0x4118)));
    W<float>(dst + 0x00, t462);
    W<float>(dst + 0x04, t463);
    W<float>(dst + 0x08, t464);
    W<float>(dst + 0x0c, t465);
    W<float>(dst + 0x10, t466);
    W<float>(dst + 0x14, t467);
    W<float>(dst + 0x18, t468);
    W<float>(dst + 0x1c, t469);
    W<float>(dst + 0x20, t518);
    W<float>(dst + 0x24, t519);
    W<float>(dst + 0x28, t520);
    W<float>(dst + 0x2c, t521);
    W<float>(dst + 0x30, t522);
    W<float>(dst + 0x34, t523);
    W<float>(dst + 0x38, t524);
    W<float>(dst + 0x3c, t525);
    W<float>(dst + 0x40, static_cast<float>(static_cast<s64>(R<u32>(rd + 0x4118))));
    W<float>(dst + 0x44, t526);
    W<u32>(dst + 0x48, R<u32>(light + 0x8));
    W<u32>(dst + 0x4c, R<u32>(light + 0x4));
}
void LightMaskConstants(u64 rd, u64 light, u64 view) {
    LightMaskConstantsTo(rd, light, view, rd + 0x2dc0);
}
/// 0x01c6ed40: a shadowed spot light's mask into `mask` (its + 0x50 view, viewport + 0x84 x + 0x88) over `depth` for atlas slot `slot`
/// (render device + 0x41f0 + 0x10 * slot: the light view (+ 0x2c8 = the light), its first vertex + 0xc, its atlas index + 8). Unless
/// `from_volume`, the light's volume is first drawn into the depth's stencil (no colour target, depth-stencil + 0x3bf8, blend + 0x3ce0,
/// rasterizer + 0x3c70, the volume constants + 0x3ff8, triangles, vertex shader + 0x7a8, no pixel shader, 0x24 vertices). Then the
/// constants, and the mask: blend + 0x3ca8 [8 + slot] (0x02523a60), rasterizer + 0x3c48 (stencil 8) with `from_volume` else + 0x3c78
/// (stencil 1), cascade constants + 0x4018, sampler + 0x3d68, strip, vertex shader + 0x7b8, pixel shader + 0xbf8, SRVs = the depth view
/// and the atlas texture + 0x4188 [index], 4 vertices.
void ShadowedLightMask(u64 rd, u64 view, u64 mask, u64 depth, u64 depth_view, u32 slot, u32 from_volume) {
    const auto capture=[&](bool shade){
        if (from_volume==0 && Core::GeometryCapture::On()) {
            Core::Vkb::Graphics::FlushBatch();
            const auto target=R<u64>(mask+0x50);
            Core::GeometryCapture::MaskStep(view,target?R<u64>(target+0x10):0,depth?R<u64>(depth+0x10):0,slot,shade);
        }
    };
    const u64 entry = rd + 0x41f0 + (u64{slot} << 4);
    const u64 light = R<u64>(R<u64>(entry) + 0x2c8);
    Viewport(R<u64>(rd + 0x2d8), R<u32>(mask + 0x84), R<u32>(mask + 0x88));
    if (from_volume == 0) {
        const u64 ctx = R<u64>(rd + 0x2d8);
        std::memset(reinterpret_cast<void*>(ctx + 0x4484), 0, 0x44);
        W<u8>(ctx + 0x44c8, 1);
        W<u64>(ctx + 0x44d0, depth);
        W<u8>(ctx + 0x44d8, 1);
        DepthStencil(ctx, R<u64>(rd + 0x3bf8));
        Blend(R<u64>(rd + 0x2d8), R<u64>(rd + 0x3ce0), 0x02523a60);
        Rasterizer(R<u64>(rd + 0x2d8), R<u64>(rd + 0x3c70), 0);
        const u64 c = R<u64>(rd + 0x2d8);
        W<u64>(c + 0x70, R<u64>(rd + 0x3ff8));
        W<u32>(c + 0x170, 0x10);
        W<u32>(c + 0x1f0, 0);
        W<u64>(R<u64>(rd + 0x2d8) + 0x68, R<u64>(rd + 0x3d68));
        Topology(R<u64>(rd + 0x2d8), 4);
        VertexShader(R<u64>(rd + 0x2d8), R<u64>(rd + 0x7a8));
        PixelShader(R<u64>(rd + 0x2d8), 0);
        DrawAuto(R<u64>(rd + 0x2d8), 0x24, R<u32>(entry + 0xc));
        capture(false);
    }
    LightMaskConstants(rd, light, view);
    {
        const u64 c = R<u64>(rd + 0x2d8);
        ::Core::NativeDraw::UpdateSubresource(c, R<u64>(rd + 0x2e10), rd + 0x2dc0); // (C8 JS leaves: UpdateSubresource; the switch off: the virtual as before)
    }
    Targets(R<u64>(rd + 0x2d8), 1, R<u64>(mask + 0x50), depth);
    DepthStencil(R<u64>(rd + 0x2d8), R<u64>(rd + 0x3bf8));
    Blend(R<u64>(rd + 0x2d8), R<u64>(rd + 0x3ca8 + 8ull * (slot + 8)), 0x02523a60);
    if (from_volume != 0) {
        Rasterizer(R<u64>(rd + 0x2d8), R<u64>(rd + 0x3c48), 8);
    } else {
        Rasterizer(R<u64>(rd + 0x2d8), R<u64>(rd + 0x3c78), 1);
    }
    {
        const u64 c = R<u64>(rd + 0x2d8);
        W<u64>(c + 0x70, R<u64>(rd + 0x4018));
        W<u32>(c + 0x170, 0x10);
        W<u32>(c + 0x1f0, 0);
    }
    W<u64>(R<u64>(rd + 0x2d8) + 0x68, R<u64>(rd + 0x3d68));
    Topology(R<u64>(rd + 0x2d8), 5);
    VertexShader(R<u64>(rd + 0x2d8), R<u64>(rd + 0x7b8));
    PixelShader(R<u64>(rd + 0x2d8), R<u64>(rd + 0xbf8));
    const u64 ctx = R<u64>(rd + 0x2d8);
    W<u64>(ctx + 0x980, depth_view);
    W<u64>(ctx + 0x988, R<u64>(rd + 0x4188 + 8ull * R<u32>(entry + 8)));
    DrawAuto(R<u64>(rd + 0x2d8), 4, 0);
    capture(true);
    ClearSrvs(R<u64>(rd + 0x2d8));
}


// ----- C8c stage 5: the shadowed light mask through the typed backend entry -----
// native plan/c8/c8c-decalbox-contract.md (sections 3 and 6, E1 .. E11) and c8c-spotlight-contract.md section 5.2. Off unless TLG_C8_MODE selects the light_mask family
// (TLG_C8_PASSES=light_mask, or all). One pass instance is one call of 0x01c6ed40 on the render thread (S11: the stencil mark and the shade; S18b: the shade only).
// At the call's entry, before any side effect, its draws are described from stable inputs (the slot table entry, the light, the view, the device's fixed objects) and
// the context words the call inherits (the shader resource, sampler and constant buffer slots of both stages, target 7); the light constants go into owned bytes.
//   verify:   ShadowedLightMask (A5b, live) runs under the reference sink; then each candidate draw is described (DescribeNative), and the candidate's end boundary runs
//             dry over a copy of the context taken before the call; both records (draws and boundary entries) go to the checker under one PassIdentity. Outcheck: on
//             sampled calls the native draws are made again after the original into the same targets (the mask and the depth stencil) and the outputs compared.
//   pilot:    CanDrawNative for every draw, C8LightMaskBegin (the pending Map, the targets' usage), DrawNative in order, C8LightMaskEnd (the boundary, live).
// The boundary replays what ShadowedLightMask leaves (E1 .. E5, E8, E9) without its draws: the same context writes in the same order, and each draw's capture-side
// context effects (Core::NativeDraw::DrawContextEffects: the instance count, the first vertex words, the counters + 0x30 / + 0x38, the last-use stamps including the
// input layout and the vertex buffers). E6 / E7: the call's constants to renderDev + 0x2dc0 and one UpdateSubresource of renderDev + 0x2e10 from them, at the place the
// call makes it (the counted adapter), so that the forward prologue and the later readers of the buffer see what they see today. E10: FlushPendingMaps before the first
// native draw. E11: renderDev + 0x10 / + 0x14 are not written (verify compares their change).
// Not taken native (whole call on the A5b path, counted by reason): TLG_PASS_LOOPS_OFF / _VERIFY for light_mask, an A5b dry run or context trace on this thread, a
// missing light or atlas slot, a fetch shader the engine has not made yet, a constant buffer of an unexpected size, a fixed state the backend has none for.
namespace G = Core::Vkb::Graphics;

struct LmCall {
    u64 rd{}, view{}, mask{}, depth{}, depth_view{};
    u32 slot{}, from_volume{};
};

/// The description of one call (thread-local, capacities reused)
struct C8LightMask {
    std::array<G::DrawDesc, 2> draws{}; // [0, count): the stencil mark (S11 only), then the shade
    u32 count{0};
    std::array<u8, 0x50> cb{};          // the call's light constants: renderDev + 0x2dc0 after the call (E6)
    std::vector<u8> upload;             // what the call's UpdateSubresource sends to renderDev + 0x2e10 (the constants, then device bytes when the buffer is larger)
    std::vector<u8> prior;              // that buffer's bytes before the call (the mark draw reads them)
};
thread_local C8LightMask t_c8_lm;

struct C8LmStats {
    std::atomic<u64> seq{0};
    std::atomic<bool> disabled{false}; // a native draw failed after the first was issued: the family stays on the A5b path until restart
    std::atomic<u64> built{0}, built_draws{0}, native_calls{0}, native_draws{0}, submit_failed{0}, adapter_update{0};
    std::atomic<u64> ref_draws{0}, ref_records{0}, described{0}, describe_refused{0}, variant_missing{0}, unresolved{0};
    std::atomic<u64> oc_seen{0}, oc_sampled{0}, oc_native_calls{0}, oc_native_draws{0};
    std::array<std::atomic<u64>, 2> calls{}, native{}; // by coverage kind: 0 S11 (mark and shade), 1 S18b (shade)
};
C8LmStats& LM() {
    static C8LmStats s;
    return s;
}

G::ObjectRef LmRef(u64 object) {
    if (object == 0) {
        return {};
    }
    return {.object = object, .id = R<u64>(object + 0x10), .pointer_gen = Core::Vkb::ObjectPointerGen(object)};
}
u32 LmFloatBits(u32 value) { // (Viewport's conversion: the integer as a float)
    const float f = static_cast<float>(static_cast<s64>(value));
    u32 bits = 0;
    std::memcpy(&bits, &f, 4);
    return bits;
}
const char* LmWhyName(G::NativeWhy why) {
    static constexpr const char* names[] = {"vkb_not_ready",    "vkb_kind",        "vkb_no_fixed",   "vkb_variant_missing", "vkb_flat_stage",  "vkb_record_stage",
                                            "vkb_attributes",   "vkb_slot_missing", "vkb_unsupported", "vkb_hand_over",      "vkb_object_stale", "vkb_fetch_missing",
                                            "vkb_flat_slot_missing", "vkb_flat_input"};
    const u32 i = static_cast<u32>(why);
    return i < std::size(names) ? names[i] : "vkb_refused";
}

/// The call as draws (no side effect). False: `why` (static storage).
bool C8LightMaskDescribe(const LmCall& a, u64 ctx, C8LightMask& out, const char*& why) {
    const auto fail = [&](const char* reason) {
        why = reason;
        return false;
    };
    out.count = 0;
    const u64 rd = a.rd;
    const u64 entry = rd + 0x41f0 + (u64{a.slot} << 4);
    const u64 light_view = R<u64>(entry);
    const u64 light = light_view != 0 ? R<u64>(light_view + 0x2c8) : 0;
    const u32 atlas = R<u32>(entry + 8);
    if (light == 0 || atlas >= 4 || a.mask == 0 || a.depth == 0) {
        return fail(Core::C8::Reason::UnsupportedResource);
    }
    const u64 atlas_srv = R<u64>(rd + 0x4188 + 8ull * atlas), rtv = R<u64>(a.mask + 0x50);
    if (atlas_srv == 0 || rtv == 0) {
        return fail(Core::C8::Reason::UnsupportedResource);
    }
    // The backend draws vertex plus pixel pipelines only (DrawImplBody's special refusal)
    if (R<u64>(ctx + 0x4680) != 0 || R<u64>(ctx + 0x4688) != 0 || R<u32>(ctx + 0x130c8) == 0x200) {
        return fail("special_stage");
    }
    const u64 layout = R<u64>(rd + 0x3d68);
    const u64 vs_mark = R<u64>(rd + 0x7a8), vs_shade = R<u64>(rd + 0x7b8), ps_shade = R<u64>(rd + 0xbf8);
    for (const u64 vs : {a.from_volume == 0 ? vs_mark : vs_shade, vs_shade}) {
        if (vs == 0 || R<u64>(vs + 0x420) != 0) {
            return fail("special_stage");
        }
    }
    if (layout == 0) {
        return fail(Core::C8::Reason::UnsupportedState);
    }
    // The fetch shaders: the engine makes one at the first captured draw of a (vertex shader, input layout) pair; until then the call stays on the A5b path
    const u64 fetch_mark = Core::NativeDraw::FetchObjectFor(layout, vs_mark), fetch_shade = Core::NativeDraw::FetchObjectFor(layout, vs_shade);
    if ((a.from_volume == 0 && fetch_mark == 0) || fetch_shade == 0) {
        return fail("fetch_missing");
    }
    // The constant buffer the call updates (renderDev + 0x2e10) and what the update sends: UpdateSubresource with no box copies the buffer's whole size from + 0x2dc0
    const u64 cbo = R<u64>(rd + 0x2e10);
    const u32 n = cbo != 0 ? R<u32>(cbo + 0x180) : 0;
    if (n == 0 || n > 0x400) {
        return fail("constant_buffer_size");
    }
    LightMaskConstantsTo(rd, light, a.view, reinterpret_cast<u64>(out.cb.data()));
    out.upload.resize(n);
    std::memcpy(out.upload.data(), out.cb.data(), std::min<u32>(n, 0x50));
    if (n > 0x50) {
        std::memcpy(out.upload.data() + 0x50, reinterpret_cast<const void*>(rd + 0x2dc0 + 0x50), n - 0x50);
    }
    const u64 prior_address = static_cast<u64>(R<u32>(cbo + 0x60)) | static_cast<u64>(R<u32>(cbo + 0x64) & 0xffu) << 32; // (where the engine renamed it: its V#)
    out.prior.clear();
    if (prior_address != 0) {
        out.prior.assign(reinterpret_cast<const u8*>(prior_address), reinterpret_cast<const u8*>(prior_address) + n);
    }

    // The inherited snapshot: the slots the call reads and does not write
    std::array<std::array<u64, 128>, 2> srv{};
    std::array<std::array<u64, 16>, 2> sampler{}, cbs{};
    for (u32 s = 0; s < 2; ++s) {
        for (u32 i = 0; i < 128; ++i) {
            srv[s][i] = R<u64>(ctx + 0x580 + s * 0x400 + i * 8);
        }
        for (u32 i = 0; i < 16; ++i) {
            sampler[s][i] = R<u64>(ctx + 0x1d80 + s * 0x80 + i * 8);
            cbs[s][i] = R<u64>(ctx + 0x280 + s * 0x80 + i * 8);
        }
    }
    const u64 target7 = R<u64>(ctx + 0x130e0);
    const std::array<u32, 6> viewport = {0, 0, LmFloatBits(R<u32>(a.mask + 0x84)), LmFloatBits(R<u32>(a.mask + 0x88)), 0, 0x3f800000u};
    std::array<u32, 4> factors{};
    for (u32 i = 0; i < 4; ++i) {
        factors[i] = R<u32>(Global(0x02523a60) + i * 4);
    }
    // The slots of one draw, sorted by (stage, kind, slot). `stages`: 1 the vertex stage only (no pixel shader), 2 both. The shade's pixel slots 0 / 1 are the call's
    // (the depth view, the atlas slot). Every constant buffer slot is named: the one holding renderDev + 0x2e10 as owned bytes (`owned`: the draw's constants), the
    // others as the engine's buffers (not updated by the call).
    const auto add_slots = [&](G::DrawDesc& d, u32 stages, bool shade, bool owned) {
        for (u8 s = 0; s < stages; ++s) {
            for (u32 i = 0; i < 128; ++i) {
                u64 object = srv[s][i];
                if (shade && s == 1 && i < 2) {
                    object = i == 0 ? a.depth_view : atlas_srv;
                }
                if (object != 0) {
                    d.slots.push_back({.stage = s, .kind = 1, .slot = static_cast<u8>(i), .object = LmRef(object)});
                }
            }
            for (u32 i = 0; i < 16; ++i) {
                if (sampler[s][i] != 0) {
                    d.slots.push_back({.stage = s, .kind = 2, .slot = static_cast<u8>(i), .object = LmRef(sampler[s][i])});
                }
            }
            for (u32 i = 0; i < 16; ++i) {
                G::SlotBinding b{.stage = s, .kind = 3, .slot = static_cast<u8>(i)};
                if (cbs[s][i] == cbo && owned) {
                    b.cb.kind = G::ConstRange::Kind::Owned;
                    b.cb.offset = 0;
                    b.cb.size = n;
                } else if (cbs[s][i] != 0) {
                    b.cb.kind = G::ConstRange::Kind::Engine;
                    b.cb.buffer = LmRef(cbs[s][i]);
                }
                d.slots.push_back(b);
            }
        }
    };
    Core::NativeDraw::FixedInputs in;
    in.raster = R<u64>(rd + 0x3bf8);
    in.dsv = a.depth;
    in.target7 = target7 != 0;
    in.blend_factor = factors;
    in.viewport = viewport;
    if (a.from_volume == 0) { // the stencil mark: the light's frustum volume (36 vertices from its first vertex), no pixel shader, no colour target
        G::DrawDesc& d = out.draws[out.count++];
        d.Clear();
        d.kind = 1;
        d.count = 0x24;
        d.first = R<u32>(entry + 0xc);
        d.instances = 1;
        d.vs = LmRef(vs_mark);
        d.input_layout = layout;
        d.fetch = fetch_mark;
        d.vertex[0] = {.slot = 0, .buffer = LmRef(R<u64>(rd + 0x3ff8)), .stride = 0x10, .offset = 0};
        d.vertex_count = 1;
        in.blend = R<u64>(rd + 0x3ce0);
        in.depth_stencil = R<u64>(rd + 0x3c70);
        in.ps = 0;
        in.topology = 4;
        in.stencil_ref = 0;
        d.fixed = Core::NativeDraw::FixedStateFrom(in, &d.fixed_key);
        if (d.fixed == nullptr) {
            return fail("fixed_state_null");
        }
        d.rtv_count = 0;
        d.rtv[7] = LmRef(target7);
        d.dsv = LmRef(a.depth);
        add_slots(d, 1, false, !out.prior.empty());
        d.constants.assign(out.prior.begin(), out.prior.end());
    }
    {
        G::DrawDesc& d = out.draws[out.count++];
        d.Clear();
        d.kind = 1;
        d.count = 4;
        d.first = 0;
        d.instances = 1;
        d.vs = LmRef(vs_shade);
        d.ps = LmRef(ps_shade);
        d.input_layout = layout;
        d.fetch = fetch_shade;
        d.vertex[0] = {.slot = 0, .buffer = LmRef(R<u64>(rd + 0x4018)), .stride = 0x10, .offset = 0};
        d.vertex_count = 1;
        in.blend = R<u64>(rd + 0x3ca8 + 8ull * (a.slot + 8));
        in.depth_stencil = R<u64>(rd + (a.from_volume != 0 ? 0x3c48 : 0x3c78));
        in.ps = ps_shade;
        in.topology = 5;
        in.stencil_ref = a.from_volume != 0 ? 8 : 1;
        d.fixed = Core::NativeDraw::FixedStateFrom(in, &d.fixed_key);
        if (d.fixed == nullptr) {
            return fail("fixed_state_null");
        }
        d.rtv_count = 1;
        d.rtv[0] = LmRef(rtv);
        d.rtv[7] = LmRef(target7);
        d.dsv = LmRef(a.depth);
        add_slots(d, 2, true, true);
        d.constants.assign(out.upload.begin(), out.upload.end());
    }
    LM().built.fetch_add(1, std::memory_order_relaxed);
    LM().built_draws.fetch_add(out.count, std::memory_order_relaxed);
    return true;
}

/// The boundary before the first native draw: this thread's pending Map (E10: the mark reads the frustum volumes A4c wrote with WRITE_DISCARD), and the usage flags
/// and last-use stamps of each draw's targets (what the captured draw's first use of a target set applies; idempotent)
void C8LightMaskBegin(u64 ctx, const C8LightMask& lm) {
    Core::NativeDraw::FlushPendingMaps();
    const u32 stamp = R<u32>(ctx + 0x47ac);
    for (u32 i = 0; i < lm.count; ++i) {
        const G::DrawDesc& d = lm.draws[i];
        std::array<u64, 7> views{};
        for (u32 k = 0; k < d.rtv_count && k < 7; ++k) {
            views[k] = d.rtv[k].object;
        }
        Core::NativeDraw::TargetSideEffects(d.rtv_count, views.data(), d.dsv.object, stamp);
    }
}

/// What C8LightMaskEnd does outside the context words: written when live, only reported when dry
struct C8LmBoundary {
    std::vector<u64> stamped; // every object a draw's context effects stamp, in order (repeats included)
    u32 stamp{0};             // the stamp they get (ctx + 0x47ac)
};

/// The boundary after the native draws (E1 .. E9): ShadowedLightMask's context writes in its order, with each DrawAuto replaced by the context effects of a captured
/// draw. `c`: the device context (live) or a private copy of it taken before the call (dry, verify). Dry: no reference count moves, no engine object is stamped, the
/// device bytes and the UpdateSubresource are not made (the caller compares them from `lm`).
void C8LightMaskEnd(const LmCall& a, const C8LightMask& lm, u64 c, bool dry, C8LmBoundary& out) {
    const u64 rd = a.rd;
    const u64 entry = rd + 0x41f0 + (u64{a.slot} << 4);
    out.stamped.clear();
    const auto shader = [&](u32 offset, u64 object, u8 bit) {
        if (!dry) {
            SetCounted(c + offset, object, c + 0x46a0, bit);
        } else if (R<u64>(c + offset) != object) {
            W<u64>(c + offset, object);
            W<u8>(c + 0x46a0, R<u8>(c + 0x46a0) | bit);
        }
    };
    const auto draw_effects = [&](u32 count, u32 first) { Core::NativeDraw::DrawContextEffects(c, 1, count, first, 0, !dry, &out.stamped); };
    Viewport(c, R<u32>(a.mask + 0x84), R<u32>(a.mask + 0x88));
    if (a.from_volume == 0) {
        std::memset(reinterpret_cast<void*>(c + 0x4484), 0, 0x44);
        W<u8>(c + 0x44c8, 1);
        W<u64>(c + 0x44d0, a.depth);
        W<u8>(c + 0x44d8, 1);
        DepthStencil(c, R<u64>(rd + 0x3bf8));
        Blend(c, R<u64>(rd + 0x3ce0), 0x02523a60);
        Rasterizer(c, R<u64>(rd + 0x3c70), 0);
        W<u64>(c + 0x70, R<u64>(rd + 0x3ff8));
        W<u32>(c + 0x170, 0x10);
        W<u32>(c + 0x1f0, 0);
        W<u64>(c + 0x68, R<u64>(rd + 0x3d68));
        Topology(c, 4);
        shader(0x4698, R<u64>(rd + 0x7a8), 1);
        shader(0x4690, 0, 2);
        draw_effects(0x24, R<u32>(entry + 0xc));
    }
    if (!dry) { // E6 / E7 (adapter): the constants where the forward prologue reads them, and the buffer updated from them as the call leaves it
        std::memcpy(reinterpret_cast<void*>(rd + 0x2dc0), lm.cb.data(), 0x50);
        ::Core::NativeDraw::UpdateSubresource(c, R<u64>(rd + 0x2e10), rd + 0x2dc0); // (C8 JS leaves: UpdateSubresource; the switch off: the virtual as before)
        LM().adapter_update.fetch_add(1, std::memory_order_relaxed);
        Core::C8::NoteAdapter(Core::C8::Pass::LightMask, Core::C8::AdapterKind::UpdateSubresource);
    }
    Targets(c, 1, R<u64>(a.mask + 0x50), a.depth);
    DepthStencil(c, R<u64>(rd + 0x3bf8));
    Blend(c, R<u64>(rd + 0x3ca8 + 8ull * (a.slot + 8)), 0x02523a60);
    if (a.from_volume != 0) {
        Rasterizer(c, R<u64>(rd + 0x3c48), 8);
    } else {
        Rasterizer(c, R<u64>(rd + 0x3c78), 1);
    }
    W<u64>(c + 0x70, R<u64>(rd + 0x4018));
    W<u32>(c + 0x170, 0x10);
    W<u32>(c + 0x1f0, 0);
    W<u64>(c + 0x68, R<u64>(rd + 0x3d68));
    Topology(c, 5);
    shader(0x4698, R<u64>(rd + 0x7b8), 1);
    shader(0x4690, R<u64>(rd + 0xbf8), 2);
    W<u64>(c + 0x980, a.depth_view);
    W<u64>(c + 0x988, R<u64>(rd + 0x4188 + 8ull * R<u32>(entry + 8)));
    draw_effects(4, 0);
    ClearSrvs(c);
    out.stamp = R<u32>(c + 0x47ac);
}

/// The boundary entries of one side, in a fixed order: each word's tag in the high half (context offset; | LmTagDevice for a render device word; | LmTagSpecial for a
/// table hash or a stamp), the low 32 bits of a hash of its bytes (the value itself for 4 bytes or less)
struct LmWord {
    u32 offset, size;
};
constexpr std::array<LmWord, 36> LmBoundaryWords = {{
    {0x44e8, 4},   {0x44ec, 0x18}, {0x466c, 1}, {0x4484, 4}, {0x4488, 0x40}, {0x44c8, 1}, {0x44d0, 8}, {0x44d8, 1}, {0x46c8, 8}, {0x46d8, 1},
    {0x46f0, 8},   {0x46f8, 0x10}, {0x4708, 4}, {0x470c, 1}, {0x46e0, 8},    {0x46e8, 4}, {0x46ec, 1}, {0x68, 8},    {0x70, 8},    {0x170, 4},
    {0x1f0, 4},    {0x4480, 4},    {0x447c, 1}, {0x4698, 8}, {0x4690, 8},    {0x46a0, 1}, {0x4724, 4}, {0x479c, 4}, {0x47a0, 4}, {0x4734, 4},
    {0x476c, 4},   {0x4750, 4},    {0x4788, 4}, {0x30, 4},   {0x38, 4},      {0x130e0, 8},
}};
constexpr u32 LmTagDevice = 0x80000000u, LmTagSpecial = 0x40000000u;
Core::C8::SideEffect LmEffect(u32 tag, const void* bytes, u32 size) {
    u32 low = 0;
    if (size <= 4) {
        std::memcpy(&low, bytes, size);
    } else {
        low = static_cast<u32>(Core::C8::Hash64(bytes, size));
    }
    return {Core::C8::Effect::Other, (u64{tag} << 32) | low};
}
/// `words`: the context after the call; `device_cb`: renderDev + 0x2dc0's 0x50 bytes after it (E6); `rd10_add` / `rd14_add`: the device counters' change (E11);
/// `buffer_hash`: the bytes renderDev + 0x2e10 reads after the call (E7); `stamped` (distinct) and `stamp_of(i)`: each object's last-use stamp after the call (E9)
template <class StampOf>
void LmEffects(const u8* words, const u8* device_cb, s32 rd10_add, s32 rd14_add, u64 buffer_hash, const std::vector<u64>& stamped, StampOf&& stamp_of,
               std::vector<Core::C8::SideEffect>& out) {
    out.clear();
    for (const LmWord& w : LmBoundaryWords) {
        out.push_back(LmEffect(w.offset, words + w.offset, w.size));
    }
    out.push_back(LmEffect(LmTagSpecial | 0x580, words + 0x580, 0x800)); // E8: both stages' shader resource tables
    out.push_back(LmEffect(LmTagSpecial | 0x280, words + 0x280, 0x100)); // (unwritten: the constant buffer and sampler slots)
    out.push_back(LmEffect(LmTagSpecial | 0x1d80, words + 0x1d80, 0x100));
    out.push_back(LmEffect(LmTagDevice | 0x2dc0, device_cb, 0x50));
    out.push_back(LmEffect(LmTagDevice | 0x10, &rd10_add, 4));
    out.push_back(LmEffect(LmTagDevice | 0x14, &rd14_add, 4));
    out.push_back(LmEffect(LmTagSpecial | 0x2e10, &buffer_hash, 8));
    for (u32 i = 0; i < stamped.size(); ++i) {
        const u32 stamp = stamp_of(i);
        out.push_back(LmEffect(LmTagSpecial | 0x2c0000 | i, &stamp, 4));
    }
}
/// The bytes the buffer at renderDev + 0x2e10 holds now (where the engine renamed it), hashed; 0: none
u64 LmBufferHash(u64 rd) {
    const u64 cbo = R<u64>(rd + 0x2e10);
    if (cbo == 0) {
        return 0;
    }
    const u64 address = static_cast<u64>(R<u32>(cbo + 0x60)) | static_cast<u64>(R<u32>(cbo + 0x64) & 0xffu) << 32;
    const u32 n = R<u32>(cbo + 0x180);
    return address != 0 && n != 0 && n <= 0x400 ? Core::C8::Hash64(reinterpret_cast<const void*>(address), n) : 0;
}

enum class LmResult : u8 { Refused, Executed, Failed };
constexpr u64 LightMaskSite = 0x01c6ed40; // (the function the draws replace: both of its DrawAuto calls)

/// Pilot. Refused (`why` set): a draw the backend would not take, found before any was issued (Begin may have run: idempotent, and the A5b path does the same).
/// Executed: every draw issued and the end boundary applied. Failed: the backend dropped or refused a draw after the first was issued: the rest are not issued, the
/// end boundary is applied for the whole call and the family is switched off.
LmResult C8LightMaskPilot(const LmCall& a, u64 ctx, const C8LightMask& lm, const char*& why, u32& emitted) {
    emitted = 0;
    for (u32 i = 0; i < lm.count; ++i) {
        G::NativeWhy w{};
        if (!G::CanDrawNative(lm.draws[i], &w)) {
            why = LmWhyName(w);
            return LmResult::Refused;
        }
    }
    const u64 captured_before = Core::NativeDraw::ThreadCapturedDraws(); // capture-hook leak gate
    C8LightMaskBegin(ctx, lm);
    const G::Site site{.ghidra = LightMaskSite, .family = static_cast<u8>(Core::C8::Pass::LightMask)};
    bool failed = false;
    for (u32 i = 0; i < lm.count; ++i) {
        if (!G::DrawNative(lm.draws[i], site)) {
            if (emitted == 0) {
                G::NativeWhy w{};
                why = G::CanDrawNative(lm.draws[i], &w) ? "vkb_refused_at_draw" : LmWhyName(w);
                return LmResult::Refused;
            }
            failed = true;
            break;
        }
        ++emitted;
        if (G::LastDrawResult().outcome == G::DrawOutcome::Dropped) { // accepted, then dropped while resolved (graphics.native.submit_failed_by has the reason)
            failed = true;
            break;
        }
    }
    C8LmBoundary boundary;
    C8LightMaskEnd(a, lm, ctx, false, boundary);
    if (const u64 leaked = Core::NativeDraw::ThreadCapturedDraws() - captured_before; leaked != 0) {
        Core::C8::NoteLegacy(Core::C8::Pass::LightMask, Core::C8::LegacyKind::Recapture, leaked, Core::C8::LegacyScope::NativeInstance);
    }
    LM().native_draws.fetch_add(emitted, std::memory_order_relaxed);
    if (failed) {
        LM().submit_failed.fetch_add(1, std::memory_order_relaxed);
        LM().disabled.store(true, std::memory_order_relaxed);
        return LmResult::Failed;
    }
    LM().native_calls.fetch_add(1, std::memory_order_relaxed);
    return LmResult::Executed;
}

/// Outcheck sampling (the decal family's switches: TLG_C8_OUTCHECK_EVERY, default 32, after the first 8; TLG_C8_OUTCHECK_CONTROL 1 / 2 / 3 on every 4th sampled call)
struct LmOutcheckConfig {
    u64 every{32};
    bool control{false};
    char control_kind{'1'}; ///< 1: flip the shade's owned constant byte 0; 2: no native draw; 3: leave out draw count / 2
};
const LmOutcheckConfig& LmOC() {
    static const LmOutcheckConfig cfg = [] {
        LmOutcheckConfig c;
        if (const char* e = std::getenv("TLG_C8_OUTCHECK_EVERY"); e != nullptr && e[0] != 0) {
            c.every = std::max<u64>(std::strtoull(e, nullptr, 10), 1);
        }
        const char* k = std::getenv("TLG_C8_OUTCHECK_CONTROL");
        c.control = k != nullptr && (k[0] == '1' || k[0] == '2' || k[0] == '3');
        c.control_kind = c.control ? k[0] : '1';
        Core::C8::SetOutcheckReport(&Core::Vkb::Stream::Outcheck::Report);
        return c;
    }();
    return cfg;
}
/// Outcheck, before the original call of a sampled verify instance: the native call must be possible as a whole; its targets (the mask's view, and the depth stencil
/// view when a draw may write it: the mark writes stencil) are saved. Null: not checked.
Core::Vkb::Stream::Outcheck::Check* C8LmOutcheckBegin(const C8LightMask& lm, const Core::C8::PassIdentity& id, bool& control) {
    namespace O = Core::Vkb::Stream::Outcheck;
    const LmOutcheckConfig& cfg = LmOC();
    const u64 seen = LM().oc_seen.fetch_add(1, std::memory_order_relaxed);
    if (seen >= 8 && seen % cfg.every != 0) {
        return nullptr;
    }
    for (u32 i = 0; i < lm.count; ++i) {
        G::NativeWhy w{};
        if (!G::CanDrawNative(lm.draws[i], &w)) {
            O::Skip(LmWhyName(w));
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
    for (u32 i = 0; i < lm.count; ++i) {
        const G::DrawDesc& d = lm.draws[i];
        for (u32 cb = 0; cb < 8 && n < 8; ++cb) {
            if (cb < d.rtv_count || cb == 7) {
                add(d.rtv[cb], false);
            }
        }
        depth_written = depth_written || (d.fixed != nullptr && G::WritesDepthStencil(*d.fixed));
    }
    if (depth_written) {
        add(lm.draws[0].dsv, true);
    }
    const u64 k = LM().oc_sampled.fetch_add(1, std::memory_order_relaxed);
    control = cfg.control && k % 4 == 3;
    const O::Meta meta{.frame = Core::DebugServer::PresentCount(), .view = id.view, .seq = id.frame, .control = control};
    const char* why = nullptr;
    return O::Begin(std::span<const O::Target>{targets.data(), n}, meta, why);
}
/// Outcheck, after the original call: its output to R and the saved targets back; the native draws (no Begin / End: the original applied the boundary, and DrawNative
/// writes no context word); their output to N
void C8LmOutcheckNative(C8LightMask& lm, Core::Vkb::Stream::Outcheck::Check* check, bool control) {
    namespace O = Core::Vkb::Stream::Outcheck;
    O::Reference(check);
    std::vector<u8>& flip = lm.draws[lm.count - 1].constants;
    const char kind = LmOC().control_kind;
    const bool flipped = control && kind == '1' && !flip.empty();
    const u32 skip_from = control && kind == '2' ? 0u : control && kind == '3' ? lm.count / 2 : ~0u;
    const u32 skip_to = control && kind == '2' ? lm.count : control && kind == '3' ? lm.count / 2 + 1 : 0u;
    if (flipped) {
        flip[0] ^= 0x01;
    }
    const G::Site site{.ghidra = LightMaskSite, .family = static_cast<u8>(Core::C8::Pass::LightMask)};
    u32 emitted = 0;
    bool failed = false;
    for (u32 i = 0; i < lm.count; ++i) {
        if (i >= skip_from && i < skip_to) {
            continue;
        }
        if (!G::DrawNative(lm.draws[i], site) || G::LastDrawResult().outcome == G::DrawOutcome::Dropped) {
            failed = true;
            break;
        }
        ++emitted;
    }
    if (flipped) {
        flip[0] ^= 0x01; // (DrawNative copied the bytes: the description is the verify candidate's again)
    }
    LM().oc_native_draws.fetch_add(emitted, std::memory_order_relaxed);
    if (failed) {
        O::Abort(check, emitted == 0 ? "native_refused_at_draw" : "native_failed");
        return;
    }
    LM().oc_native_calls.fetch_add(1, std::memory_order_relaxed);
    O::Finish(check);
}

/// Verify: the reference call (A5b, live) under the reference sink, then the candidate's records and boundary, both to the checker. True: every candidate draw was
/// described. `legacy`: runs the A5b call (returns the hook's value into `result`).
template <class Legacy>
bool C8LightMaskVerify(const LmCall& a, u64 ctx, C8LightMask& lm, u32 kind, Legacy&& legacy, u64& result) {
    C8LmStats& c = LM();
    const Core::C8::PassIdentity id{.pass = Core::C8::Pass::LightMask,
                                    .image = 0,
                                    .epoch = 0,
                                    .frame = c.seq.fetch_add(1, std::memory_order_relaxed),
                                    .view = a.slot,
                                    .pass_index = kind};
    Core::C8::PassRecord ref;
    ref.id = id;
    bool oc_control = false;
    Core::Vkb::Stream::Outcheck::Check* const oc = Core::C8::OutcheckOn(Core::C8::Pass::LightMask) ? C8LmOutcheckBegin(lm, id, oc_control) : nullptr;
    thread_local std::vector<u8> before; // the context before the call (the dry boundary's target)
    constexpr size_t CopyBytes = 0x13100;
    before.resize(CopyBytes);
    std::memcpy(before.data(), reinterpret_cast<const void*>(ctx), CopyBytes);
    const s32 rd10_before = R<s32>(a.rd + 0x10), rd14_before = R<s32>(a.rd + 0x14);
    const u64 captured_before = Core::NativeDraw::ThreadCapturedDraws();
    {
        struct SinkScope {
            explicit SinkScope(Core::C8::PassRecord* r) { G::SetReferenceSink(r); }
            ~SinkScope() { G::SetReferenceSink(nullptr); }
        } sink_scope{&ref};
        result = legacy();
    }
    const u64 captured = Core::NativeDraw::ThreadCapturedDraws() - captured_before;
    c.ref_draws.fetch_add(captured, std::memory_order_relaxed);
    c.ref_records.fetch_add(ref.draws.size(), std::memory_order_relaxed);
    Core::C8::Count(Core::C8::Pass::LightMask, Core::C8::Counter::DrawsReference, captured);
    Core::C8::NoteLegacy(Core::C8::Pass::LightMask, Core::C8::LegacyKind::CtxWrite, 1, Core::C8::LegacyScope::Reference);
    Core::C8::NoteLegacy(Core::C8::Pass::LightMask, Core::C8::LegacyKind::UpdateSubresource, 1, Core::C8::LegacyScope::Reference);
    if (oc != nullptr) {
        C8LmOutcheckNative(lm, oc, oc_control);
    }
    // The boundary entries. Candidate: C8LightMaskEnd dry over the copy. Reference: what the call left.
    Core::C8::PassRecord cand;
    cand.id = id;
    {
        C8LmBoundary dev;
        C8LightMaskEnd(a, lm, reinterpret_cast<u64>(before.data()), true, dev);
        std::vector<u64> distinct;
        for (const u64 o : dev.stamped) {
            if (std::find(distinct.begin(), distinct.end(), o) == distinct.end()) {
                distinct.push_back(o);
            }
        }
        const G::DrawDesc& shade = lm.draws[lm.count - 1];
        const u64 upload_hash = Core::C8::Hash64(shade.constants.data(), shade.constants.size());
        LmEffects(before.data(), lm.cb.data(), 0, 0, upload_hash, distinct, [&](u32) { return dev.stamp; }, cand.effects);
        LmEffects(reinterpret_cast<const u8*>(ctx), reinterpret_cast<const u8*>(a.rd + 0x2dc0), R<s32>(a.rd + 0x10) - rd10_before, R<s32>(a.rd + 0x14) - rd14_before,
                  LmBufferHash(a.rd), distinct, [&](u32 i) { return R<u32>(distinct[i] + 0x2c); }, ref.effects);
    }
    // The draws: the candidate's described now (after the reference made any variant the backend lacked), in order. A candidate draw refused as VariantMissing
    // stands as a placeholder (no program keys: a mismatch, the key differs from the reference's); any other refusal leaves the pair unresolved.
    bool unresolved = captured != ref.draws.size(), described_all = true;
    thread_local Core::C8::DrawRecord described;
    for (u32 i = 0; i < lm.count; ++i) {
        const G::DrawDesc& d = lm.draws[i];
        described = Core::C8::DrawRecord{};
        if (G::DescribeNative(d, described)) {
            c.described.fetch_add(1, std::memory_order_relaxed);
        } else {
            c.describe_refused.fetch_add(1, std::memory_order_relaxed);
            described_all = false;
            G::NativeWhy w{};
            if (G::CanDrawNative(d, &w) || w != G::NativeWhy::VariantMissing) {
                unresolved = true;
                continue;
            }
            described = Core::C8::DrawRecord{};
            const std::array<u32, 8> words = {d.kind, d.count, d.first, 0u, d.instances, d.rtv_count, 0xffffffffu, 0xffffffffu};
            described.SetState(words.data(), static_cast<u32>(words.size()));
            described.args = {d.count, d.instances, d.first};
            c.variant_missing.fetch_add(1, std::memory_order_relaxed);
        }
        Core::C8::DrawRecord& r = cand.draws.emplace_back(described);
        r.epoch = id.epoch, r.frame = id.frame, r.view = id.view, r.pass_index = id.pass_index;
        r.ordinal = static_cast<u32>(cand.draws.size() - 1);
    }
    if (unresolved) {
        c.unresolved.fetch_add(1, std::memory_order_relaxed);
    }
    ref.unresolved = ref.unresolved || unresolved;
    cand.unresolved = ref.unresolved;
    Core::C8::Submit(Core::C8::Side::Reference, std::move(ref));
    Core::C8::Submit(Core::C8::Side::Candidate, std::move(cand));
    return described_all;
}

/// The hook's C8 branch (the family is selected): the call native (pilot), checked (verify, outcheck), or on the A5b path with a fallback reason
template <class Legacy>
u64 C8LightMaskCall(const LmCall& a, u64 ctx, Legacy&& legacy) {
    using Core::C8::Pass;
    const u32 kind = a.from_volume != 0 ? 1 : 0;
    Core::C8::Count(Pass::LightMask, Core::C8::Counter::ViewsAttempted);
    LM().calls[kind].fetch_add(1, std::memory_order_relaxed);
    C8LightMask& lm = t_c8_lm;
    const char* why = nullptr;
    if (Off("light_mask") || Verify("light_mask")) {
        why = "a5b_switch"; // (TLG_PASS_LOOPS_OFF / _VERIFY own the call)
    } else if (engine_recording || dry_snaps != nullptr || engine_snaps != nullptr || NativeCtxTrace::Active()) {
        why = "a5b_check_active";
    } else if (LM().disabled.load(std::memory_order_relaxed)) {
        why = "family_disabled";
    } else if (!Core::C8::Live()) {
        why = "live_off";
    } else if (!C8LightMaskDescribe(a, ctx, lm, why)) {
        why = why != nullptr ? why : Core::C8::Reason::BuildError;
    }
    if (why == nullptr && Core::C8::PilotOn(Pass::LightMask)) {
        u32 emitted = 0;
        const LmResult r = C8LightMaskPilot(a, ctx, lm, why, emitted);
        if (r != LmResult::Refused) {
            Core::C8::Count(Pass::LightMask, Core::C8::Counter::ViewsEligible);
            Core::C8::Count(Pass::LightMask, Core::C8::Counter::DrawsNative, emitted);
            if (r == LmResult::Executed) {
                Core::C8::Count(Pass::LightMask, Core::C8::Counter::ViewsExecutedNative);
                LM().native[kind].fetch_add(1, std::memory_order_relaxed);
            }
            Core::C8::NoteCoverage(Pass::LightMask, kind, lm.count, true, emitted);
            return Handled;
        }
    } else if (why == nullptr) {
        u64 result = Handled;
        if (C8LightMaskVerify(a, ctx, lm, kind, legacy, result)) {
            Core::C8::Count(Pass::LightMask, Core::C8::Counter::ViewsEligible);
            Core::C8::Count(Pass::LightMask, Core::C8::Counter::DrawsNative, lm.count);
            LM().native[kind].fetch_add(1, std::memory_order_relaxed);
            Core::C8::NoteCoverage(Pass::LightMask, kind, lm.count, true, lm.count);
        } else {
            Core::C8::Fallback(Pass::LightMask, "vkb_describe_refused"); // (the reference ran: it was the fallback)
            Core::C8::NoteCoverage(Pass::LightMask, kind, lm.count, false, 0);
        }
        return result;
    }
    Core::C8::Fallback(Pass::LightMask, why);
    Core::C8::NoteCoverage(Pass::LightMask, kind, a.from_volume != 0 ? 1 : 2, false, 0);
    Core::C8::NoteLegacy(Pass::LightMask, Core::C8::LegacyKind::CtxWrite, 1, Core::C8::LegacyScope::Fallback);
    return legacy();
}

nlohmann::json C8LightMaskReport() {
    C8LmStats& c = LM();
    const auto v = [](const std::atomic<u64>& x) { return x.load(std::memory_order_relaxed); };
    return {{"disabled_by_submit_failure", c.disabled.load(std::memory_order_relaxed)},
            {"calls", {{"s11", v(c.calls[0])}, {"s18b", v(c.calls[1])}}},
            {"native_or_described", {{"s11", v(c.native[0])}, {"s18b", v(c.native[1])}}},
            {"built", v(c.built)},
            {"draws_built", v(c.built_draws)},
            {"pilot_calls_native", v(c.native_calls)},
            {"pilot_draws_native", v(c.native_draws)},
            {"pilot_submit_failed", v(c.submit_failed)},
            {"adapters", {{"update_subresource", v(c.adapter_update)}}},
            {"verify", {{"reference_draws_captured", v(c.ref_draws)}, {"reference_records", v(c.ref_records)}, {"candidate_draws_described", v(c.described)},
                        {"candidate_draws_refused", v(c.describe_refused)}, {"candidate_variant_missing_as_mismatch", v(c.variant_missing)},
                        {"instances_unresolved", v(c.unresolved)}}},
            {"outcheck", {{"verify_instances_seen", v(c.oc_seen)}, {"sampled", v(c.oc_sampled)}, {"native_calls", v(c.oc_native_calls)}, {"native_draws", v(c.oc_native_draws)}}}};
}

// ----- part 4: the forward constants and the transparent / fur list pass -----
u64 GpuTexView(u64 rd, u64 texture) {
    if (texture == 0) {
        return 0;
    }
    const u64 o = CallA(0x01c59060, rd, texture);
    return o != 0 ? R<u64>(o + 0x48) : 0;
}
void ClearTarget(u64 rd, u64 rtv) {
    if (dry_snaps != nullptr) {
        return; // our dry run: the engine's run cleared it already
    }
    alignas(16) u8 colour[16];
    std::memcpy(colour, reinterpret_cast<const void*>(Global(0x025384e0)), 16);
    CallA(0x02483380, R<u64>(rd + 0x2d8), rtv, reinterpret_cast<u64>(colour));
}
void ClearDepth(u64 rd, u64 dsv) {
    if (dry_snaps != nullptr) {
        return;
    }
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u32, u32, float)>(Global(0x024860c0))(R<u64>(rd + 0x2d8), dsv, 2, 0, 0.0f);
}
/// 0x01c710f0: a forward pass's frame constants: the environment textures (0x01c70cc0), the light / shadow SRVs (+ 0xa80 .. + 0xab0; the
/// set picked by `mode` == 2), a 0x340-byte constant block from the frame ring (render device + 0x2910 .. + 0x2bc0, the light mask block
/// + 0x2dc0, the descriptors of the view object's two textures + 0x240 / + 0x248) bound to both inline constant slots (+ 0x13070 / + 0x13048),
/// the two textures as SRVs + 0xa28 / + 0xa30, + 0xbb0 = 0, + 0xbb8 = render device + 0x87c0.
void ForwardConstants(u64 rd, u64 lights, u64 view, u32 mode) {
    CallA(0x01c70cc0, rd, R<u64>(rd + 0x2d8), u64{0}, view);
    const u64 ctx = R<u64>(rd + 0x2d8);
    const u64 cs = mode == 2 ? 1 : 0;
    const u64 shadow = R<u64>(lights + 0x38);
    W<u64>(ctx + 0xa80, R<u64>(R<u64>(R<u64>(lights + 0x20) + 0x20) + 0x48));
    W<u64>(ctx + 0xa88, R<u64>(rd + 0x4448));
    W<u64>(ctx + 0xa90, R<u64>(rd + 0x4458));
    W<u64>(ctx + 0xa98, R<u64>(shadow + 0x18));
    W<u64>(ctx + 0xaa0, R<u64>(rd + 0x87e8 + 8 * (cs * 5)));
    W<u64>(ctx + 0xaa8, R<u64>(rd + 0x4460 + 8 * cs));
    W<u64>(ctx + 0xab0, R<u64>(shadow + 0x38 + 8 * cs));
    const u64 object = R<u64>(view + 0x448);
    const u64 t0 = R<u64>(object + 0x240), t1 = R<u64>(object + 0x248);
    const u64 v0 = GpuTexView(rd, t0), v1 = GpuTexView(rd, t1);
    const u64 c = R<u64>(rd + 0x2d8);
    const u64 block = CallA(0x02476350, R<u64>(R<u64>(Global(0x06b03558)) + 0x10238), u64{0x340}, u64{4});
    std::memcpy(reinterpret_cast<void*>(block), reinterpret_cast<const void*>(rd + 0x2910), 0x2b0);
    std::memcpy(reinterpret_cast<void*>(block + 0x2b0), reinterpret_cast<const void*>(rd + 0x2dc0), 0x50);
    if (v0 != 0) {
        std::memcpy(reinterpret_cast<void*>(block + 0x300), reinterpret_cast<const void*>(v0 + 0x58), 0x20);
    } else {
        std::memset(reinterpret_cast<void*>(block + 0x300), 0, 0x20);
    }
    if (v1 != 0) {
        std::memcpy(reinterpret_cast<void*>(block + 0x320), reinterpret_cast<const void*>(v1 + 0x58), 0x20);
    } else {
        std::memset(reinterpret_cast<void*>(block + 0x320), 0, 0x20);
    }
    if (R<u32>(c + 0x13088) <= 1) {
        W<u32>(c + 0x13088, 2);
    }
    W<u64>(c + 0x13070, block);
    if (R<u32>(c + 0x13060) <= 1) {
        W<u32>(c + 0x13060, 2);
    }
    W<u64>(c + 0x13048, block);
    const u64 s0 = GpuTexView(rd, t0), s1 = GpuTexView(rd, t1);
    W<u64>(R<u64>(rd + 0x2d8) + 0xa28, s0);
    W<u64>(R<u64>(rd + 0x2d8) + 0xa30, s1);
    const u64 c2 = R<u64>(rd + 0x2d8);
    W<u64>(c2 + 0xbb0, 0);
    W<u64>(c2 + 0xbb8, R<u64>(rd + 0x87c0));
}
/// The batch drawer 0x01c71680 (A5's decal generator takes it): device, lights, two depth views, view, flags, list kind, w, h.
void Batch(u64 rd, u64 lights, u64 a, u64 b, u64 view, u32 flags, u32 kind, u32 w, u32 h) {
    CallA(0x01c71680, rd, lights, R<u64>(R<u64>(a + 0x50) + 0x48), R<u64>(R<u64>(b + 0x50) + 0x48), view, u64{flags}, u64{kind}, u64{w}, u64{h});
}
/// One render target + depth, the engine's way (count 1, the rest cleared).
void Target1(u64 rd, u64 rtv, u64 depth) {
    Targets(R<u64>(rd + 0x2d8), 1, rtv, depth);
}
/// The fur shells of the view's fur list (view + 0x598, count + 0x5a0) into the low-resolution target set up by the caller: per item its
/// geometry (no index buffer, else skipped) and per part with layers (+ 0x14) and fur data (+ 0x18) its textures, per layer the fur
/// state (0x019f8d00) into two constant blocks (+ 0x38f0 -> + 0x3980, + 0x3990 -> + 0x3b80), a stencil volume and the shell.
void FurShells(u64 rd, u64 lights, u64 view, u64 target_set, float scale) {
    const u64 E0 = R<u64>(lights);
    const u64 s118 = R<u64>(rd + 0x40c8), s110 = R<u64>(R<u64>(R<u64>(rd + 0x3b0) + 0x50) + 0x48);
    const u64 s108 = R<u64>(R<u64>(E0 + 0x20) + 0x48), s100 = R<u64>(R<u64>(E0 + 0x28) + 0x48), sf8 = R<u64>(R<u64>(E0 + 0x30) + 0x48),
              sf0 = R<u64>(R<u64>(E0 + 0x38) + 0x48), se8 = R<u64>(R<u64>(R<u64>(lights + 0x20) + 0x20) + 0x48), se0 = R<u64>(rd + 0x41b0),
              sd8 = R<u64>(R<u64>(R<u64>(lights + 0x40) + 0x90) + 0x48);
    const u64 obj = R<u64>(view + 0x448);
    const u64 s130 = GpuTexView(rd, R<u64>(R<u64>(obj + 0x2b0) + 0x140));
    const u64 s128 = GpuTexView(rd, R<u64>(R<u64>(R<u64>(view + 0x448) + 0x2b0) + 0x148));
    u64 atlas[4];
    std::memcpy(atlas, reinterpret_cast<const void*>(rd + 0x4188), 0x20);
    u64 s120 = 0;
    if (const u64 l = R<u64>(lights + 0x50); l != 0) {
        s120 = R<u64>(R<u64>(l + 0x18 + 8ull * R<u32>(l + 0x14)) + 0x48);
    }
    const u64 cam = R<u64>(view + 0x298);
    const u64 s98 = R<u64>(rd + 0x4448), s90 = R<u64>(rd + 0x4458);
    u8 s80[16];
    std::memcpy(s80, reinterpret_cast<const void*>(rd + 0x8898), 16);
    {
        const float n = R<float>(cam + 0x1f8), f = R<float>(cam + 0x1fc);
        const float Tw = static_cast<float>(static_cast<s64>(R<u32>(target_set + 0x84)));
        const float Th = static_cast<float>(static_cast<s64>(R<u32>(target_set + 0x88)));
        for (u32 r = 0; r < 3; ++r) {
            W<u64>(rd + 0x39f0 + 0x10 * r, R<u64>(cam + 0x10 + 0x10 * r));
            W<u32>(rd + 0x39f8 + 0x10 * r, R<u32>(cam + 0x18 + 0x10 * r));
            W<u32>(rd + 0x39fc + 0x10 * r, 0x3f800000u);
        }
        W<float>(rd + 0x3a20, n);
        W<float>(rd + 0x3a24, f);
        W<float>(rd + 0x3a28, R<float>(Global(0x024f1584)) / n);
        W<float>(rd + 0x3a2c, (n - f) / (f * n));
        std::memcpy(reinterpret_cast<void*>(rd + 0x3b40), reinterpret_cast<const void*>(view + 0x210), 0x40);
        const float k588 = R<float>(Global(0x024f1588)), k58c = R<float>(Global(0x024f158c));
        W<float>(rd + 0x3a30, Tw * k588);
        W<float>(rd + 0x3a34, Th * k588);
        W<float>(rd + 0x3a38, k58c / Tw);
        W<float>(rd + 0x3a3c, k58c / Th);
    }
    // (the engine holds a reference on the camera over these reads; nothing in between can drop it)
    {
        const u64 c = R<u64>(rd + 0x2d8);
        W<u64>(c + 0x2e0, R<u64>(rd + 0x3980));
        W<u64>(c + 0x2e8, R<u64>(rd + 0x3b80));
        W<u64>(c + 0x360, R<u64>(rd + 0x3980));
        W<u64>(c + 0x368, R<u64>(rd + 0x3b80));
    }
    CallA(0x01c710f0, rd, lights, view, u64{0});
    const u64 s78 = GpuTexView(rd, R<u64>(R<u64>(view + 0x448) + 0x240));
    const u64 s70 = GpuTexView(rd, R<u64>(R<u64>(view + 0x448) + 0x248));
    Viewport(R<u64>(rd + 0x2d8), R<u32>(target_set + 0x84) >> 1, R<u32>(target_set + 0x88) >> 1);
    ClearDepth(rd, R<u64>(rd + 0x40c0));
    u32 blend_bits = 1;
    u64 prev = 0;
    const auto sin1 = [](float x) { return reinterpret_cast<float(PS4_SYSV_ABI*)(float, u32, u32)>(Global(0x024bda08))(x, 1, 0); };
    for (u32 i = 0; i < R<u32>(view + 0x5a0); ++i) {
        const u64 item = R<u64>(R<u64>(view + 0x598) + 8ull * static_cast<s32>(i));
        const u64 src = R<u64>(item + 0x20);
        if (src != prev) {
            if (src == 0) {
                continue;
            }
            u64 holder = R<u64>(src + 0x38);
            if (holder == 0) {
                holder = CallA(0x024bd918, u64{0x28});
                CallA(0x01c80b60, holder);
                W<u64>(holder, Global(0x026e6e48));
                W<u64>(holder + 0x20, 0);
                CallA(0x01c45ba0, holder, src);
                W<u64>(src + 0x38, holder);
                CallA(0x01c45fb0, holder, R<u64>(rd + 0x2d8), src, u64{0});
            }
            const u64 streams = R<u64>(holder + 0x20);
            if (R<u64>(streams + 0x50) != 0) {
                continue;
            }
            W<u64>(R<u64>(rd + 0x2d8) + 0x580, R<u64>(R<u64>(R<u64>(streams + 0x48) + 0x38) + 0x28));
            prev = R<u64>(item + 0x20);
        }
        for (u32 p = 0; p < R<u16>(item + 0x64); ++p) {
            const u64 part = R<u64>(item + 0x58) + 0x38ull * p;
            if (R<u32>(part + 0x14) == 0) {
                continue;
            }
            const u64 fur = R<u64>(part + 0x18);
            if (fur == 0) {
                continue;
            }
            const u64 view1 = GpuTexView(rd, R<u64>(R<u64>(fur + 0x218) + 8 * static_cast<s64>(static_cast<s32>(p))));
            const u64 tex2 = R<u64>(R<u64>(fur + 0x1e8) + 8 * static_cast<s64>(static_cast<s32>(p)));
            const u64 view2 = GpuTexView(rd, tex2);
            {
                const u64 c = R<u64>(rd + 0x2d8);
                const u64 srvs[24] = {s118, s108, s100, sf8, sf0, se8, se0, sd8, s130, s128, atlas[0], atlas[1], atlas[2], atlas[3],
                                      s120, s98,  s90,  0,   0,   s78, s70, view1, view2, s110};
                std::memcpy(reinterpret_cast<void*>(c + 0x980), srvs, sizeof(srvs));
                std::memcpy(reinterpret_cast<void*>(c + 0xa08), s80, 16);
            }
            const u64 lod = R<u64>(tex2 + 0x68);
            const u32 tw = lod != 0 ? R<u32>(lod + 0x10) : R<u32>(tex2 + 0x84);
            const u32 th = lod != 0 ? R<u32>(lod + 0x14) : R<u32>(tex2 + 0x88);
            const u32 layers = R<u32>(part + 0x14);
            if (layers == 0) {
                continue;
            }
            const float fw = static_cast<float>(static_cast<s64>(tw)), fh = static_cast<float>(static_cast<s64>(th));
            for (u32 j = 0; j != layers; ++j) {
                alignas(32) u8 state[0x230];
                const u64 st = reinterpret_cast<u64>(state);
                CallA(0x019f8d00, st, fur + 0x310);
                std::memcpy(reinterpret_cast<void*>(rd + 0x38f0), state + 0x80, 0x40);
                std::memcpy(reinterpret_cast<void*>(rd + 0x3930), state + 0x200, 0x10);
                W<u32>(rd + 0x3940, R<u32>(st + 0x1e8));
                W<u32>(rd + 0x3944, R<u32>(st + 0x1e4));
                W<u64>(rd + 0x3948, 0);
                const float s = R<float>(st + 0x1ec) * R<float>(Global(0x024f1590));
                W<u32>(rd + 0x3950, R<u32>(st + 0x8));
                W<u32>(rd + 0x3954, R<u32>(st + 0x18));
                W<u32>(rd + 0x3958, R<u32>(st + 0x28));
                W<u32>(rd + 0x395c, 0x3f800000u);
                const float a = sin1(s * R<float>(st + 0x1f0));
                const float b = sin1(s);
                const float d = a - b;
                const float inv = (d == 0.0f || std::isnan(d)) ? R<float>(Global(0x024f1594)) : R<float>(Global(0x024f1584)) / d;
                W<float>(rd + 0x3960, b);
                W<float>(rd + 0x3964, inv);
                W<u32>(rd + 0x3968, R<u32>(st + 0x1dc));
                const float g = R<float>(st + 0x1f4);
                W<float>(rd + 0x396c, g == 0.0f ? R<float>(Global(0x024f1598)) : g);
                for (u32 k = 0; k < 4; ++k) {
                    W<u32>(rd + 0x3970 + 4 * k, j);
                }
                {
                    const u64 c = R<u64>(rd + 0x2d8);
                    ::Core::NativeDraw::UpdateSubresource(c, R<u64>(rd + 0x3980), rd + 0x38f0); // (C8 JS leaves: UpdateSubresource; the switch off: the virtual as before)
                }
                std::memcpy(reinterpret_cast<void*>(rd + 0x39c0), reinterpret_cast<const void*>(fur + 0x110), 0x10);
                W<float>(rd + 0x39d0, static_cast<float>(R<s32>(fur + 0x2cc)));
                W<float>(rd + 0x39d4, fw);
                W<float>(rd + 0x39d8, fh);
                W<u32>(rd + 0x39dc, 0);
                const u32 grid = R<u32>(R<u32>(fur + 0x2c4) != 0 ? fur + 0x2c0 : fur + 0x2b4);
                const float fa4 = R<float>(fur + 0xa4);
                W<u32>(rd + 0x3a40, R<u32>(fur + 0x2c8));
                W<float>(rd + 0x3a44, static_cast<float>(static_cast<s64>(grid)));
                W<float>(rd + 0x3a48, fa4 * fa4);
                W<u32>(rd + 0x3a4c, R<u32>(fur + 0x5bc));
                std::memcpy(reinterpret_cast<void*>(rd + 0x3a50), reinterpret_cast<const void*>(fur + 0x540), 0x10);
                W<u32>(rd + 0x3a60, R<u32>(fur + 0x5c0));
                W<u32>(rd + 0x3a64, R<u32>(fur + 0x5c4));
                W<u32>(rd + 0x3a68, 0);
                W<u32>(rd + 0x3a6c, 0);
                std::memcpy(reinterpret_cast<void*>(rd + 0x3a90), reinterpret_cast<const void*>(fur + 0x2d0), 0x40);
                const u64 o2 = R<u64>(R<u64>(view + 0x448) + 0x2b0);
                const u32 first = R<u32>(part + 0x10);
                W<u32>(rd + 0x3990, R<u32>(fur + 0x29c));
                W<u32>(rd + 0x3994, R<u32>(fur + 0x284));
                W<u32>(rd + 0x3998, R<u32>(fur + 0x294));
                W<u32>(rd + 0x399c, R<u32>(fur + 0x298));
                const s32 cnt = R<u64>(fur + 0x1d8) != 0 ? R<s32>(R<u64>(fur + 0x1d8) + 0x24) : 0;
                W<u64>(rd + 0x39a0, R<u64>(fur + 0x288));
                W<float>(rd + 0x39a8, static_cast<float>(cnt));
                W<u32>(rd + 0x39ac, R<u32>(fur + 0x2a0));
                W<u32>(rd + 0x39b0, R<u32>(o2 + 0x2d4));
                W<u32>(rd + 0x39b4, R<u32>(o2 + 0x2d8));
                W<u32>(rd + 0x39b8, R<u32>(o2 + 0x2dc));
                W<u32>(rd + 0x39bc, R<u32>(fur + 0x290));
                W<u32>(rd + 0x39e0, R<u32>(fur + 0x278));
                W<u32>(rd + 0x39e4, R<u32>(fur + 0x27c));
                W<u32>(rd + 0x39e8, R<u32>(fur + 0x280));
                W<float>(rd + 0x39ec, static_cast<float>(static_cast<s64>(first)));
                W<u64>(rd + 0x3a70, R<u64>(fur + 0x260));
                W<u64>(rd + 0x3a78, R<u64>(fur + 0x270));
                W<float>(rd + 0x3a80, scale * R<float>(fur + 0x268));
                W<float>(rd + 0x3a84, scale * R<float>(fur + 0x26c));
                W<u32>(rd + 0x3a88, R<u32>(fur + 0x2a8));
                W<u32>(rd + 0x3a8c, R<u32>(fur + 0x2a4));
                for (u32 k = 0; k < 3; ++k) {
                    W<u32>(rd + 0x3ad0 + 4 * k, R<u32>(fur + 0x550 + 4 * k));
                    W<u32>(rd + 0x3ae0 + 4 * k, R<u32>(fur + 0x55c + 4 * k));
                }
                W<u32>(rd + 0x3adc, 0);
                W<u32>(rd + 0x3aec, 0);
                std::memcpy(reinterpret_cast<void*>(rd + 0x3af0), reinterpret_cast<const void*>(fur + 0x570), 0x40);
                W<u32>(rd + 0x3b30, first);
                W<u32>(rd + 0x3b34, 0);
                W<u32>(rd + 0x3b38, 0);
                W<u32>(rd + 0x3b3c, 0);
                {
                    const u64 c = R<u64>(rd + 0x2d8);
                    ::Core::NativeDraw::UpdateSubresource(c, R<u64>(rd + 0x3b80), rd + 0x3990); // (C8 JS leaves: UpdateSubresource; the switch off: the virtual as before)
                }
                // the shell's stencil volume
                DepthStencil(R<u64>(rd + 0x2d8), R<u64>(rd + 0x3bf8));
                Blend(R<u64>(rd + 0x2d8), R<u64>(rd + 0x3ce0), 0x02523af0);
                Rasterizer(R<u64>(rd + 0x2d8), R<u64>(rd + 0x3c70), 0);
                W<u64>(R<u64>(rd + 0x2d8) + 0x68, 0);
                Topology(R<u64>(rd + 0x2d8), 4);
                VertexShader(R<u64>(rd + 0x2d8), R<u64>(rd + 0x878));
                PixelShader(R<u64>(rd + 0x2d8), 0);
                DrawAuto(R<u64>(rd + 0x2d8), 0x24, 0);
                // the shell
                DepthStencil(R<u64>(rd + 0x2d8), R<u64>(rd + 0x3bf8));
                Blend(R<u64>(rd + 0x2d8), R<u64>(rd + 0x3d30), 0x02523af0);
                const u8 bits = R<u8>(part + 0x21);
                if (bits != blend_bits) {
                    const u64 state_at = (bits & 1) != 0 ? 0x3d30 : (bits & 2) != 0 ? 0x3d38 : (bits & 4) != 0 ? 0x3d40 : 0x3d48;
                    Blend(R<u64>(rd + 0x2d8), R<u64>(rd + state_at), 0x02523af0);
                    blend_bits = R<u8>(part + 0x21);
                }
                Rasterizer(R<u64>(rd + 0x2d8), R<u64>(rd + 0x3c80), 1);
                {
                    const u64 c = R<u64>(rd + 0x2d8);
                    W<u64>(c + 0x70, R<u64>(rd + 0x4018));
                    W<u32>(c + 0x170, 0x10);
                    W<u32>(c + 0x1f0, 0);
                }
                W<u64>(R<u64>(rd + 0x2d8) + 0x68, R<u64>(rd + 0x3d68));
                Topology(R<u64>(rd + 0x2d8), 5);
                u32 none = 0;
                const u64 variant = CallA(0x01c822c0, rd + 0x3e8, fur, u64{0}, u64{0}, u64{0}, reinterpret_cast<u64>(&none), u64{0});
                if (variant != 0) {
                    VertexShader(R<u64>(rd + 0x2d8), R<u64>(variant + 8));
                    PixelShader(R<u64>(rd + 0x2d8), R<u64>(variant + 0x18));
                    DrawAuto(R<u64>(rd + 0x2d8), 4, 0);
                }
            }
        }
    }
    std::memset(reinterpret_cast<void*>(R<u64>(rd + 0x2d8) + 0x980), 0, 0xc0);
}
/// 0x01c72a20: a view's transparent lists in three parts (kinds k, k + 1, k + 2 with k = 6, or 9 for the second call): the full-resolution
/// list into the target set's targets; the low-resolution list (and, with fur on the second call, the fur shells) into render device + 0x40a0
/// at + 0x4090; the half-resolution list into + 0x40e8 at + 0x40d8; then both composed into the set's first target (0x01c71500 shaders 0x70
/// / 0x53). Depth for the small targets is downsampled first (0x01c6fd40) unless `keep_depth`.
void TransparentListPass(u64 rd, u64 set, u64 lights, u64 env_a, u64 env_b, u64 view, u32 flags, u32 second, u32 keep_depth) {
    const u32 sel = second != 0 ? 1 : 0;
    const u32 k_full = sel * 3 + 7, k_low = sel * 3 + 6, k_half = sel * 3 + 8;
    bool fur = R<u32>(view + 0x5a0) != 0 && second != 0;
    const auto count = [view](u32 k) { return R<u32>(view + 0x480 + 0x18ull * k); };
    const u32 n_half = count(k_half), n_low = count(k_low);
    NativeZPassGen::ParticleScope particles(
        second && !fur && !n_half && n_low && !keep_depth && !dry_snaps && !engine_recording &&
        NativeZPassGen::CompositeEnabled() && count(k_full) && !Verify("fullscreen"),
        rd, view, set, env_b);
    if (count(k_full) != 0) {
        const u32 targets = std::min(R<u32>(set + 0x80), 8u);
        const u64 ctx = R<u64>(rd + 0x2d8);
        W<u32>(ctx + 0x4484, targets);
        std::memcpy(reinterpret_cast<void*>(ctx + 0x4488), reinterpret_cast<const void*>(set + 0x50), 8ull * targets);
        if (targets < 8) {
            std::memset(reinterpret_cast<void*>(ctx + 0x4488 + 8ull * targets), 0, 8ull * (8 - targets));
        }
        W<u8>(ctx + 0x44c8, 1);
        W<u64>(ctx + 0x44d0, R<u64>(R<u64>(rd + 0x3b0) + 0x48));
        W<u8>(ctx + 0x44d8, 1);
        Batch(rd, lights, env_a, env_b, view, flags, k_full, R<u32>(set + 0x84), R<u32>(set + 0x88));
    }
    if (!((n_half != 0 || n_low != 0) || fur)) {
        return;
    }
    u32 saved_count = std::min(R<u32>(R<u64>(rd + 0x2d8) + 0x44e8), 1u);
    alignas(8) u8 saved[0x18] = {};
    s64 w = 0, h = 0;
    if (saved_count != 0) {
        std::memcpy(saved, reinterpret_cast<const void*>(R<u64>(rd + 0x2d8) + 0x44ec), 0x18);
        w = _mm_cvttss_si64(_mm_set_ss(R<float>(reinterpret_cast<u64>(saved) + 8)));
        h = _mm_cvttss_si64(_mm_set_ss(R<float>(reinterpret_cast<u64>(saved) + 0xc)));
    }
    CallA(0x01c7e430, rd, static_cast<u64>(w), static_cast<u64>(h));
    const u64 src = second != 0 ? env_b : env_a;
    const u64 src_depth = R<u64>(R<u64>(src + 0x50) + 0x48);
    if (keep_depth == 0) {
        const u64 low = R<u64>(rd + 0x4090);
        CallA(0x01c6fd40, rd, R<u64>(rd + 0x40b8), src_depth, low & 0xffffffffu, low >> 32);
        if (n_half != 0) {
            const u64 half = R<u64>(rd + 0x40d8);
            CallA(0x01c6fd40, rd, R<u64>(rd + 0x4100), R<u64>(rd + 0x40c8), half & 0xffffffffu, half >> 32);
        }
    }
    if (fur) {
        const float scale = (flags & 2) != 0 ? R<float>(Global(0x024f1584)) : 0.0f;
        const u32 kinds[2] = {k_low, k_half};
        for (u32 level = 0; level < 2; ++level) {
            const u64 at = rd + 0x48ull * level;
            ClearTarget(rd, R<u64>(at + 0x40a0));
            const u64 rtv = R<u64>(at + 0x40a0);
            Target1(rd, rtv, R<u64>(at + 0x40c0));
            Viewport(R<u64>(rd + 0x2d8), R<u32>(at + 0x4090), R<u32>(at + 0x4094));
            Batch(rd, lights, env_a, env_b, view, flags, kinds[level], R<u32>(at + 0x4090), R<u32>(at + 0x4094));
            if (level == 0) {
                Target1(rd, rtv, R<u64>(rd + 0x40c0));
                FurShells(rd, lights, view, set, scale);
            }
        }
    } else {
        if (count(k_low) != 0) {
            ClearTarget(rd, R<u64>(rd + 0x40a0));
            Target1(rd, R<u64>(rd + 0x40a0), R<u64>(rd + 0x40c0));
            const u64 size = R<u64>(rd + 0x4090);
            Viewport(R<u64>(rd + 0x2d8), static_cast<u32>(size), static_cast<u32>(size >> 32));
            Batch(rd, lights, env_a, env_b, view, flags, k_low, static_cast<u32>(size), static_cast<u32>(size >> 32));
        }
        ClearTarget(rd, R<u64>(rd + 0x40e8));
        Target1(rd, R<u64>(rd + 0x40e8), R<u64>(rd + 0x4108));
        const u64 size = R<u64>(rd + 0x40d8);
        Viewport(R<u64>(rd + 0x2d8), static_cast<u32>(size), static_cast<u32>(size >> 32));
        Batch(rd, lights, env_a, env_b, view, flags, k_half, static_cast<u32>(size), static_cast<u32>(size >> 32));
    }
    {
        const u64 ctx = R<u64>(rd + 0x2d8);
        W<u32>(ctx + 0x44e8, saved_count);
        if (saved_count != 0) {
            std::memcpy(reinterpret_cast<void*>(ctx + 0x44ec), saved, 0x18ull * saved_count);
        }
        W<u8>(ctx + 0x466c, 1);
    }
    Blend(R<u64>(rd + 0x2d8), R<u64>(rd + 0x3d50), 0x02523af0);
    DepthStencil(R<u64>(rd + 0x2d8), R<u64>(rd + 0x3bf8));
    Rasterizer(R<u64>(rd + 0x2d8), R<u64>(rd + 0x3c18), 0);
    Target1(rd, R<u64>(set + 0x50), R<u64>(R<u64>(rd + 0x3b0) + 0x48));
    {
        const u64 c = R<u64>(rd + 0x2d8);
        W<u64>(c + 0x70, R<u64>(rd + 0x4018));
        W<u32>(c + 0x170, 0x10);
        W<u32>(c + 0x1f0, 0);
    }
    W<u64>(R<u64>(rd + 0x2d8) + 0x68, R<u64>(rd + 0x3d68));
    W<u64>(R<u64>(rd + 0x2d8) + 0x300, R<u64>(rd + 0x2bc0));
    fur = fur || n_low != 0;
    if (fur) {
        CallA(0x01c71500, rd, u64{0x70}, R<u64>(rd + 0x40b0), R<u64>(rd + 0x40c8), src_depth, u64{0});
    }
    if (n_half != 0) {
        CallA(0x01c71500, rd, u64{0x53}, R<u64>(rd + 0x40f8), u64{0}, u64{0}, u64{0});
    }
}

// ----- call hooks -----
u64 Ctx(u64 rd) {
    return R<u64>(rd + 0x2d8);
}
u64 PS4_SYSV_ABI SunShadowMaskHook(u64 rd, u64 mask, u64 depth, u64 depth_view, u64 view, u64 a5, u64, u64) {
    return Run("sun_mask", "PassSunShadowMask", Ctx(rd), {rd, mask, depth, depth_view, view, a5, 0, 0, 0},
               [&] { SunShadowMask(rd, mask, depth, depth_view, view); });
}
u64 PS4_SYSV_ABI DownsampleDepthHook(u64 rd, u64 target, u64 source, u64 w, u64 h, u64 a5, u64, u64) {
    return Run("downsample", "PassDownsampleDepth", Ctx(rd), {rd, target, source, w, h, a5, 0, 0, 0},
               [&] { DownsampleDepth(rd, target, source, static_cast<u32>(w), static_cast<u32>(h)); });
}
u64 PS4_SYSV_ABI FullscreenTriHook(u64 rd, u64 shader, u64 s0, u64 s1, u64 s2, u64 s3, u64, u64) {
    return Run("fullscreen", "PassFullscreenTri", Ctx(rd), {rd, shader, s0, s1, s2, s3, 0, 0, 0},
               [&] { FullscreenTri(rd, static_cast<u32>(shader), s0, s1, s2, s3); });
}
u64 PS4_SYSV_ABI DebugTargetQuadHook(u64 rd, u64 srv, u64 matrix, u64 rect, u64 level, u64 a5, u64, u64) {
    return Run("debug_quad", "PassDebugTargetQuad", Ctx(rd), {rd, srv, matrix, rect, level, a5, 0, 0, 0},
               [&] { DebugTargetQuad(rd, srv, matrix, rect, static_cast<u32>(level)); });
}
u64 PS4_SYSV_ABI SpareTargetHook(u64 rd, u64 w, u64 h, u64, u64, u64, u64, u64) {
    if (Off("spare_target")) {
        return 0;
    }
    // device creation only (no context state): ours always, also under a verify of its caller
    SpareTarget(rd, static_cast<u32>(w), static_cast<u32>(h));
    CounterOf("spare_target").runs.fetch_add(1, std::memory_order_relaxed);
    return Handled;
}
u64 PS4_SYSV_ABI LightingFallbackHook(u64 rd, u64 set, u64 a2, u64 a3, u64 a4, u64 a5, u64, u64) {
    return Run("lighting_fallback", "PassLightingFallback", Ctx(rd), {rd, set, a2, a3, a4, a5, 0, 0, 0}, [&] { LightingFallback(rd, set); });
}

u64 PS4_SYSV_ABI ShadowSlotPassHook(u64 rd, u64 view, u64 kind, u64 a3, u64 a4, u64 a5, u64, u64) {
    return Run("shadow_slot", "PassShadowSlot", Ctx(rd), {rd, view, kind, a3, a4, a5, 0, 0, 0}, [&] { ShadowSlotPass(rd, view, static_cast<s32>(kind)); });
}
u64 PS4_SYSV_ABI IndexedAutoHook(u64 rd, u64 view, u64 kind, u64 flags, u64 a4, u64 a5, u64, u64) {
    return Run("indexed_auto", "PassIndexedAuto", Ctx(rd), {rd, view, kind, flags, a4, a5, 0, 0, 0},
               [&] { IndexedAutoPasses(rd, view, static_cast<s32>(kind), static_cast<u32>(flags)); });
}
u64 PS4_SYSV_ABI SkyboxCloudHook(u64 rd, u64 w, u64 h, u64 samples, u64, u64, u64, u64) {
    if (Off("skybox")) {
        CounterOf("skybox").engine.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    // resources and one clear only: ours always (the clear is a context call, the same in either run)
    SkyboxCloud(rd, static_cast<u32>(w), static_cast<u32>(h), static_cast<u32>(samples));
    CounterOf("skybox").runs.fetch_add(1, std::memory_order_relaxed);
    return Handled;
}
/// C8 rev. 3 verification (native_c8_verify, TLG_C8_VERIFY=downstream): the call's draws for the downstream dual run; `wrong_matrix`: the control (the shade's
/// constant rows + 0x20 and + 0x30 swapped, put back after)
bool C8LmDownstreamDraw(void* p, bool wrong_matrix) {
    C8LightMask& lm = *static_cast<C8LightMask*>(p);
    std::vector<u8>& cb = lm.draws[lm.count - 1].constants;
    std::array<u8, 0x20> saved{};
    const bool perturb = wrong_matrix && cb.size() >= 0x40;
    if (perturb) { // rows + 0x20 and + 0x30 swapped (the light-space lookup transposed: wrong for almost every texel)
        std::memcpy(saved.data(), cb.data() + 0x20, 0x20);
        std::memcpy(cb.data() + 0x20, saved.data() + 0x10, 0x10);
        std::memcpy(cb.data() + 0x30, saved.data(), 0x10);
    }
    const G::Site site{.ghidra = LightMaskSite, .family = static_cast<u8>(Core::C8::Pass::LightMask)};
    bool ok = true;
    for (u32 i = 0; i < lm.count && ok; ++i) {
        ok = G::DrawNativeEx(lm.draws[i], site).outcome == G::DrawOutcome::Recorded;
    }
    if (perturb) {
        std::memcpy(cb.data() + 0x20, saved.data(), 0x20);
    }
    return ok;
}
/// Before the real call: describe it (no side effect), check every draw, then the dual run over the legacy and the native slot contents (the targets and the
/// atlas are put back before the real call runs)
void C8LmDownstream(const LmCall& a, u64 ctx, u32 index) {
    namespace O = Core::Vkb::Stream::Outcheck;
    thread_local C8LightMask lm;
    const char* why = nullptr;
    if (!C8LightMaskDescribe(a, ctx, lm, why)) {
        Core::C8::Verify::NoteSkipped(why != nullptr ? why : "lm_describe_refused");
        return;
    }
    for (u32 i = 0; i < lm.count; ++i) {
        G::NativeWhy w{};
        if (!G::CanDrawNative(lm.draws[i], &w)) {
            Core::C8::Verify::NoteSkipped(LmWhyName(w));
            return;
        }
    }
    const G::DrawDesc& shade = lm.draws[lm.count - 1];
    u64 atlas_srv_id = 0;
    for (const G::SlotBinding& b : shade.slots) {
        if (b.stage == 1 && b.kind == 1 && b.slot == 1) {
            atlas_srv_id = b.object.id;
        }
    }
    std::array<O::Target, 2> targets{};
    u32 n = 0;
    if (shade.rtv_count >= 1 && shade.rtv[0].id != 0) {
        targets[n++] = {.view_id = shade.rtv[0].id, .depth = false};
    }
    if (shade.dsv.id != 0) {
        targets[n++] = {.view_id = shade.dsv.id, .depth = true}; // (the mark writes its stencil; both planes compared, the stencil exactly)
    }
    if (n == 0 || atlas_srv_id == 0) {
        Core::C8::Verify::NoteSkipped("lm_targets_unknown");
        return;
    }
    Core::C8::Verify::LightMaskDownstream(index, atlas_srv_id, std::span<const O::Target>{targets.data(), n}, &C8LmDownstreamDraw, &lm);
}

u64 PS4_SYSV_ABI ShadowedLightMaskHook(u64 rd, u64 view, u64 mask, u64 depth, u64 depth_view, u64 slot, u64, u64 caller_rsp) {
    const u64 from_volume = R<u32>(caller_rsp);
    if (Core::C8::Verify::DownstreamOn()) [[unlikely]] { // C8 rev. 3 verification: the first consumer of the S1 slot, before the real call
        const u32 index = R<u32>(rd + 0x41f0 + (slot << 4) + 8);
        if (Core::C8::Verify::WantLightMask(index)) {
            const LmCall call{.rd = rd, .view = view, .mask = mask, .depth = depth, .depth_view = depth_view, .slot = static_cast<u32>(slot),
                              .from_volume = static_cast<u32>(from_volume)};
            C8LmDownstream(call, Ctx(rd), index);
        }
    }
    const auto a5b = [&] {
        return Run("light_mask", "PassShadowedLightMask", Ctx(rd), {rd, view, mask, depth, depth_view, slot, from_volume, 0, 0},
                   [&] { ShadowedLightMask(rd, view, mask, depth, depth_view, static_cast<u32>(slot), static_cast<u32>(from_volume)); });
    };
    if (Core::C8::PassOn(Core::C8::Pass::LightMask)) [[unlikely]] { // C8c stage 5 (TLG_C8_PASSES=light_mask)
        const LmCall call{.rd = rd, .view = view, .mask = mask, .depth = depth, .depth_view = depth_view, .slot = static_cast<u32>(slot),
                          .from_volume = static_cast<u32>(from_volume)};
        return C8LightMaskCall(call, Ctx(rd), a5b);
    }
    return a5b();
}
u64 PS4_SYSV_ABI ForwardConstantsHook(u64 rd, u64 lights, u64 view, u64 mode, u64, u64, u64, u64) {
    return Run("forward_constants", "PassForwardConstants", Ctx(rd), {rd, lights, view, mode, 0, 0, 0, 0, 0},
               [&] { ForwardConstants(rd, lights, view, static_cast<u32>(mode)); });
}
u64 PS4_SYSV_ABI TransparentListHook(u64 rd, u64 set, u64 lights, u64 env_a, u64 env_b, u64 view, u64, u64 caller_rsp) {
    const u32 flags = R<u32>(caller_rsp), second = R<u32>(caller_rsp + 8), keep_depth = R<u32>(caller_rsp + 16);
    return Run("transparent", "PassTransparentList", Ctx(rd), {rd, set, lights, env_a, env_b, view, flags, second, keep_depth},
               [&] { TransparentListPass(rd, set, lights, env_a, env_b, view, flags, second, keep_depth); });
}
} // namespace

bool CanPublishMask() {
    return !Off("light_mask") && !Verify("light_mask") && !engine_recording &&
        !C8::PassOn(C8::Pass::LightMask) && !C8::Verify::DownstreamOn();
}
void PublishMask(u64 rd,u64 view,u64 mask,u64 depth,u64 depth_view,u32 slot,const void* constants) {
    C8LightMask state;
    std::memcpy(state.cb.data(),constants,state.cb.size());
    C8LmBoundary boundary;
    C8LightMaskEnd({rd,view,mask,depth,depth_view,slot,0},state,R<u64>(rd+0x2d8),false,boundary);
}

bool EngineDraw(u64 ctx, u32 kind, u64 a1, u64 a2, u64 a3) {
    if (dry_snaps != nullptr) {
        dry_snaps->push_back(TakeSnap(ctx, kind, a1, a2, a3));
        return true; // our dry run: recorded, not drawn
    }
    if (engine_snaps != nullptr) {
        engine_snaps->push_back(TakeSnap(ctx, kind, a1, a2, a3));
    }
    return false;
}

u64 FindHandler(const char* name) {
    const std::string n = name;
    if (n == "pass_sun_mask") {
        return reinterpret_cast<u64>(&SunShadowMaskHook);
    }
    if (n == "pass_downsample") {
        return reinterpret_cast<u64>(&DownsampleDepthHook);
    }
    if (n == "pass_fullscreen") {
        return reinterpret_cast<u64>(&FullscreenTriHook);
    }
    if (n == "pass_debug_quad") {
        return reinterpret_cast<u64>(&DebugTargetQuadHook);
    }
    if (n == "pass_spare_target") {
        return reinterpret_cast<u64>(&SpareTargetHook);
    }
    if (n == "pass_lighting_fallback") {
        return reinterpret_cast<u64>(&LightingFallbackHook);
    }
    if (n == "pass_shadow_slot") {
        return reinterpret_cast<u64>(&ShadowSlotPassHook);
    }
    if (n == "pass_indexed_auto") {
        return reinterpret_cast<u64>(&IndexedAutoHook);
    }
    if (n == "pass_skybox") {
        return reinterpret_cast<u64>(&SkyboxCloudHook);
    }
    if (n == "pass_light_mask") {
        return reinterpret_cast<u64>(&ShadowedLightMaskHook);
    }
    if (n == "pass_forward_constants") {
        return reinterpret_cast<u64>(&ForwardConstantsHook);
    }
    if (n == "pass_transparent") {
        return reinterpret_cast<u64>(&TransparentListHook);
    }
    return 0;
}

nlohmann::json Report() {
    nlohmann::json out;
    std::lock_guard lock{counters_mutex};
    out["legacy"] = LegacyOn();
    for (const auto& [n, c] : counters) {
        out[n] = {{"ours", c->runs.load()}, {"engine", c->engine.load()}, {"verify", {c->verify_runs.load(), c->verify_diffs.load()}}};
    }
    out["first_diff"] = first_diff;
    if (Core::C8::PassOn(Core::C8::Pass::LightMask)) {
        out["c8_light_mask"] = C8LightMaskReport();
    }
    return out;
}

} // namespace Core::NativePassLoops
