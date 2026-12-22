// SPDX-License-Identifier: GPL-2.0-or-later
// Engine ownership plan A10: see native_post_effects.h. Written from the engine's code read in Ghidra (no decompiler output copied).

#include "tlg_settings.h"
#include "native/post_live/own.h"
#include "native/native_intrin.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <initializer_list>
#include <string>
#include <mutex>
#include <thread>
#include <vector>
#include <utility>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <nlohmann/json.hpp>

#include "common/logging/log.h"
#include "native/native_c_path.h"
#include "native/native_ctx_trace.h"
#include "native/native_draw.h"
#include "native/native_hooks.h"
#include "native/native_post_effects.h"
#include "native/native_c8.h"
#include "native/native_debug_server.h"
#include "native/native_vkb_compute.h"
#include "native/native_vkb_objects.h"
#include "native/native_vkb_stream.h"
#include <map>
#include <span>
#include <cstdio>

namespace Core::NativePostEffects {
namespace {

template <class T>
T R(u64 address) {
    T value;
    std::memcpy(&value, reinterpret_cast<const void*>(address), sizeof(T));
    return value;
}
template <class T>
void W(u64 address, T value) {
    std::memcpy(reinterpret_cast<void*>(address), &value, sizeof(T));
}
u64 Global(u64 ghidra) {
    return NativeDraw::ImageBase() + (ghidra - 0x1000000);
}
constexpr u64 RenderDevice = 0x0689eed8; // the render device pointer
u64 Device() {
    return R<u64>(Global(RenderDevice));
}
bool LegacyOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_LEGACY_ENGINE_POST_EFFECTS"); return e != nullptr && e[0] == '1'; }();
    return on;
}

/// The engine's device context interface (Direct3D-11 shaped virtual slots).
struct Context {
    u64 self;
    u64 Slot(u32 offset) const {
        return R<u64>(R<u64>(self) + offset);
    }
    void SetCsConstants(u32 first, u32 count, const u64* buffers) const {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, const u64*)>(Slot(0x28))(self, first, count, buffers);
    }
    void SetCsShader(u64 shader) const {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u32)>(Slot(0x38))(self, shader, 0, 0);
    }
    void SetCsResources(u32 first, u32 count, const u64* views) const {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, const u64*)>(Slot(0x40))(self, first, count, views);
    }
    void SetCsUavs(u32 first, u32 count, const u64* views, const u32* initial_counts) const {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, const u64*, const u32*)>(Slot(0x48))(self, first, count, views, initial_counts);
    }
    void Dispatch(u32 x, u32 y, u32 z) const {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, u32)>(Slot(0x50))(self, x, y, z);
    }
    /// virtual + 0x58: the dispatch whose group counts come from the cull set's list (first argument a 32-bit field of the set).
    void Dispatch58(u32 a, u32 b, u32 c) const {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, u32)>(Slot(0x58))(self, a, b, c);
    }
    void UpdateSubresource(u64 buffer, u64 source) const {
        ::Core::NativeDraw::UpdateSubresource(self, buffer, source); // (C8 JS leaves)
    }
};

std::atomic<u64> cull_calls{0};
std::atomic<u64> sv_calls{0}, sv_points{0}, sv_views{0}, sv_singular{0}, sv_map_failed{0};
std::atomic<u64> svv_calls{0}, svv_views{0}, svv_words_differ{0};

std::atomic<u64> vl_calls{0}, vl_rows{0}, vl_dispatches{0}, vl_added{0}, vl_removed{0}, vlv_calls{0}, vlv_words_differ{0};

u64 Virtual(u64 object, u64 offset) {
    return R<u64>(R<u64>(object) + offset);
}
extern "C" uint32_t runtime_thread_tcb_offset(void);
/// The guest thread's TCB (fs:[0] for the engine).
u64 GuestTcb() {
    return __readgsqword(runtime_thread_tcb_offset());
}
/// A 32-bit counted engine object (+ 8, 0xdeadc0de once destroyed): one reference dropped as the engine does.
void ReleaseRef32(u64 object) {
    if (object == 0 || R<u32>(object + 8) == 0xdeadc0deu) {
        return;
    }
    std::atomic_ref<u32> refs(*reinterpret_cast<u32*>(object + 8));
    if (refs.fetch_sub(1) != 1) {
        return;
    }
    if ((R<u8>(GuestTcb() - 0x48) & 1) == 1) {
        refs.store(0xdeadc0deu);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Virtual(object, 0x10))(object);
    } else {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(0x01cd54c0))(object); // the engine's deferred delete
    }
}
constexpr u64 Allocators = 0x069ac2c0;
/// Engine arrays {ptr, u32 count, u32 capacity, u32 allocator id}: allocation and growth by the engine's allocators.
u64 Resize(u64 items, u32 allocator_id, u64 bytes) {
    if (items == 0) {
        const u64 allocator = R<u64>(Global(Allocators) + 8ull * allocator_id);
        return reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u32)>(Virtual(allocator, 0x20))(allocator, bytes, 8, 1);
    }
    const u32 header = R<u32>(items - 0x10);
    const u64 allocator = (header & 0xff) == 10 ? R<u64>(Global(Allocators) + 8ull * (header >> 16)) : 0;
    return reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u32)>(Virtual(allocator, 0x28))(allocator, items, bytes, 8, 1);
}

/// The volume objects' intrusive lists: next at + 0x238, + 0x240 the address of the slot that points at the object (the head or the previous object's + 0x238).
void ListUnlink(u64 object) {
    const u64 next = R<u64>(object + 0x238), back = R<u64>(object + 0x240);
    if (next != 0) {
        W<u64>(next + 0x240, back);
    }
    if (back != 0) {
        W<u64>(back, next);
    }
    W<u64>(object + 0x238, 0);
    W<u64>(object + 0x240, 0);
}
void ListPushFront(u64 head, u64 object) {
    const u64 first = R<u64>(head);
    if (first != 0) {
        W<u64>(first + 0x240, object + 0x238);
    }
    W<u64>(object + 0x238, first);
    W<u64>(object + 0x240, head);
    W<u64>(head, object);
}
/// The active array (volume list + 0xb0, count + 0xb8, capacity + 0xbc, allocator + 0xc0) grown as the engine grows it.
void ArrayAppend(u64 list, u64 object) {
    const u32 index = R<u32>(list + 0xb8), wanted = index + 1;
    W<u32>(list + 0xb8, wanted);
    if (wanted > R<u32>(list + 0xbc)) {
        u32 step = (wanted >> 1) + 1;
        step = step >= 0x80000 ? 0x80000 : step;
        const u32 grown = step + wanted;
        const u32 capacity = grown >= 0x1fffffff ? 0x1fffffff : grown;
        W<u32>(list + 0xbc, capacity);
        W<u64>(list + 0xb0, Resize(R<u64>(list + 0xb0), R<u32>(list + 0xc0), static_cast<u64>(capacity) << 3));
    }
    W<u64>(R<u64>(list + 0xb0) + 8ull * index, object);
}

#pragma clang fp contract(off)
/// The constant row of one active volume (the engine keeps one row: the last active object's): its three axes (+ 0x70 / + 0x80 / + 0x90) with, per axis, the
/// negated plane [-(a . (c + e)), -a] and the far distance -(-a . (e - c)), c = (a0 + a1 + a2) * K, e = + 0xa0.
void VolumeRow(u64 object, u64 row) {
    const float half = R<float>(Global(0x024f1dc4));
    const auto f = [object](u32 offset) { return R<float>(object + offset); };
    const float cx = ((f(0x70) + f(0x80)) + f(0x90)) * half, cy = ((f(0x74) + f(0x84)) + f(0x94)) * half, cz = ((f(0x78) + f(0x88)) + f(0x98)) * half;
    const float px = cx + f(0xa0), py = cy + f(0xa4), pz = cz + f(0xa8);
    const float nx = f(0xa0) - cx, ny = f(0xa4) - cy, nz = f(0xa8) - cz;
    for (u32 axis = 0; axis < 3; ++axis) {
        const u32 at = 0x70 + 0x10 * axis;
        const float ax = f(at), ay = f(at + 4), az = f(at + 8);
        const u64 out = row + 0x20 * axis; // + 0x20 / + 0x40 / + 0x60 of the list
        W<float>(out + 0x10, ax);
        W<float>(out + 0x14, ay);
        W<float>(out + 0x18, az);
        const float d = (ax * px + ay * py) + az * pz;
        const float plane[4] = {-d, -ax, -ay, -az};
        std::memcpy(reinterpret_cast<void*>(out + 0x1c), plane, sizeof(plane));
        W<float>(out + 0x2c, -((nx * plane[1] + ny * plane[2]) + nz * plane[3]));
    }
    W<u32>(row + 0x00, R<u32>(object + 0x24c));
    W<u64>(row + 0x04, 0);
    W<float>(row + 0x0c, 1.0f);
}
#pragma clang fp contract(on)

bool VerifyOn(const char* what) {
    static const std::string modes = [] { const char* e = std::getenv("TLG_VKB_PE_VERIFY"); return e != nullptr ? std::string{e} : std::string{}; }();
    return modes.find(what) != std::string::npos;
}

/// The engine's spin lock of a pass object (32-bit word, 0 free / 1 held).
void Lock(u64 word) {
    auto lock = std::atomic_ref<u32>(*reinterpret_cast<u32*>(word));
    for (u32 expected = 0; !lock.compare_exchange_strong(expected, 1); expected = 0) {
        std::this_thread::sleep_for(std::chrono::microseconds(100));
    }
}
void Unlock(u64 word) {
    u32 expected = 1;
    std::atomic_ref<u32>(*reinterpret_cast<u32*>(word)).compare_exchange_strong(expected, 0);
}

#pragma clang fp contract(off)
/// One shadow view's 4x4 (the light's matrix holder + 0x110, rows of 4) inverted by cofactors, in the engine's operation order (plain multiply / add, no FMA).
/// out: 16 floats (+ 0x4010 / + 0x4030 of the pass object); false when |det| <= the engine's epsilon (the caller writes the engine's default rows).
bool InvertShadowMatrix(u64 m, float* out, float epsilon) {
    const auto e = [m](u32 r, u32 c) { return R<float>(m + 0x110 + 0x10 * r + 4 * c); };
    const float m00 = e(0, 0), m01 = e(0, 1), m02 = e(0, 2), m03 = e(0, 3);
    const float m10 = e(1, 0), m11 = e(1, 1), m12 = e(1, 2), m13 = e(1, 3);
    const float m20 = e(2, 0), m21 = e(2, 1), m22 = e(2, 2), m23 = e(2, 3);
    const float m30 = e(3, 0), m31 = e(3, 1), m32 = e(3, 2), m33 = e(3, 3);
    // 2x2 minors of the right columns (2, 3) ...
    const float r01 = m13 * m02 - m12 * m03, r02 = m23 * m02 - m22 * m03, r03 = m33 * m02 - m32 * m03;
    const float r12 = m23 * m12 - m22 * m13, r13 = m33 * m12 - m32 * m13, r23 = m33 * m22 - m32 * m23;
    // ... and of the left columns (0, 1)
    const float l01 = m11 * m00 - m01 * m10, l02 = m21 * m00 - m20 * m01, l03 = m31 * m00 - m30 * m01;
    const float l12 = m10 * m21 - m20 * m11, l13 = m10 * m31 - m30 * m11, l23 = m20 * m31 - m30 * m21;
    // column 0 / 1 cofactors (unsigned)
    const float p0 = (m11 * r23 - m21 * r13) + m31 * r12, p1 = (m31 * r02 - m21 * r03) + m01 * r23;
    const float p2 = (m31 * r01 - m11 * r03) + m01 * r13, p3 = (m21 * r01 - m11 * r02) + m01 * r12;
    const float even = p2 * m20 + p0 * m00, odd = p3 * m30 + p1 * m10;
    const float det = even - odd;
    const float abs_det = 0.0f < det ? det : odd - even;
    if (!(abs_det > epsilon)) {
        return false;
    }
    const float q0 = (m10 * r23 - m20 * r13) + m30 * r12, q1 = (m00 * r23 - m20 * r03) + m30 * r02;
    const float q2 = (m00 * r13 - m10 * r03) + m30 * r01, q3 = (m00 * r12 - m10 * r02) + m20 * r01;
    // columns 2 / 3 from the left minors
    const float c0 = (l23 * m13 + l12 * m33) - l13 * m23, c1 = (l23 * m03 + l02 * m33) - l03 * m23;
    const float c2 = (l13 * m03 + l01 * m33) - l03 * m13, c3 = (l12 * m03 + l01 * m23) - l02 * m13;
    const float d0 = (l23 * m12 + l12 * m32) - l13 * m22, d1 = (l23 * m02 + l02 * m32) - l03 * m22;
    const float d2 = (l13 * m02 + l01 * m32) - l03 * m12, d3 = (l12 * m02 + l01 * m22) - l02 * m12;
    const float inv = 1.0f / det, neg = -inv;
    const float values[16] = {inv * p0, neg * p1, inv * p2, neg * p3, neg * q0, inv * q1, neg * q2, inv * q3,
                              inv * c0, c1 * neg, inv * c2, c3 * neg, d0 * neg, inv * d1, d2 * neg, inv * d3};
    std::memcpy(out, values, sizeof(values));
    return true;
}
#pragma clang fp contract(on)

/// The shadow views' rows of the pass object (+ 0x4010 + 0x40 k matrices, + 0x4110 + 0x10 k size words), from the device's shadow view table.
template <class Sink>
void ShadowViewRows(Sink&& sink) {
    const u64 device = Device();
    const float epsilon = R<float>(Global(0x024f14e0));
    for (u32 i = 0; i < R<u32>(device + 0x4400); ++i) {
        const u32 id = R<u32>(device + 0x43f0 + 4ull * i);
        const u64 light = R<u64>(device + 0x41f0 + 0x10ull * id);
        const u32 slot = R<u32>(device + 0x41f8 + 0x10ull * id);
        const u64 holder = R<u64>(light + 0x2c8);
        float matrix[16];
        const bool regular = InvertShadowMatrix(holder, matrix, epsilon);
        if (!regular) {
            std::memcpy(matrix, reinterpret_cast<const void*>(Global(0x024fd840)), 0x20);
            std::memcpy(matrix + 8, reinterpret_cast<const void*>(Global(0x024fd820)), 0x20);
        }
        const float size = static_cast<float>(R<u32>(device + 0x4118));
        const u32 words[4] = {std::bit_cast<u32>(size), std::bit_cast<u32>(R<float>(Global(0x024f14dc)) / size), R<u32>(holder + 8), R<u32>(holder + 4)};
        sink(slot, matrix, words, regular);
    }
}

} // namespace

namespace {
/// The arguments of the engine call being checked (TLG_VKB_PE_VERIFY trace modes): kept from its call hook to its end hook.
thread_local std::array<u64, 8> traced_args{};

void TileLightCullBody(u64 cull, u64 ctx_object, u64 in0, u64 in1, u64 in2, u64 view, u64 frame);
void TileCullConstants(u64 cull, u64 view, u64 frame);
void C8TileCull(u64 cull, u64 ctx_object, u64 in0, u64 in1, u64 in2); // (C8f, below)
} // namespace

u64 PS4_SYSV_ABI TileLightCull(u64 cull, u64 ctx_object, u64 in0, u64 in1, u64 in2, u64 view, u64, u64 caller_rsp) {
    if (LegacyOn()) {
        return 0;
    }
    const u64 frame = R<u64>(caller_rsp); // the 7th argument: the frame's view constants
    if (VerifyOn("tc")) {
        traced_args = {cull, ctx_object, in0, in1, in2, view, frame, 0};
        NativeCtxTrace::BeginEngine(ctx_object);
        return 0;
    }
    if (Core::C8::PassOn(Core::C8::Pass::TileCull)) {
        TileCullConstants(cull, view, frame);
        C8TileCull(cull, ctx_object, in0, in1, in2); // (C8f: the family; it completes the pass natively or legacy)
    } else {
        TileLightCullBody(cull, ctx_object, in0, in1, in2, view, frame);
    }
    cull_calls.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

u64 PS4_SYSV_ABI TileLightCullEnd(GuestHooks::MidContext*) {
    if (NativeCtxTrace::Active()) {
        const auto a = traced_args;
        NativeCtxTrace::Finish("tile_cull", [&] { TileLightCullBody(a[0], a[1], a[2], a[3], a[4], a[5], a[6]); });
    }
    return 0;
}

namespace {
/// The cull constants (cull + 0xa0 .. + 0x14f), the body's first part (the legacy body and the C8f family both start with it)
void TileCullConstants(u64 cull, u64 view, u64 frame) {
    const u64 device = Device();
    const u64 tiles = R<u64>(cull); // tile counts x / y (two 32-bit words)
    // the cull constants at + 0xa0: the 4 rows at frame + 0x00 (projection), the first three columns of the 4x4 at frame + 0x80 (as rows), the depth range of the
    // object at frame + 0x298, tile counts, the device's screen size words, the view's two words
    std::memcpy(reinterpret_cast<void*>(cull + 0xa0), reinterpret_cast<const void*>(frame), 0x40);
    for (u32 column = 0; column < 3; ++column) {
        for (u32 row = 0; row < 4; ++row) {
            W<u32>(cull + 0xe0 + 0x10 * column + 4 * row, R<u32>(frame + 0x80 + 0x10 * row + 4 * column));
        }
    }
    const u64 range = R<u64>(frame + 0x298);
    W<u64>(cull + 0x110, R<u64>(range + 0x1f8));
    W<u32>(cull + 0x118, R<u32>(range + 0x1f0));
    W<u32>(cull + 0x11c, R<u32>(range + 0x1f4));
    W<u64>(cull + 0x120, tiles);
    W<u64>(cull + 0x128, R<u64>(cull + 8));
    W<u64>(cull + 0x130, R<u64>(device + 0x31d0));
    W<u64>(cull + 0x138, R<u64>(device + 0x31d8));
    W<u32>(cull + 0x140, R<u32>(view + 0x18));
    W<u32>(cull + 0x144, R<u32>(view + 0x40));
    W<u32>(cull + 0x148, 0);
    W<u32>(cull + 0x14c, 0);
}

// ------------------------------------------------------------------------------------------------------------------------------- C8f: the tile light cull producer
// C8f (native plan/c8/c8f-dispatch-native-contract.md section 5; TLG_C8_PASSES=tile_cull with TLG_C8_MODE=verify|outcheck|pilot; default off, and not in `all`):
// the three dispatches of the tile light cull (S13) as explicit descriptions (Core::Vkb::Compute::DispatchDesc), issued with DispatchNative.
//   description  C8TcBuild, before the pass, from the body's own inputs: the shader of each dispatch (device + 0x1298 / 0x12a8 / 0x12b8), its group counts,
//                the SRVs (in0, in1, in2, the device's four shared views, the list pass's cull + 0x68) and UAVs (cull + 0x70 / 0x98 / 0x80, then + 0x20 /
//                0x48 / 0x50; initial counts none: ~0, as SetCsUavs(..., nullptr)) the body binds, the cull constants (cull + 0xa0, the constant buffer
//                object's size) as owned bytes naming the object (cull + 0x150), and every other slot of the compute tables (samplers, the other SRV, CB
//                and UAV slots with their initial counts) as the context holds them when the pass starts (nothing writes them during it). GDS base
//                ctx + 0x130b8.
//   pilot        CanDispatchNative on all three first (a refusal: the whole pass legacy). Then the body runs with its context setters and the constant
//                buffer's UpdateSubresource as they are (counted adapters: ctx_setter, update_subresource; the context the later passes find is the
//                legacy one by construction) and each dispatch replaced: the pending Maps taken (as TakeDispatch does before each dispatch), DispatchNative,
//                then what the captured dispatch leaves in the context and the engine's objects (DispatchContextEffects: stamps, a buffer UAV's
//                view + 0x84, ctx + 0x4f18, ctx + 0x34 / + 0x3c). A refusal at the first dispatch: that one and the rest legacy (the whole pass's
//                fallback); later: a legacy tail (leak gate). A Submit failure switches the family off.
//   verify       the body runs legacy with the compute reference sink. At each dispatch, before it: the candidate's draw path over a copy of the context
//                (DispatchContextEffects, object writes noted); after it: DescribeNative of the pre-built description, the reference's record when the
//                sink took one, and the boundary: the copy against the live context (bytes 0 .. 0x13100) and the noted object words against the objects
//                now. Paired by dispatch (the three in order).
//   outcheck     a sampled verify instance: the buffers behind the six UAV views (view + 0x30, the view's range) saved before the reference; after it R,
//                the buffers back, the three native dispatches, N (buffer targets: native_vkb_stream Outcheck, F6). TLG_C8_OUTCHECK_CONTROL=aa: the A/A
//                control: the "native" step is the legacy dispatches again (no sink), reported under view 0x7caa; any difference there is inherent to
//                the shaders (the list pass appends with atomics), before any native compare is trusted.
namespace CP = Core::Vkb::Compute;
namespace CG = Core::Vkb::Graphics;
namespace CC = Core::C8;

constexpr u32 C8TcCtxBytes = 0x13100;  // (the context words the backend reads end at + 0x130e8)
constexpr u64 C8TcSite = 0x01c98c50;   // RenderDev_TileLightCull (the engine function the dispatches belong to)
constexpr u64 C8TcView = 0x7c00, C8TcViewAA = 0x7caa; // outcheck Meta.view keys

CG::ObjectRef C8TcRef(u64 object) {
    if (object == 0) {
        return {};
    }
    return {.object = object, .id = R<u64>(object + 0x10), .pointer_gen = Core::Vkb::ObjectPointerGen(object)};
}
const char* C8TcWhy(CP::NativeWhy why) {
    static constexpr const char* names[] = {"vkb_not_ready", "vkb_no_shader", "vkb_variant_missing", "vkb_slot_missing", "vkb_flat_unresolved",
                                            "vkb_unsupported", "vkb_hand_over", "vkb_object_stale", "vkb_queue_mismatch", "vkb_zero_groups"};
    const u32 i = static_cast<u32>(why);
    return i < std::size(names) ? names[i] : "vkb_unknown";
}
CC::SideEffect C8TcEffect(u32 tag, const void* bytes, u32 size) {
    u32 low = 0;
    if (size <= 4) {
        std::memcpy(&low, bytes, size);
    } else {
        low = static_cast<u32>(CC::Hash64(bytes, size));
    }
    return {CC::Effect::Other, (u64{tag} << 32) | low};
}

struct C8TcArgs {
    u32 x{}, y{}, z{};
    bool fenced{};
};
/// One run of the family over the pass (render thread, thread-local): the pilot (role 1) or the verify reference (role 2)
struct C8TcRun {
    u32 role{0};
    u64 ctx{0};
    std::array<CP::DispatchDesc, 3> desc;
    std::array<C8TcArgs, 3> args{};
    u32 setters{0};
    // pilot
    bool native_off{false}, failed{false};
    u32 emitted{0}, legacy{0};
    const char* why{nullptr};
    // verify
    CC::PassRecord* ref{nullptr};
    CC::PassRecord ref_out, cand_out;
    size_t records_before{0};
    std::vector<u8> scratch;
    std::vector<std::pair<u64, u32>> writes;
    bool described_all{true}, unresolved{false};
    u32 captured{0}, issued{0};
    bool oc_poison{false}; // outcheck: this check's Meta::poison (a poison range was set: the final pass makes the frame's output)
    void Reset(u32 r, u64 c) {
        role = r, ctx = c, setters = 0;
        native_off = failed = false;
        emitted = legacy = 0;
        why = nullptr;
        ref = nullptr;
        ref_out = {}, cand_out = {};
        records_before = 0;
        writes.clear();
        described_all = true, unresolved = false;
        captured = issued = 0;
        oc_poison = false;
    }
};
thread_local C8TcRun t_c8_tc;

struct C8TcState {
    std::atomic<u64> seq{0};
    std::atomic<bool> disabled{false};
    std::atomic<u64> passes{0}, built{0}, native_passes{0}, native_dispatches{0}, submit_failed{0}, refused_at_first{0}, tail_passes{0}, tail_dispatches{0};
    std::atomic<u64> ref_issued{0}, ref_captured{0}, described{0}, describe_refused{0}, variant_missing{0}, unresolved{0};
    std::atomic<u64> boundary_dispatches{0}, boundary_differs{0}, object_words_differ{0};
    std::atomic<u64> adapter_setters{0}, adapter_update{0};
    std::atomic<u64> oc_seen{0}, oc_sampled{0}, oc_native_passes{0}, oc_aa_passes{0}, oc_aborted{0};
    std::array<std::atomic<u64>, static_cast<size_t>(CP::NativeWhy::Count)> refusals{}; // CanDispatchNative before the pass (pilot), by reason
    // the A/A question (c8f tcaa): per dispatch, the reference records that bind the GDS stand-in (an append counter there is state the six buffer targets do
    // not hold) and that carry GDS initial counts (state word 5: the counter base, only with inits)
    std::array<std::atomic<u64>, 3> ref_gds_bound{}, ref_gds_inits{};
    std::atomic<u64> oc_gds_targets{0}, oc_multiset_targets{0}, oc_describe_refused{0}, oc_final_native{0}, oc_final_legacy{0};
    nlohmann::json oc_last_targets = nlohmann::json::array(); // (mutex) the last check's targets: UAV index (0 .. 5: + 0x70, 0x98, 0x80, 0x20, 0x48, 0x50) or gds
    std::mutex mutex;
    std::map<u32, u64> diff_offsets; // the first differing context offset of a boundary difference -> dispatches (at most 64 offsets)
};
C8TcState& C8Tc() {
    static C8TcState state;
    return state;
}

struct C8TcOutcheckConfig {
    u64 every{32};
    bool control{false}, aa{false}, every_control{false};
    char control_kind{'1'};
    bool poison{true};             ///< TLG_C8_OUTCHECK_POISON (0 off; 1 / unset 0xdeadbeef; another number: that dword); the ranges: TLG_C8_TC_POISON
    u32 poison_value{0xdeadbeefu};
};
const C8TcOutcheckConfig& C8TcOC() {
    static const C8TcOutcheckConfig cfg = [] {
        C8TcOutcheckConfig c;
        if (const char* e = std::getenv("TLG_C8_OUTCHECK_EVERY"); e != nullptr && e[0] != 0) {
            c.every = std::max<u64>(std::strtoull(e, nullptr, 10), 1);
        }
        const std::string k = [] { const char* e = std::getenv("TLG_C8_OUTCHECK_CONTROL"); return e != nullptr ? std::string{e} : std::string{}; }();
        c.aa = k == "aa";
        c.control = !c.aa && !k.empty() && (k[0] == '1' || k[0] == '2' || k[0] == '3' || k[0] == '4');
        c.control_kind = c.control ? (k[0] == '4' ? '2' : k[0]) : '1';
        c.every_control = c.control && k[0] == '4';
        if (const char* e = std::getenv("TLG_C8_OUTCHECK_POISON"); e != nullptr && e[0] != 0) {
            const unsigned long long v = std::strtoull(e, nullptr, 0);
            c.poison = v != 0;
            c.poison_value = v > 1 ? static_cast<u32>(v) : 0xdeadbeefu;
        }
        CC::SetOutcheckReport(&Core::Vkb::Stream::Outcheck::Report);
        return c;
    }();
    return cfg;
}

/// The three descriptions from the body's inputs and the context as the pass starts (see the section's head). The cull constants must be written. Null: built.
const char* C8TcBuild(C8TcRun& run, u64 cull, u64 ctx, u64 in0, u64 in1, u64 in2) {
    const u64 device = Device();
    const u64 tiles = R<u64>(cull);
    const u64 constants = R<u64>(cull + 0x150);
    if (constants == 0) {
        return "no_constant_buffer";
    }
    const u32 cb_size = R<u32>(constants + 0x180);
    if (cb_size == 0 || cb_size > 0xb0) {
        return "constant_buffer_size"; // (the body fills 0xb0 bytes)
    }
    const std::array<u64, 8> srvs = {in0, in1, in2, R<u64>(device + 0x4458), R<u64>(device + 0x4448), R<u64>(device + 0x4460), R<u64>(device + 0x4468),
                                     R<u64>(cull + 0x68)};
    const std::array<std::array<u64, 3>, 2> uavs = {{{R<u64>(cull + 0x70), R<u64>(cull + 0x98), R<u64>(cull + 0x80)},
                                                     {R<u64>(cull + 0x20), R<u64>(cull + 0x48), R<u64>(cull + 0x50)}}};
    const std::array<u64, 3> shaders = {R<u64>(device + 0x1298), R<u64>(device + 0x12a8), R<u64>(device + 0x12b8)};
    run.args = {{{1, 1, 1, true}, {static_cast<u32>(tiles), static_cast<u32>(tiles >> 32), 1, true}, {R<u32>(cull + 0x58), static_cast<u32>(tiles >> 32), 1, false}}};
    const u32 gds_base = R<u32>(ctx + 0x130b8);
    for (u32 i = 0; i < 3; ++i) {
        if (shaders[i] == 0) {
            return "no_shader";
        }
        CP::DispatchDesc& d = run.desc[i];
        d.Clear();
        d.queue = CP::DispatchDesc::Queue::Graphics;
        d.fenced = run.args[i].fenced;
        d.x = run.args[i].x, d.y = run.args[i].y, d.z = run.args[i].z;
        d.cs = C8TcRef(shaders[i]);
        d.gds_base = gds_base;
        d.constants.assign(reinterpret_cast<const u8*>(cull + 0xa0), reinterpret_cast<const u8*>(cull + 0xa0) + cb_size);
        const u32 srv_count = i == 2 ? 8 : 7;
        for (u32 s = 0; s < 128; ++s) { // 1: shader resource views
            if (const u64 object = s < srv_count ? srvs[s] : R<u64>(ctx + 0x1980 + s * 8); object != 0) {
                d.slots.push_back({.kind = 1, .slot = static_cast<u8>(s), .object = C8TcRef(object)});
            }
        }
        for (u32 s = 0; s < 16; ++s) { // 2: samplers (the body binds none)
            if (const u64 object = R<u64>(ctx + 0x2000 + s * 8); object != 0) {
                d.slots.push_back({.kind = 2, .slot = static_cast<u8>(s), .object = C8TcRef(object)});
            }
        }
        d.slots.push_back({.kind = 3, .slot = 0, .cb = {.kind = CG::ConstRange::Kind::Owned, .offset = 0, .size = cb_size, .buffer = C8TcRef(constants)}});
        for (u32 s = 1; s < 16; ++s) { // 3: the other constant buffers (the engine's, bound where it renamed them)
            if (const u64 object = R<u64>(ctx + 0x500 + s * 8); object != 0) {
                d.slots.push_back({.kind = 3, .slot = static_cast<u8>(s), .cb = {.kind = CG::ConstRange::Kind::Engine, .buffer = C8TcRef(object)}});
            }
        }
        for (u32 s = 0; s < 8; ++s) { // 4: unordered access views
            const u64 object = s < 3 ? uavs[i == 2 ? 1 : 0][s] : R<u64>(ctx + 0x2098 + s * 8);
            if (object != 0) {
                d.slots.push_back({.kind = 4, .slot = static_cast<u8>(s), .object = C8TcRef(object), .initial_count = s < 3 ? ~0u : R<u32>(ctx + 0x20d8 + 4 * s)});
            }
        }
    }
    return nullptr;
}

/// The family's part of a dispatch of the body (before it). True: taken natively (the legacy dispatch is not made).
bool C8TcDispatch(C8TcRun& run, u32 i) {
    const C8TcArgs& a = run.args[i];
    if (run.role == 1) {
        if (run.native_off) {
            ++run.legacy;
            return false;
        }
        Core::NativeDraw::FlushPendingMaps(); // (TakeDispatch takes this thread's pending Map before each dispatch)
        if (!CP::DispatchNative(run.desc[i], CG::Site{.ghidra = C8TcSite, .family = static_cast<u8>(CC::Pass::TileCull)})) {
            CP::NativeWhy w{};
            run.why = run.why != nullptr ? run.why : CP::CanDispatchNative(run.desc[i], &w) ? "vkb_refused_at_dispatch" : C8TcWhy(w);
            run.native_off = true;
            ++run.legacy;
            return false; // (this dispatch and the rest of the pass legacy)
        }
        ++run.emitted;
        if ((CP::LastDispatchResult().outcome == Core::Vkb::Graphics::DrawOutcome::Dropped)) {
            run.failed = true; // (dropped while resolved, as a captured dispatch would be: not issued again; the rest legacy)
            run.native_off = true;
        }
        Core::NativeDraw::DispatchContextEffects(run.ctx, a.x, a.y, a.z, false, true);
        return true;
    }
    if (run.role == 2) {
        std::memcpy(run.scratch.data(), reinterpret_cast<const void*>(run.ctx), C8TcCtxBytes);
        run.writes.clear();
        Core::NativeDraw::DispatchContextEffects(reinterpret_cast<u64>(run.scratch.data()), a.x, a.y, a.z, false, false, &run.writes);
        run.records_before = run.ref->draws.size();
    }
    return false;
}

/// Verify, after the reference's dispatch `i`: the pair and the boundary entries
void C8TcAfter(C8TcRun& run, u32 i) {
    if (run.role != 2) {
        return;
    }
    C8TcState& z = C8Tc();
    ++run.issued;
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
    const CP::DispatchDesc& d = run.desc[i];
    bool have = CP::DescribeNative(d, described), placeholder = false; // (after the reference: it compiled the variant if the module had none)
    (have ? z.described : z.describe_refused).fetch_add(1, std::memory_order_relaxed);
    if (!have) {
        run.described_all = false;
        CP::NativeWhy w{};
        if (!CP::CanDispatchNative(d, &w) && w == CP::NativeWhy::VariantMissing && captured) {
            // the reference's variant exists now and the candidate's key still finds none: the keys differ (a mismatch, not unresolved)
            described = CC::DrawRecord{};
            const std::array<u32, 8> words = {0x10u, d.x, d.y, d.z, 0u, 0u, 0xffffffffu, 0xffffffffu};
            described.SetState(words.data(), static_cast<u32>(words.size()));
            described.args = {d.x, d.y, 0, d.z, CC::ArgsKind::Dispatch};
            placeholder = true;
            z.variant_missing.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (captured) {
        const CC::DrawRecord& r = run.ref->draws[run.records_before];
        bool gds = false;
        for (u32 b = 0; b < r.binding_count && b < r.bindings.size(); ++b) {
            gds |= r.bindings[b].slot == 0x700 && r.bindings[b].kind == static_cast<u8>(CC::BindKind::Other);
        }
        z.ref_gds_bound[i].fetch_add(gds ? 1 : 0, std::memory_order_relaxed);
        z.ref_gds_inits[i].fetch_add(r.state_count > 5 && r.state[5] != 0 ? 1 : 0, std::memory_order_relaxed);
    }
    if (captured && (have || placeholder)) {
        put(run.ref_out, run.ref->draws[run.records_before]);
        put(run.cand_out, described);
    } else {
        run.unresolved = true;
        z.unresolved.fetch_add(1, std::memory_order_relaxed);
    }
    // the boundary of this dispatch: the candidate's effects over the copy against the legacy dispatch's context, every byte; the engine objects' words
    z.boundary_dispatches.fetch_add(1, std::memory_order_relaxed);
    const u8* live = reinterpret_cast<const u8*>(run.ctx);
    const u8* cand = run.scratch.data();
    u32 cand_word = 0, ref_word = 0;
    if (std::memcmp(live, cand, C8TcCtxBytes) != 0) {
        u32 at = 0;
        while (at + 4 <= C8TcCtxBytes && std::memcmp(live + at, cand + at, 4) == 0) {
            at += 4;
        }
        std::memcpy(&cand_word, cand + at, 4);
        std::memcpy(&ref_word, live + at, 4);
        cand_word ^= 0x80000000u | at; // (the entry names the offset; the words differ)
        ref_word ^= 0x80000000u | at;
        z.boundary_differs.fetch_add(1, std::memory_order_relaxed);
        std::scoped_lock lock{z.mutex};
        if (z.diff_offsets.size() < 64 || z.diff_offsets.contains(at)) {
            ++z.diff_offsets[at];
        }
    }
    const u32 tag = 0x40000000u | 0x3c0000u | (i & 0xffffu);
    run.cand_out.effects.push_back(C8TcEffect(tag, &cand_word, 4));
    run.ref_out.effects.push_back(C8TcEffect(tag, &ref_word, 4));
    thread_local std::vector<u64> cand_words, ref_words; // (address, value) flat
    cand_words.clear(), ref_words.clear();
    for (const auto& [address, value] : run.writes) {
        cand_words.insert(cand_words.end(), {address, u64{value}});
        ref_words.insert(ref_words.end(), {address, u64{R<u32>(address)}});
    }
    if (cand_words != ref_words) {
        z.object_words_differ.fetch_add(1, std::memory_order_relaxed);
    }
    const u32 object_tag = 0x40000000u | 0x3d0000u | (i & 0xffffu);
    run.cand_out.effects.push_back(C8TcEffect(object_tag, cand_words.data(), static_cast<u32>(cand_words.size() * 8)));
    run.ref_out.effects.push_back(C8TcEffect(object_tag, ref_words.data(), static_cast<u32>(ref_words.size() * 8)));
}

/// The body after the constants: the constant block's update, the bindings, the three dispatches, the bindings cleared. `run` (C8f; null: legacy): the family
/// takes each dispatch (C8TcDispatch / C8TcAfter) and counts the setter calls.
void TileCullDispatches(u64 cull, u64 ctx_object, u64 in0, u64 in1, u64 in2, C8TcRun* run) {
    const u64 device = Device();
    const Context ctx{ctx_object};
    const u64 tiles = R<u64>(cull);
    const auto setter = [&] {
        if (run != nullptr) {
            ++run->setters;
        }
    };
    const auto dispatch = [&](u32 i, u32 x, u32 y, u32 z, bool fenced) {
        if (run != nullptr && C8TcDispatch(*run, i)) {
            return;
        }
        if (fenced) {
            ctx.Dispatch(x, y, z);
        } else {
            ctx.Dispatch58(x, y, z);
        }
        if (run != nullptr) {
            C8TcAfter(*run, i);
        }
    };
    const u64 constants = R<u64>(cull + 0x150);
    ctx.UpdateSubresource(constants, cull + 0xa0);
    ctx.SetCsConstants(0, 1, &constants);
    setter();
    const u64 shared[4] = {R<u64>(device + 0x4458), R<u64>(device + 0x4448), R<u64>(device + 0x4460), R<u64>(device + 0x4468)};
    {
        const u64 uavs[3] = {R<u64>(cull + 0x70), R<u64>(cull + 0x98), R<u64>(cull + 0x80)};
        ctx.SetCsUavs(0, 3, uavs, nullptr);
        const u64 inputs[7] = {in0, in1, in2, shared[0], shared[1], shared[2], shared[3]};
        ctx.SetCsResources(0, 7, inputs);
        ctx.SetCsShader(R<u64>(device + 0x1298)); // clear
        setter(), setter(), setter();
        dispatch(0, 1, 1, 1, true);
        ctx.SetCsShader(R<u64>(device + 0x12a8)); // per tile
        setter();
        dispatch(1, static_cast<u32>(tiles), static_cast<u32>(tiles >> 32), 1, true);
    }
    {
        const u64 uavs[3] = {R<u64>(cull + 0x20), R<u64>(cull + 0x48), R<u64>(cull + 0x50)};
        ctx.SetCsUavs(0, 3, uavs, nullptr);
        const u64 inputs[8] = {in0, in1, in2, shared[0], shared[1], shared[2], shared[3], R<u64>(cull + 0x68)};
        ctx.SetCsResources(0, 8, inputs);
        ctx.SetCsShader(R<u64>(device + 0x12b8)); // list pass
        setter(), setter(), setter();
        dispatch(2, R<u32>(cull + 0x58), static_cast<u32>(tiles >> 32), 1, false);
    }
    const u64 none[8] = {};
    ctx.SetCsUavs(0, 6, none, nullptr);
    ctx.SetCsResources(0, 8, none);
    ctx.SetCsShader(0);
    setter(), setter(), setter();
}

/// Outcheck, before the reference: the buffers (or texture views) behind the six UAV views saved. Null: not checked.
Core::Vkb::Stream::Outcheck::Check* C8TcOutcheckBegin(C8TcRun& run, u64 cull, const CC::PassIdentity& id, bool& control, bool& aa) {
    namespace O = Core::Vkb::Stream::Outcheck;
    C8TcState& z = C8Tc();
    const C8TcOutcheckConfig& cfg = C8TcOC();
    const u64 seen = z.oc_seen.fetch_add(1, std::memory_order_relaxed);
    if (seen >= 8 && seen % cfg.every != 0) {
        return nullptr;
    }
    aa = cfg.aa;
    if (!aa) {
        for (u32 i = 0; i < 3; ++i) {
            CP::NativeWhy w{};
            if (!CP::CanDispatchNative(run.desc[i], &w)) {
                O::Skip(C8TcWhy(w));
                return nullptr;
            }
        }
    }
    // does any of the three bind the GDS stand-in (an append counter): then the pass's counter range is a target too (saved, restored, compared), so that
    // the second pass (native, or A/A) appends from the same start. The descriptions say it (DescribeNative: the variant's GDS binding, slot 0x700).
    bool gds = false;
    for (u32 i = 0; i < 3; ++i) {
        thread_local CC::DrawRecord rec;
        rec = CC::DrawRecord{};
        if (!CP::DescribeNative(run.desc[i], rec)) {
            z.oc_describe_refused.fetch_add(1, std::memory_order_relaxed);
            O::Skip("describe_refused");
            return nullptr;
        }
        for (u32 b = 0; b < rec.binding_count && b < rec.bindings.size(); ++b) {
            gds |= rec.bindings[b].slot == 0x700 && rec.bindings[b].kind == static_cast<u8>(CC::BindKind::Other);
        }
    }
    // TLG_C8_TC_MULTISET="i:dwords,...": UAV target i (0 .. 5) compared in aligned segments of `dwords`, each as a sorted multiset (the tile lists' append
    // order), set from the A/A run's buffer diagnostics; every other target exact
    // "i:first+count": exact but for dwords [first, first + count), one multiset (the identified append list: 1:5376+5376); "i:dwords": aligned segments
    struct Ms {
        u32 segment{}, first{}, count{};
    };
    // TLG_C8_TC_POISON="i:first+count,...": the dwords of UAV target i both compared passes start as the poison (only a range the pass provably writes
    // whole: the append list, 1:5376+5376, after an A/A with it shows 0 different); every other dword starts both from the true pre-state. Unset: no poison.
    struct Pr {
        u32 first{}, count{};
    };
    static const std::array<Pr, 6> poison_ranges = [] {
        std::array<Pr, 6> m{};
        const char* e = std::getenv("TLG_C8_TC_POISON");
        for (const char* p = e; p != nullptr && *p != 0;) {
            char* end = nullptr;
            const unsigned long index = std::strtoul(p, &end, 10);
            if (end == p || *end != ':') {
                break;
            }
            const unsigned long a = std::strtoul(end + 1, &end, 10);
            if (*end != '+') {
                break;
            }
            const unsigned long b = std::strtoul(end + 1, &end, 10);
            if (index < 6) {
                m[index] = Pr{static_cast<u32>(a), static_cast<u32>(b)};
            }
            p = *end == ',' ? end + 1 : end;
        }
        return m;
    }();
    bool any_poison = false;
    static const std::array<Ms, 6> multiset = [] {
        std::array<Ms, 6> m{};
        const char* e = std::getenv("TLG_C8_TC_MULTISET");
        for (const char* p = e; p != nullptr && *p != 0;) {
            char* end = nullptr;
            const unsigned long index = std::strtoul(p, &end, 10);
            if (end == p || *end != ':') {
                break;
            }
            const unsigned long a = std::strtoul(end + 1, &end, 10);
            unsigned long b = 0;
            if (*end == '+') {
                b = std::strtoul(end + 1, &end, 10);
            }
            if (index < 6) {
                m[index] = b != 0 ? Ms{0, static_cast<u32>(a), static_cast<u32>(b)} : Ms{static_cast<u32>(a), 0, 0};
            }
            p = *end == ',' ? end + 1 : end;
        }
        return m;
    }();
    std::array<O::Target, 7> targets{};
    nlohmann::json described = nlohmann::json::array();
    u32 n = 0;
    u32 uav = 0;
    for (const u32 field : {0x70u, 0x98u, 0x80u, 0x20u, 0x48u, 0x50u}) {
        const u32 index = uav++;
        const u64 view = R<u64>(cull + field);
        if (view == 0) {
            continue;
        }
        O::Target t{};
        t.multiset_dwords = multiset[index].segment;
        t.multiset_first = multiset[index].first, t.multiset_count = multiset[index].count;
        t.label = index;
        if (cfg.poison && R<u32>(view + 0x44) == 1) { // (buffer targets only)
            t.poison_first = poison_ranges[index].first, t.poison_count = poison_ranges[index].count;
            any_poison |= t.poison_count != 0;
        }
        if (R<u32>(view + 0x44) == 1) { // a buffer view: its range of its buffer
            const u64 buffer = R<u64>(view + 0x30);
            const u64 bytes = buffer != 0 ? R<u32>(buffer + 0x180) : 0;
            u64 offset = 0, size = bytes;
            Core::Vkb::ViewRange(view, false, buffer, bytes, offset, size);
            if (buffer == 0 || size == 0) {
                O::Skip("uav_buffer_unknown");
                return nullptr;
            }
            t.buffer = buffer, t.offset = offset, t.size = size & ~u64{3};
        } else {
            t.view_id = R<u64>(view + 0x10); // (a texture UAV: the image form)
        }
        bool seen_before = false;
        for (u32 k = 0; k < n; ++k) {
            seen_before |= targets[k].view_id == t.view_id && targets[k].buffer == t.buffer && targets[k].offset == t.offset;
        }
        if (!seen_before) {
            targets[n++] = t;
            described.push_back({{"uav", index}, {"buffer", t.buffer}, {"offset", t.offset}, {"size", t.size}, {"view_id", t.view_id},
                                 {"multiset_dwords", t.multiset_dwords}, {"multiset_first", t.multiset_first}, {"multiset_count", t.multiset_count},
                                 {"poison_first", t.poison_first}, {"poison_count", t.poison_count}});
            z.oc_multiset_targets.fetch_add(t.multiset_dwords != 0 || t.multiset_count != 0 ? 1 : 0, std::memory_order_relaxed);
        }
    }
    if (gds) {
        const u32 base = R<u32>(run.ctx + 0x130b8);
        if (base + 32 <= (64u << 10)) {
            targets[n++] = O::Target{.offset = base, .size = 32, .gds = true}; // (the counters of UAV slots 0 .. 7: gds_base + 4 slot)
            described.push_back({{"gds", true}, {"offset", base}, {"size", 32}});
            z.oc_gds_targets.fetch_add(1, std::memory_order_relaxed);
        }
    }
    {
        std::scoped_lock lock{z.mutex};
        z.oc_last_targets = std::move(described);
    }
    const u64 k = z.oc_sampled.fetch_add(1, std::memory_order_relaxed);
    control = cfg.control && (cfg.every_control || k % 4 == 3);
    const O::Meta meta{.frame = Core::DebugServer::PresentCount(), .view = aa ? C8TcViewAA : C8TcView, .seq = id.frame, .control = control,
                       .poison = any_poison, .poison_value = cfg.poison_value};
    const char* why = nullptr;
    run.oc_poison = any_poison;
    return O::Begin(std::span<const O::Target>{targets.data(), n}, meta, why);
}

/// Outcheck, after the reference: R, the buffers back, the native dispatches (A/A: the legacy dispatches again, outside the sink), N
void C8TcOutcheckNative(C8TcRun& run, Core::Vkb::Stream::Outcheck::Check* check, bool control, bool aa, u64 cull, u64 ctx_object, u64 in0, u64 in1, u64 in2) {
    namespace O = Core::Vkb::Stream::Outcheck;
    C8TcState& z = C8Tc();
    O::Reference(check);
    const bool poison = run.oc_poison;
    // Poisoned checks (Meta::poison): Finish / Abort put the true pre-state back; the frame's output is then made once more from it: the native dispatches
    // (proven equal by this check unless it reports a difference) or, after a native failure and for A/A, the legacy dispatches (their context counters
    // + 0x34 / + 0x3c count once more; the rest of the context the same)
    const auto final_pass = [&](bool native) {
        if (!poison) {
            return;
        }
        if (native) {
            bool ok = true;
            for (u32 i = 0; i < 3 && ok; ++i) {
                Core::NativeDraw::FlushPendingMaps();
                ok = CP::DispatchNative(run.desc[i], CG::Site{.ghidra = C8TcSite, .family = static_cast<u8>(CC::Pass::TileCull)}) &&
                     !(CP::LastDispatchResult().outcome == Core::Vkb::Graphics::DrawOutcome::Dropped);
            }
            if (ok) {
                z.oc_final_native.fetch_add(1, std::memory_order_relaxed);
                return;
            }
        }
        TileCullDispatches(cull, ctx_object, in0, in1, in2, nullptr); // (the whole pass again: the clear first, so a partial native run is overwritten)
        z.oc_final_legacy.fetch_add(1, std::memory_order_relaxed);
    };
    if (aa) {
        TileCullDispatches(cull, ctx_object, in0, in1, in2, nullptr); // (the A/A control: a second legacy pass; its context counters + 0x34 / + 0x3c count twice)
        z.oc_aa_passes.fetch_add(1, std::memory_order_relaxed);
        O::Finish(check);
        final_pass(false);
        return;
    }
    const char kind = C8TcOC().control_kind;
    std::vector<u8>& flip = run.desc[0].constants;
    const bool flipped = control && kind == '1' && !flip.empty();
    const u32 skip_from = control && kind == '2' ? 0u : control && kind == '3' ? 1u : ~0u;
    const u32 skip_to = control && kind == '2' ? 3u : control && kind == '3' ? 2u : 0u;
    if (flipped) {
        flip[0] ^= 0x01;
    }
    bool failed = false;
    u32 emitted = 0;
    for (u32 i = 0; i < 3; ++i) {
        if (i >= skip_from && i < skip_to) {
            continue;
        }
        Core::NativeDraw::FlushPendingMaps();
        if (!CP::DispatchNative(run.desc[i], CG::Site{.ghidra = C8TcSite, .family = static_cast<u8>(CC::Pass::TileCull)}) ||
            (CP::LastDispatchResult().outcome == Core::Vkb::Graphics::DrawOutcome::Dropped)) {
            failed = true;
            break;
        }
        ++emitted;
    }
    if (flipped) {
        flip[0] ^= 0x01;
    }
    if (failed) {
        z.oc_aborted.fetch_add(1, std::memory_order_relaxed);
        O::Abort(check, emitted == 0 && skip_from != 0 ? "native_refused_at_dispatch" : "native_failed");
        final_pass(false);
        return;
    }
    z.oc_native_passes.fetch_add(1, std::memory_order_relaxed);
    O::Finish(check);
    final_pass(true);
}

/// The pass under the family (the cull constants written by the caller). Always completes the pass: natively, or legacy with a fallback reason.
void C8TileCull(u64 cull, u64 ctx_object, u64 in0, u64 in1, u64 in2) {
    C8TcState& z = C8Tc();
    z.passes.fetch_add(1, std::memory_order_relaxed);
    CC::Count(CC::Pass::TileCull, CC::Counter::ViewsAttempted);
    const auto legacy = [&](const char* why) {
        CC::Fallback(CC::Pass::TileCull, why);
        CC::NoteCoverage(CC::Pass::TileCull, 0, 3, false, 0);
        TileCullDispatches(cull, ctx_object, in0, in1, in2, nullptr);
    };
    if (z.disabled.load(std::memory_order_relaxed)) {
        return legacy("family_disabled");
    }
    if (!CC::Live()) {
        return legacy("live_off");
    }
    C8TcRun& run = t_c8_tc;
    run.Reset(0, ctx_object);
    if (const char* why = C8TcBuild(run, cull, ctx_object, in0, in1, in2); why != nullptr) {
        return legacy(why);
    }
    z.built.fetch_add(1, std::memory_order_relaxed);
    if (CC::PilotOn(CC::Pass::TileCull)) {
        for (u32 i = 0; i < 3; ++i) {
            CP::NativeWhy w{};
            if (!CP::CanDispatchNative(run.desc[i], &w)) {
                z.refusals[static_cast<u32>(w)].fetch_add(1, std::memory_order_relaxed);
                return legacy(C8TcWhy(w));
            }
        }
        run.role = 1;
        TileCullDispatches(cull, ctx_object, in0, in1, in2, &run);
        if (run.emitted == 0) {
            // refused at its first dispatch: the whole pass went the legacy way (its setters and constant update are the legacy body's own)
            z.refused_at_first.fetch_add(1, std::memory_order_relaxed);
            CC::Fallback(CC::Pass::TileCull, run.why != nullptr ? run.why : "vkb_refused_at_dispatch");
            CC::NoteCoverage(CC::Pass::TileCull, 0, 3, false, 0);
            return;
        }
        CC::NoteAdapter(CC::Pass::TileCull, CC::AdapterKind::CtxSetter, run.setters);
        CC::NoteAdapter(CC::Pass::TileCull, CC::AdapterKind::UpdateSubresource, 1);
        z.adapter_setters.fetch_add(run.setters, std::memory_order_relaxed);
        z.adapter_update.fetch_add(1, std::memory_order_relaxed);
        z.native_dispatches.fetch_add(run.emitted, std::memory_order_relaxed);
        if (run.legacy != 0) {
            z.tail_passes.fetch_add(1, std::memory_order_relaxed);
            z.tail_dispatches.fetch_add(run.legacy, std::memory_order_relaxed);
            CC::NoteLegacy(CC::Pass::TileCull, CC::LegacyKind::Recapture, run.legacy, CC::LegacyScope::NativeInstance); // (the leak gate)
        }
        CC::Count(CC::Pass::TileCull, CC::Counter::ViewsEligible);
        CC::Count(CC::Pass::TileCull, CC::Counter::DrawsNative, run.emitted);
        if (run.failed) {
            z.submit_failed.fetch_add(1, std::memory_order_relaxed);
            z.disabled.store(true, std::memory_order_relaxed);
        } else if (run.legacy == 0) {
            z.native_passes.fetch_add(1, std::memory_order_relaxed);
            CC::Count(CC::Pass::TileCull, CC::Counter::ViewsExecutedNative);
        }
        CC::NoteCoverage(CC::Pass::TileCull, 0, 3, true, run.emitted);
        return;
    }
    // Verify (outcheck included)
    const CC::PassIdentity id{.pass = CC::Pass::TileCull, .image = 0, .epoch = 0, .frame = z.seq.fetch_add(1, std::memory_order_relaxed), .view = 0, .pass_index = 0};
    CC::PassRecord ref;
    ref.id = id;
    run.role = 2;
    run.ref = &ref;
    run.ref_out.id = id;
    run.cand_out.id = id;
    run.scratch.resize(C8TcCtxBytes);
    bool oc_control = false, oc_aa = false;
    Core::Vkb::Stream::Outcheck::Check* const oc = CC::OutcheckOn(CC::Pass::TileCull) ? C8TcOutcheckBegin(run, cull, id, oc_control, oc_aa) : nullptr;
    {
        struct SinkScope {
            explicit SinkScope(CC::PassRecord* r) { CP::SetReferenceSink(r); }
            ~SinkScope() { CP::SetReferenceSink(nullptr); }
        } sink_scope{&ref};
        TileCullDispatches(cull, ctx_object, in0, in1, in2, &run);
    }
    if (oc != nullptr) {
        C8TcOutcheckNative(run, oc, oc_control, oc_aa, cull, ctx_object, in0, in1, in2);
    }
    z.ref_issued.fetch_add(run.issued, std::memory_order_relaxed);
    z.ref_captured.fetch_add(run.captured, std::memory_order_relaxed);
    CC::Count(CC::Pass::TileCull, CC::Counter::DrawsReference, run.issued);
    if (run.captured != ref.draws.size() || run.issued != 3) {
        run.unresolved = true; // (records the hook did not see issued, or a dispatch it did not see: not expected)
    }
    run.ref_out.unresolved = run.unresolved;
    run.cand_out.unresolved = run.unresolved;
    const bool described_all = run.described_all;
    CC::Submit(CC::Side::Reference, std::move(run.ref_out));
    CC::Submit(CC::Side::Candidate, std::move(run.cand_out));
    if (described_all) {
        CC::Count(CC::Pass::TileCull, CC::Counter::ViewsEligible);
        CC::Count(CC::Pass::TileCull, CC::Counter::DrawsNative, 3);
        CC::NoteCoverage(CC::Pass::TileCull, 0, 3, true, 3);
    } else {
        CC::Fallback(CC::Pass::TileCull, "vkb_describe_refused"); // (the reference ran: it was the fallback)
        CC::NoteCoverage(CC::Pass::TileCull, 0, 3, false, 0);
    }
}

void TileLightCullBody(u64 cull, u64 ctx_object, u64 in0, u64 in1, u64 in2, u64 view, u64 frame) {
    TileCullConstants(cull, view, frame);
    TileCullDispatches(cull, ctx_object, in0, in1, in2, nullptr);
}
} // namespace

nlohmann::json C8TileCullReport() {
    C8TcState& z = C8Tc();
    const auto v = [](const std::atomic<u64>& a) { return a.load(std::memory_order_relaxed); };
    nlohmann::json refusals = nlohmann::json::object(), offsets = nlohmann::json::object();
    for (u32 w = 0; w < z.refusals.size(); ++w) {
        if (const u64 n = v(z.refusals[w]); n != 0) {
            refusals[C8TcWhy(static_cast<CP::NativeWhy>(w))] = n;
        }
    }
    {
        std::scoped_lock lock{z.mutex};
        for (const auto& [at, n] : z.diff_offsets) {
            char key[16];
            std::snprintf(key, sizeof(key), "0x%x", at);
            offsets[key] = n;
        }
    }
    return {{"disabled_by_submit_failure", z.disabled.load(std::memory_order_relaxed)},
            {"passes", v(z.passes)},
            {"built", v(z.built)},
            {"pilot", {{"passes_native", v(z.native_passes)}, {"dispatches_native", v(z.native_dispatches)}, {"submit_failed", v(z.submit_failed)},
                       {"refused_at_first_dispatch", v(z.refused_at_first)}, {"legacy_tail_passes", v(z.tail_passes)}, {"legacy_tail_dispatches", v(z.tail_dispatches)},
                       {"refusals_before_pass", refusals}}},
            {"adapters", {{"ctx_setter_calls", v(z.adapter_setters)}, {"update_subresource", v(z.adapter_update)}}},
            {"verify", {{"reference_dispatches_issued", v(z.ref_issued)}, {"reference_dispatches_captured", v(z.ref_captured)},
                        {"candidate_described", v(z.described)}, {"candidate_refused", v(z.describe_refused)},
                        {"candidate_variant_missing_as_mismatch", v(z.variant_missing)}, {"dispatches_unresolved", v(z.unresolved)},
                        {"boundary_dispatches", v(z.boundary_dispatches)}, {"boundary_context_differs", v(z.boundary_differs)},
                        {"boundary_first_differing_offsets", offsets}, {"boundary_object_words_differ", v(z.object_words_differ)}}},
            {"outcheck", {{"passes_seen", v(z.oc_seen)}, {"sampled", v(z.oc_sampled)}, {"native_passes", v(z.oc_native_passes)},
                          {"aa_control_passes", v(z.oc_aa_passes)}, {"aborted", v(z.oc_aborted)}, {"gds_targets", v(z.oc_gds_targets)},
                          {"multiset_targets", v(z.oc_multiset_targets)}, {"describe_refused", v(z.oc_describe_refused)},
                          {"poison_value", C8TcOC().poison ? C8TcOC().poison_value : 0u}, {"final_pass_native", v(z.oc_final_native)},
                          {"final_pass_legacy", v(z.oc_final_legacy)},
                          {"last_targets", [&] {
                              std::scoped_lock lock{z.mutex};
                              return z.oc_last_targets;
                          }()}}},
            {"reference_gds", {{"bound_by_dispatch", {v(z.ref_gds_bound[0]), v(z.ref_gds_bound[1]), v(z.ref_gds_bound[2])}},
                               {"initial_counts_by_dispatch", {v(z.ref_gds_inits[0]), v(z.ref_gds_inits[1]), v(z.ref_gds_inits[2])}}}}};
}

u64 PS4_SYSV_ABI ShadowViewPass(u64 pass, u64 ctx_object, u64 frame, u64 view, u64 scene, u64, u64, u64) {
    if (LegacyOn() || VerifyOn("sv")) {
        return 0;
    }
    const Context ctx{ctx_object};
    const u64 device = Device();
    Lock(pass + 0x4004);
    const u32 points = R<u32>(pass + 0x4000);
    if (points != 0) {
        u64 mapped[2] = {}; // the engine's mapped record is 16 bytes (pointer, row pitch, depth pitch)
        using Map = s32(PS4_SYSV_ABI*)(u64, u64, u32, u32, u32, u32, u64*);
        const s32 mapped_ok = reinterpret_cast<Map>(ctx.Slot(0x98))(ctx_object, R<u64>(pass + 0x4180), 0, 4, 0, points << 4, mapped);
        if (mapped_ok >= 0) {
            std::memcpy(reinterpret_cast<void*>(mapped[0]), reinterpret_cast<const void*>(frame + 0x29e20), 0x10ull * points);
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u32)>(ctx.Slot(0xc8))(ctx_object, R<u64>(pass + 0x4180), 0);
        } else {
            sv_map_failed.fetch_add(1, std::memory_order_relaxed);
        }
        for (u32 k = 0; k < 4; ++k) {
            W<u32>(pass + 0x4160 + 4 * k, points);
        }
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u32, u64)>(Global(0x01c70cc0))(device, ctx_object, 1, scene); // the environment textures, compute stage
        {
            const u64 target_set = R<u64>(view + 0x38);
            const u64 inputs[7] = {R<u64>(R<u64>(R<u64>(view + 0x20) + 0x20) + 0x48), R<u64>(device + 0x4448), R<u64>(device + 0x4458), R<u64>(target_set + 0x18),
                                   R<u64>(device + 0x87e8), R<u64>(device + 0x4460), R<u64>(target_set + 0x38)};
            ctx.SetCsResources(0x20, 7, inputs);
        }
        ShadowViewRows([&](u32 slot, const float* matrix, const u32* words, bool regular) {
            std::memcpy(reinterpret_cast<void*>(pass + 0x4010 + 0x40ull * slot), matrix, 0x40);
            std::memcpy(reinterpret_cast<void*>(pass + 0x4110 + 0x10ull * slot), words, 0x10);
            sv_views.fetch_add(1, std::memory_order_relaxed);
            if (!regular) {
                sv_singular.fetch_add(1, std::memory_order_relaxed);
            }
        });
        W<u64>(pass + 0x4150, R<u64>(R<u64>(R<u64>(scene + 0x448) + 0x2c8) + 0x28)); // the scene target size
        W<u64>(pass + 0x4158, 0);
        const u64 constants = R<u64>(pass + 0x4170);
        ctx.UpdateSubresource(constants, pass + 0x4010);
        ctx.SetCsConstants(0xb, 1, &constants);
        const u64 inputs[6] = {R<u64>(device + 0x41b0), R<u64>(device + 0x4188), R<u64>(device + 0x4190), R<u64>(device + 0x4198), R<u64>(device + 0x41a0),
                               R<u64>(pass + 0x4188)};
        ctx.SetCsResources(100, 6, inputs);
        ctx.SetCsShader(R<u64>(device + 0x10b8));
        u64 uav = R<u64>(pass + 0x4198);
        ctx.SetCsUavs(0, 1, &uav, nullptr);
        ctx.Dispatch((points + 0x3f) >> 6, 1, 1);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(ctx.Slot(0xa0))(ctx_object);
        uav = 0;
        ctx.SetCsUavs(0, 1, &uav, nullptr);
        sv_points.fetch_add(points, std::memory_order_relaxed);
    }
    Unlock(pass + 0x4004);
    sv_calls.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

u64 PS4_SYSV_ABI ShadowViewVerify(GuestHooks::MidContext* c) {
    // the engine's pass after its shadow view loop (0x01c44e03): r13 = the pass object
    if (!VerifyOn("sv")) {
        return 0;
    }
    const u64 pass = c->r13;
    ShadowViewRows([&](u32 slot, const float* matrix, const u32* words, bool) {
        for (u32 k = 0; k < 16; ++k) {
            if (std::bit_cast<u32>(matrix[k]) != R<u32>(pass + 0x4010 + 0x40ull * slot + 4 * k)) {
                svv_words_differ.fetch_add(1, std::memory_order_relaxed);
            }
        }
        for (u32 k = 0; k < 4; ++k) {
            if (words[k] != R<u32>(pass + 0x4110 + 0x10ull * slot + 4 * k)) {
                svv_words_differ.fetch_add(1, std::memory_order_relaxed);
            }
        }
        svv_views.fetch_add(1, std::memory_order_relaxed);
    });
    svv_calls.fetch_add(1, std::memory_order_relaxed);
    return 0;
}

u64 PS4_SYSV_ABI VolumeListPass(u64 ctx_object, u64 scene, u64, u64, u64, u64, u64, u64) {
    if (LegacyOn() || VerifyOn("vl")) {
        return 0;
    }
    const u64 list = R<u64>(Global(0x069f53e8));
    vl_calls.fetch_add(1, std::memory_order_relaxed);
    if (list == 0 || R<u64>(list + 0x80) == 0) {
        return 1;
    }
    const float parameter = R<float>(R<u64>(R<u64>(scene + 0x448) + 0x2b0) + 0x158);
    Lock(list + 0xc4); // the array's lock (released below)
    // objects queued for removal (+ 0xa0): the last reference dropped, others back to the active list
    for (u64 object = R<u64>(list + 0xa0); object != 0;) {
        const u64 next = R<u64>(object + 0x238);
        ListUnlink(object);
        if (R<u32>(object + 8) == 1) {
            ReleaseRef32(object);
        } else {
            ListPushFront(list + 0xa8, object);
            ArrayAppend(list, object);
        }
        object = next;
    }
    Lock(list + 0xcc);
    // new objects (+ 0x98): ones nobody else holds go to the free list, others are made active
    for (u64 object = R<u64>(list + 0x98); object != 0;) {
        const u64 next = R<u64>(object + 0x238);
        ListUnlink(object);
        if (R<u32>(object + 8) == 1) {
            ListPushFront(list + 0xa0, object);
        } else {
            ListPushFront(list + 0xa8, object);
            ArrayAppend(list, object);
            vl_added.fetch_add(1, std::memory_order_relaxed);
        }
        object = next;
    }
    Unlock(list + 0xcc);
    // active objects nobody else holds any more: to the free list, out of the array (swap with the last)
    u32 end = R<u32>(list + 0xb8);
    for (u32 i = 0; i < end; ++i) {
        const u64 object = R<u64>(R<u64>(list + 0xb0) + 8ull * static_cast<s32>(i));
        if (R<u32>(object + 8) != 1) {
            continue;
        }
        ListUnlink(object);
        ListPushFront(list + 0xa0, object);
        const u32 count = R<u32>(list + 0xb8);
        if (i < count - 1) {
            W<u64>(R<u64>(list + 0xb0) + 8ull * i, R<u64>(R<u64>(list + 0xb0) + 8ull * (count - 1)));
        }
        W<u32>(list + 0xb8, R<u32>(list + 0xb8) - 1);
        --end;
        --i;
        vl_removed.fetch_add(1, std::memory_order_relaxed);
    }
    W<u32>(list + 0xc8, R<u32>(list + 0xb8));
    Unlock(list + 0xc4);
    const float before = R<float>(list + 0xd0);
    const bool changed = parameter < before || parameter > before; // the engine's ucomiss / jne: NaN counts as equal
    if (!changed && R<u64>(list + 0xa8) == 0 && R<u8>(scene + 0xa49) == 0) {
        return 1;
    }
    W<float>(list + 0xd0, parameter);
    for (u64 object = R<u64>(list + 0xa8); object != 0; object = R<u64>(object + 0x238)) {
        if ((R<u8>(object + 0x24) & 1) != 0 && (R<u8>(object + 0x24b) & 0x10) == 0) {
            VolumeRow(object, list + 0x10);
            vl_rows.fetch_add(1, std::memory_order_relaxed);
        }
    }
    const Context ctx{ctx_object};
    const u64 device = Device();
    ctx.UpdateSubresource(R<u64>(list + 0x80), list + 0x10);
    u64 constants = R<u64>(list + 0x80), uav = R<u64>(R<u64>(list + 0x90) + 0x50), input = R<u64>(device + 0x41b0);
    ctx.SetCsConstants(10, 1, &constants);
    ctx.SetCsUavs(0, 1, &uav, nullptr);
    ctx.SetCsResources(0, 1, &input);
    ctx.SetCsShader(R<u64>(device + 0x10a8));
    ctx.Dispatch58(1, R<u32>(list + 4), 1);
    constants = uav = input = 0;
    ctx.SetCsConstants(10, 1, &constants);
    ctx.SetCsUavs(0, 1, &uav, nullptr);
    ctx.SetCsResources(0, 1, &input);
    vl_dispatches.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

u64 PS4_SYSV_ABI VolumeListVerify(GuestHooks::MidContext* c) {
    // the engine's pass before its UpdateSubresource (0x01ee4cfa): r8 = the volume list; our row from the same active list
    if (!VerifyOn("vl")) {
        return 0;
    }
    const u64 list = c->r8;
    u8 row[0x70];
    std::memcpy(row, reinterpret_cast<const void*>(list + 0x10), sizeof(row));
    for (u64 object = R<u64>(list + 0xa8); object != 0; object = R<u64>(object + 0x238)) {
        if ((R<u8>(object + 0x24) & 1) != 0 && (R<u8>(object + 0x24b) & 0x10) == 0) {
            VolumeRow(object, reinterpret_cast<u64>(row));
        }
    }
    for (u32 k = 0; k < sizeof(row); k += 4) {
        if (std::memcmp(row + k, reinterpret_cast<const void*>(list + 0x10 + k), 4) != 0) {
            vlv_words_differ.fetch_add(1, std::memory_order_relaxed);
        }
    }
    vlv_calls.fetch_add(1, std::memory_order_relaxed);
    return 0;
}


namespace {
std::atomic<u64> pf_calls{0}, pf_engine_variant{0}, pf_skipped{0}, pf_mode[4]{}, pf_exposure{0}, pf_bloom{0}, pf_lens{0};

/// A 64-bit counted engine object (+ 8): its two size words (+ 0x180 / + 0x184) read under one held reference, as the engine reads them.
std::pair<u32, u32> HeldSize(u64 object) {
    std::atomic_ref<s64> refs(*reinterpret_cast<s64*>(object + 8));
    refs.fetch_add(1);
    const std::pair<u32, u32> size{R<u32>(object + 0x180), R<u32>(object + 0x184)};
    if (refs.fetch_sub(1) == 1) {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Virtual(object, 0x10))(object);
    }
    return size;
}
u64 GpuTextureView(u64 device, u64 texture) {
    const u64 holder = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64)>(Global(0x01c59060))(device, texture);
    return holder != 0 ? R<u64>(holder + 0x48) : 0;
}
u32 DivUp8(u32 v) {
    return (v >> 3) + ((v & 7) != 0 ? 1 : 0);
}

/// The post filter's final shader variant: the key from the frame's filter flags and the mode, the device's variant list for the mode (+ 0x18b0 + 0x38 m).
/// Returns the shader, or 0 when the variant is not built yet (the engine's function builds it).
u64 PostVariantShader(u64 device, u32 flags, u32 mode) {
    u32 f = mode == 3 ? flags : (flags | 0x200);
    if (mode == 0) {
        f &= ~0x10u;
    }
    const u32 low = ((f * 2) & 0x40) | ((f * 2) & 0x20) | (f & 0xb);
    const u32 high = (f >> 2) & 0x10;
    u32 key = ((f >> 1) & 0x380) | ((f & 0x80) != 0 ? low + high + 4 : low + high);
    switch (mode) {
    case 0:
        key &= 0x3f0;
        break;
    case 1:
        key &= 0x287;
        break;
    case 2:
        key &= 0x28e;
        break;
    case 3:
        key &= 0x2a0;
        break;
    default:
        break;
    }
    const u64 table = device + 0x18b0 + 0x38ull * mode;
    for (u32 i = 0; i < R<u32>(table + 8); ++i) {
        const u64 entry = R<u64>(R<u64>(table) + 8ull * static_cast<s32>(i));
        if (R<u32>(entry + 0x40) == key) {
            return R<u32>(entry + 0x30) == 0 ? R<u64>(entry + 0x28) : R<u64>(device + 0x1008 + 0x10ull * R<u32>(device + 0x18d0 + 0x38ull * mode));
        }
    }
    return 0;
}

struct PostInputs {
    u64 set, env;
    u32 flags;
    u64 a, b;
};
/// The post filter's inputs: the view's tile cull set, the environment, the filter flags; false when post filtering is off (no first / second target).
bool PostFilterInputs(u64 device, u64 view, u32 second, PostInputs& in) {
    in.set = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64)>(Global(0x01c58e50))(device, R<u64>(view + 0x290));
    in.env = R<u64>(R<u64>(view + (second != 0 ? 0x448 : 0x450)) + 0x2b0);
    in.flags = R<u32>(in.set + 0x5c);
    if (in.flags == 0) {
        in.flags = R<u32>(in.env + 0x2e4);
    }
    if (R<u8>(device + 0x18a51) != 0) {
        in.flags |= 0x400;
    }
    if (TlgSettings::Get().dof.load(std::memory_order_relaxed) == 0) {
        in.flags &= ~0x20u; // the menu's depth of field at 0 %: its two passes are not run and the last filter takes the scene itself (until now the setting did nothing here)
    }
    in.a = R<u64>(device + 0x2e0);
    if (in.a == 0) {
        return false;
    }
    in.b = R<u64>(R<u64>(R<u64>(device + (second != 0 ? 0x3a8 : 0x3b0)) + 0x50) + 0x48);
    return in.b != 0;
}

void PostFilterBody(u64 out, u64 device, u64 ctx_object, u64 view, u32 mode, u32 second, u64 shader) {
    const Context ctx{ctx_object};
    std::memset(reinterpret_cast<void*>(out), 0, 0x18);
    PostInputs in{};
    if (!PostFilterInputs(device, view, second, in)) {
        return;
    }
    const auto fence = [&] { return reinterpret_cast<u64(PS4_SYSV_ABI*)(u64)>(ctx.Slot(0xa8))(ctx_object); };
    const auto limits = [&](u32 value) {
        if (reinterpret_cast<u8(PS4_SYSV_ABI*)(u64)>(ctx.Slot(0xc0))(ctx_object) == 0) {
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, u32)>(ctx.Slot(0xb8))(ctx_object, value, 0, 0);
        }
    };
    const auto samplers = [&](u32 first, u32 count, const u64* items) {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, const u64*)>(ctx.Slot(0x30))(ctx_object, first, count, items);
    };
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u32)>(Global(0x01c92420))(device + 0x2910, ctx_object, view, second); // environment constants
    const u64 post = R<u64>(in.set + 0x48);
    const u64 target = R<u64>(post + 0x1518);
    // the scene inputs: [exposure, scene colour, environment A, environment B] and [first, second target]
    u64 scene[4] = {0, R<u64>(R<u64>(R<u64>(R<u64>(in.set + 0x50) + 0x28) + 0x28) + 0x48), GpuTextureView(device, R<u64>(in.env + 0x100)),
                    GpuTextureView(device, R<u64>(in.env + 0x108))};
    if ((in.flags & 0x20) != 0 && R<u32>(in.env + 0x2e0) == 1) {
        u32 index = R<u32>(device + 0x8918);
        if ((R<u8>(in.env + 0x2e8) & 2) != 0) {
            index ^= 1;
        }
        scene[0] = R<u64>(R<u64>(device + 0x8920 + 8ull * index) + 0x48);
    }
    u64 targets[2] = {in.a, in.b};
    const u64 none[8] = {};
    const u64 shared_constants[10] = {R<u64>(device + 0x2bc0), R<u64>(device + 0x2d00), R<u64>(device + 0x2db0), 0, R<u64>(device + 0x2e10),
                                      R<u64>(device + 0x3170), R<u64>(device + 0x3240), R<u64>(device + 0x34b0), R<u64>(device + 0x3500),
                                      R<u64>(device + 0x3640)};
    const bool own = PostOwn::Mode() && !NativeCtxTrace::Active() && (mode == 0 || mode == 3);
    if (own) PostOwn::Prepare({device,ctx_object,view,post,in.a,in.b,scene[0],scene[1],scene[2],scene[3],mode,in.flags,second});
    const auto dispatch = [&](u32 step, u64 cs, u32 x, u32 y, u32 z) {
        if (own && PostOwn::Dispatch(step,cs,x,y)) return;
        ctx.Dispatch(x,y,z);
        if (own) PostOwn::AfterGame();
    };
    if (mode == 0) {
        // the luminance histogram
        u64 uav = R<u64>(post + 0x10), input = in.a;
        ctx.SetCsUavs(0, 1, &uav, nullptr);
        ctx.SetCsResources(0, 1, &input);
        ctx.SetCsShader(R<u64>(device + 0x1328));
        ctx.Dispatch(0x10, 0x10, 1);
        uav = input = 0;
        ctx.SetCsUavs(0, 1, &uav, nullptr);
        ctx.SetCsResources(0, 1, &input);
        pf_exposure.fetch_add(1, std::memory_order_relaxed);
        if ((in.flags & 0x10) != 0) {
            // the bloom chain: a pass over the scene, then per level down and up
            limits(0x5a);
            u64 colour = R<u64>(device + 0x2e8);
            if (colour == 0) {
                colour = R<u64>(device + 0x2e0);
            }
            const u32 wide = R<u32>(in.env + 0x2f4);
            const u64 constants[2] = {R<u64>(post + 0x2d0), R<u64>(post + 0x2f0)};
            ctx.SetCsConstants(0, 2, constants);
            const u64 sampler = R<u64>(device + 0x3bb0);
            samplers(0, 1, &sampler);
            const u64 size = R<u64>(post + 0x170);
            std::memcpy(reinterpret_cast<void*>(post + 0x2e0), reinterpret_cast<const void*>(device + 0x3270), 0x10);
            ctx.UpdateSubresource(R<u64>(post + 0x2f0), post + 0x2e0);
            W<u8>(Global(0x06af6af4), wide != 0 ? 1 : 0);
            W<u64>(post + 0x2c0, size);
            W<u64>(post + 0x2c8, 0);
            ctx.UpdateSubresource(R<u64>(post + 0x2d0), post + 0x2c0);
            {
                const u64 alternative = R<u64>(device + 0x4080);
                const u64 inputs[5] = {colour, 0, R<u64>(R<u64>(R<u64>(in.set) + 0x38) + 0x48), R<u64>(device + 0x4060), alternative != 0 ? alternative : colour};
                if (own) PostOwn::Pyramid(inputs,wide);
                ctx.SetCsResources(0, 5, inputs);
                u64 uavs[5];
                std::memcpy(uavs, reinterpret_cast<const void*>(post + 0x148), sizeof(uavs));
                ctx.SetCsUavs(0, 5, uavs, nullptr);
            }
            const u32 variant = (R<u8>(Global(0x06af6af4)) & 1) != 0 ? 0x31 : (R<u8>(device + 0x18a51) != 0 ? 0x2f : 0x2e);
            ctx.SetCsShader(R<u64>(device + 0x1008 + 0x10ull * variant));
            const u32 w0 = static_cast<u32>(size), h0 = static_cast<u32>(size >> 32);
            dispatch(0, R<u64>(device + 0x1008 + 0x10ull * variant), (w0 >> 4) + ((w0 & 0xe) != 0 ? 1 : 0), (h0 >> 4) + ((h0 & 0xe) != 0 ? 1 : 0), 1);
            ctx.SetCsResources(0, 5, none);
            ctx.SetCsUavs(0, 5, none, nullptr);
            const u32 levels = (wide != 0 ? 1 : 0) + 4;
            const u64 base = post + 0x280 + 8ull * (levels - 1);
            u32 site = 1;
            for (u32 count = levels, step = 0; count != 0; --count, ++step) {
                const u32 level = count - 1;
                const u32 w = w0 >> level, h = h0 >> level;
                W<u32>(post + 0x2c0, w);
                W<u32>(post + 0x2c4, h);
                W<u32>(post + 0x2c8, level);
                W<u32>(post + 0x2cc, count);
                ctx.UpdateSubresource(R<u64>(post + 0x2d0), post + 0x2c0);
                const u64 at = base - 8ull * step;
                const u32 gx = DivUp8(w), gy = DivUp8(h);
                u64 uav = 0;
                if (step != 0) {
                    uav = R<u64>(at);
                    ctx.SetCsUavs(0, 1, &uav, nullptr);
                    const u64 inputs[2] = {R<u64>(post + 0x118), R<u64>(post + 0x180)};
                    ctx.SetCsResources(0, 2, inputs);
                    ctx.SetCsShader(R<u64>(device + 0x1308));
                    dispatch(site++, R<u64>(device + 0x1308), gx, gy, 1);
                    uav = 0;
                    ctx.SetCsUavs(0, 1, &uav, nullptr);
                    ctx.SetCsResources(0, 2, none);
                    uav = R<u64>(at - 0x68);
                    ctx.SetCsUavs(0, 1, &uav, nullptr);
                    const u64 inputs2[2] = {R<u64>(post + 0x250), 0};
                    ctx.SetCsResources(0, 2, inputs2);
                } else {
                    uav = R<u64>(at - 0x68);
                    ctx.SetCsUavs(0, 1, &uav, nullptr);
                    const u64 inputs[2] = {R<u64>(post + 0x118), 0};
                    ctx.SetCsResources(0, 2, inputs);
                }
                ctx.SetCsShader(R<u64>(device + 0x12c8));
                dispatch(site++, R<u64>(device + 0x12c8), gx, gy, 1);
                uav = 0;
                ctx.SetCsUavs(0, 1, &uav, nullptr);
                ctx.SetCsResources(0, 2, none);
                uav = R<u64>(at - 0xd0);
                ctx.SetCsUavs(0, 1, &uav, nullptr);
                const u64 inputs3[2] = {R<u64>(post + 0x1e8), 0};
                ctx.SetCsResources(0, 2, inputs3);
                ctx.SetCsShader(R<u64>(device + 0x12d8));
                dispatch(site++, R<u64>(device + 0x12d8), gx, gy, 1);
                uav = 0;
                ctx.SetCsUavs(0, 1, &uav, nullptr);
                ctx.SetCsResources(0, 2, none);
            }
            W<u64>(out, fence());
            pf_bloom.fetch_add(1, std::memory_order_relaxed);
        }
        if ((in.flags & 0x20) != 0) {
            // two passes at the target's size (exposure-dependent)
            const auto [w, h] = HeldSize(R<u64>(target + 0x30));
            ctx.SetCsConstants(0, 10, shared_constants);
            limits(0);
            u64 inputs[8] = {targets[0], targets[1], 0, R<u64>(post + 0x180), 0, scene[1], scene[2], scene[3]};
            u64 uav = R<u64>(post + 0x1540);
            ctx.SetCsUavs(0, 1, &uav, nullptr);
            ctx.SetCsResources(0, 8, inputs);
            ctx.SetCsShader(R<u64>(device + 0x1228));
            dispatch(12, R<u64>(device + 0x1228), (w + 7) >> 3, (h + 7) >> 3, 1);
            inputs[0] = R<u64>(post + 0x1538);
            inputs[1] = in.b;
            uav = R<u64>(post + 0x1568);
            ctx.SetCsUavs(0, 1, &uav, nullptr);
            ctx.SetCsResources(0, 8, inputs);
            ctx.SetCsShader(R<u64>(device + 0x1238));
            dispatch(13, R<u64>(device + 0x1238), (w + 7) >> 3, (h + 7) >> 3, 1);
            targets[0] = R<u64>(post + 0x1560);
            W<u64>(out + 8, fence());
            pf_lens.fetch_add(1, std::memory_order_relaxed);
        }
    }
    // the final filter into the target
    const auto [w, h] = HeldSize(R<u64>(target + 0x30));
    limits(0x5a);
    ctx.SetCsConstants(0, 10, shared_constants);
    limits(0x90);
    {
        u64 uav = target;
        ctx.SetCsUavs(0, 1, &uav, nullptr);
        const u64 inputs[8] = {targets[0], targets[1], 0, R<u64>(post + 0x180), scene[0], scene[1], scene[2], scene[3]};
        ctx.SetCsResources(0, 8, inputs);
    }
    ctx.SetCsShader(shader);
    dispatch(mode == 3 ? 15 : 14, shader, mode == 3 ? (w + 0xf) >> 4 : (w + 7) >> 3, (h + 7) >> 3, 1);
    {
        u64 uav = 0;
        ctx.SetCsUavs(0, 1, &uav, nullptr);
    }
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(ctx.Slot(0xa0))(ctx_object);
    limits(0);
    W<u64>(out + 0x10, fence());
    if (second == 0) {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u32)>(Global(0x01c92420))(device + 0x2910, ctx_object, view, 1);
    }
    if (mode < 4) {
        pf_mode[mode].fetch_add(1, std::memory_order_relaxed);
    }
}

/// The final variant's shader for these arguments, or 0 when the engine must run (not built yet, or post filtering off).
u64 PostFilterShader(u64 device, u64 view, u32 mode, u32 second, bool& off) {
    PostInputs in{};
    off = !PostFilterInputs(device, view, second, in);
    return off ? 0 : PostVariantShader(device, in.flags, mode);
}
} // namespace

u64 PS4_SYSV_ABI PostFilterDriver(u64 out, u64 device, u64 ctx_object, u64 view, u64 mode, u64 second, u64, u64) {
    if (LegacyOn()) {
        return 0;
    }
    bool off = false;
    const u64 shader = PostFilterShader(device, view, static_cast<u32>(mode), static_cast<u32>(second), off);
    if (VerifyOn("pf")) {
        traced_args = {out, device, ctx_object, view, mode, second, shader, 0};
        NativeCtxTrace::BeginEngine(ctx_object);
        return 0;
    }
    if (off) {
        std::memset(reinterpret_cast<void*>(out), 0, 0x18);
        pf_skipped.fetch_add(1, std::memory_order_relaxed);
        return 1;
    }
    if (shader == 0) {
        pf_engine_variant.fetch_add(1, std::memory_order_relaxed); // the variant is built by the engine's function
        return 0;
    }
    PostFilterBody(out, device, ctx_object, view, static_cast<u32>(mode), static_cast<u32>(second), shader);
    pf_calls.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

u64 PS4_SYSV_ABI PostFilterEnd(GuestHooks::MidContext*) {
    if (NativeCtxTrace::Active()) {
        const auto a = traced_args;
        NativeCtxTrace::Finish("post_filter", [&] {
            if (a[6] != 0) { // variants built on this call are not compared
                u64 scratch[3];
                PostFilterBody(reinterpret_cast<u64>(scratch), a[1], a[2], a[3], static_cast<u32>(a[4]), static_cast<u32>(a[5]), a[6]);
            }
        });
    }
    return 0;
}


namespace {
std::atomic<u64> lv_calls{0}, lv_volumes{0}, lv_skipped{0}, lv_shadowed{0}, lvv_runs{0}, lvv_same{0}, lvv_differ{0};
std::string lvv_first;
std::mutex lvv_mutex;

/// The engine context's state a DrawAuto reads (its value fields; the dirty bytes are left out: the backend clears them at each draw).
struct DrawSnapshot {
    u32 count = 0, start = 0;
    std::vector<u8> state;
    bool operator==(const DrawSnapshot& o) const {
        return count == o.count && start == o.start && state == o.state;
    }
};
DrawSnapshot TakeSnapshot(u64 device, u64 ctx, u32 count, u32 start) {
    static constexpr std::pair<u32, u32> regions[] = {{0x60, 0x78},     {0x170, 0x174},   {0x1f0, 0x1f4},   {0x2d0, 0x2d8},   {0x350, 0x358},
                                                      {0x980, 0x9e0},   {0x4480, 0x4484}, {0x4484, 0x44c8}, {0x44d0, 0x44d8}, {0x44e8, 0x4504},
                                                      {0x4690, 0x46a0}, {0x46c8, 0x46d0}, {0x46e0, 0x46ec}, {0x46f0, 0x470c}};
    DrawSnapshot s;
    s.count = count;
    s.start = start;
    for (const auto& [from, to] : regions) {
        s.state.insert(s.state.end(), reinterpret_cast<const u8*>(ctx + from), reinterpret_cast<const u8*>(ctx + to));
    }
    s.state.insert(s.state.end(), reinterpret_cast<const u8*>(device + 0x3650), reinterpret_cast<const u8*>(device + 0x3780));
    return s;
}
thread_local std::vector<DrawSnapshot>* lv_engine_snaps = nullptr;
thread_local std::vector<DrawSnapshot>* lv_our_snaps = nullptr; // set: our dry run (draws are recorded, not made)

/// A 64-bit counted object put into an engine context slot (the engine's own reference dance), its dirty bit raised.
void SetCounted(u64 slot, u64 object, u64 dirty, u8 bit) {
    const u64 old = R<u64>(slot);
    if (old == object) {
        return;
    }
    if (old != 0) {
        if (std::atomic_ref<s64>(*reinterpret_cast<s64*>(old + 8)).fetch_sub(1) == 1) {
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Virtual(old, 0x10))(old);
        }
    }
    W<u64>(slot, object);
    if (object != 0) {
        std::atomic_ref<s64>(*reinterpret_cast<s64*>(object + 8)).fetch_add(1);
    }
    W<u8>(dirty, R<u8>(dirty) | bit);
}
/// A light texture's GPU view (the engine takes and drops a reference around the lookup).
u64 LightTextureView(u64 device, u64 texture) {
    if (texture != 0 && R<u32>(texture + 8) != 0xdeadc0deu) {
        std::atomic_ref<u32>(*reinterpret_cast<u32*>(texture + 8)).fetch_add(1);
        if (R<u32>(texture + 8) != 0xdeadc0deu) {
            ReleaseRef32(texture);
        }
    }
    return GpuTextureView(device, texture);
}

void DrawLightVolumesBody(u64 device, u64 gbuffer, u64 targets, u64 depth, u64 view, u64 depth_view, u32 eye) {
    const u64 list = view + 0x2e0 + 0x18ull * eye;
    if (R<u32>(list + 8) == 0) {
        return;
    }
    const auto ctx = [device] { return R<u64>(device + 0x2d8); };
    const auto draw = [&](u32 count, u32 start) {
        if (lv_our_snaps != nullptr) {
            lv_our_snaps->push_back(TakeSnapshot(device, ctx(), count, start));
        } else {
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32)>(Global(0x02488220))(ctx(), count, start);
        }
    };
    const auto output_state = [&](u64 depth_target) {
        const u64 c = ctx();
        std::memset(reinterpret_cast<void*>(c + 0x4484), 0, 0x40);
        W<u32>(c + 0x44c4, 0);
        W<u8>(c + 0x44c8, 1);
        W<u64>(c + 0x44d0, depth_target);
        W<u8>(c + 0x44d8, 1);
    };
    const auto pipeline_state = [&](u64 blend, u64 stencil, u32 stencil_ref, u64 vertex_shader, u32 topology) {
        u64 c = ctx();
        if (R<u64>(c + 0x46c8) != R<u64>(device + 0x3bf8)) {
            W<u64>(c + 0x46c8, R<u64>(device + 0x3bf8));
            W<u8>(c + 0x46d8, 1);
        }
        c = ctx();
        W<u64>(c + 0x46f0, blend);
        std::memcpy(reinterpret_cast<void*>(c + 0x46f8), reinterpret_cast<const void*>(Global(0x02523b30)), 0x10);
        W<u32>(c + 0x4708, 0xffffffffu);
        W<u8>(c + 0x470c, 1);
        c = ctx();
        W<u64>(c + 0x46e0, stencil);
        W<u32>(c + 0x46e8, stencil_ref);
        W<u8>(c + 0x46ec, 1);
        c = ctx();
        W<u64>(c + 0x70, vertex_shader);
        W<u32>(c + 0x170, 0x10);
        W<u32>(c + 0x1f0, 0);
        W<u64>(ctx() + 0x68, R<u64>(device + 0x3d68));
        c = ctx();
        if (R<u32>(c + 0x4480) != topology) {
            W<u32>(c + 0x4480, topology);
            W<u8>(c + 0x447c, R<u8>(c + 0x447c) | 1);
        }
    };
    std::memset(reinterpret_cast<void*>(ctx() + 0x980), 0, 0x400);
    output_state(0);
    // the stack block the engine keeps per volume (its sp + 0x130 .. + 0x20f): the shadow weights, the pixel inputs 7..9, the light object's two outputs
    alignas(16) u8 frame[0xe0] = {};
    const auto at = [&frame](u32 sp) { return reinterpret_cast<u64>(frame) + (sp - 0x130); };
    const u64 g0 = R<u64>(gbuffer);
    const u64 inputs[5] = {R<u64>(R<u64>(g0 + 0x20) + 0x48), R<u64>(R<u64>(g0 + 0x28) + 0x48), R<u64>(R<u64>(g0 + 0x30) + 0x48), R<u64>(R<u64>(g0 + 0x38) + 0x48),
                           R<u64>(R<u64>(R<u64>(gbuffer + 0x20) + 0x20) + 0x48)};
    {
        const u64 c = ctx(), constants = R<u64>(device + 0x3780);
        W<u64>(c + 0x2d0, constants);
        W<u64>(c + 0x350, constants);
    }
    const u32 first_vertex = R<u32>(device + 0x4408 + 4ull * eye);
    const u64 global = Device();
    for (u32 v = 0; v < R<u32>(list + 8); ++v) {
        const u64 element = R<u64>(list) + 0x1f0ull * static_cast<s32>(v);
        const u64 light = R<u64>(element + 0x1d8);
        std::memset(reinterpret_cast<void*>(at(0x160)), 0, 0xb0);
        if (R<u64>(element + 0x1e0) != 0) {
            const u64 object = R<u64>(element + 0x1e0);
            W<u64>(at(0x130), at(0x1a0));
            W<u64>(at(0x138), at(0x160));
            if (reinterpret_cast<s32(PS4_SYSV_ABI*)(u64, u64, u32, u32)>(Virtual(object, 0x58))(object, at(0x130), 0, 1) < 0) {
                lv_skipped.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
        }
        // the volume's constants (render device + 0x3650 .. + 0x377f)
        const u64 projector = R<u64>(light + 0x398);
        if (projector != 0) {
            std::memcpy(reinterpret_cast<void*>(device + 0x3650), reinterpret_cast<const void*>(projector + 0x300), 0x40);
        } else {
            const float identity[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
            std::memcpy(reinterpret_cast<void*>(device + 0x3650), identity, sizeof(identity));
        }
        std::memcpy(reinterpret_cast<void*>(device + 0x3690), reinterpret_cast<const void*>(element + 0xc0), 0x10);
        std::memcpy(reinterpret_cast<void*>(device + 0x36a0), reinterpret_cast<const void*>(element + 0x60), 0x10);
        std::memcpy(reinterpret_cast<void*>(device + 0x36b0), reinterpret_cast<const void*>(element + 0x40), 0x10);
        std::memcpy(reinterpret_cast<void*>(device + 0x36c0), reinterpret_cast<const void*>(element + 0x50), 0x10);
        std::memcpy(reinterpret_cast<void*>(device + 0x36d0), reinterpret_cast<const void*>(element + 0x30), 0x10);
        std::memset(reinterpret_cast<void*>(at(0x130)), 0, 0x10);
        u32 shadowed = 0, slot = 0;
        if ((R<u8>(element) & 2) != 0) {
            for (u32 i = 0; i < R<u32>(global + 0x4400); ++i) {
                const u64 shadow_light = R<u64>(global + 0x41f0 + 0x10ull * R<u32>(global + 0x43f0 + 4ull * i));
                if (light == R<u64>(R<u64>(shadow_light + 0x2c8) + 0x1d8)) {
                    if (i <= 0x1f) {
                        W<float>(at(0x130) + 4ull * i, 1.0f); // past the 4 weights the engine writes on into its next stack slots
                        shadowed = 1;
                        slot = i;
                    }
                    break;
                }
            }
        }
        std::memcpy(reinterpret_cast<void*>(device + 0x36e0), reinterpret_cast<const void*>(at(0x130)), 0x10);
        W<u32>(device + 0x36f0, shadowed);
        W<u32>(device + 0x36f4, 0);
        W<u32>(device + 0x36f8, slot);
        W<u32>(device + 0x36fc, 0);
        std::memcpy(reinterpret_cast<void*>(device + 0x3700), reinterpret_cast<const void*>(light + 0x310), 0x30);
        W<u32>(device + 0x3730, R<u32>(light + 0x364));
        W<u32>(device + 0x3734, R<u32>(light + 0x368));
        W<u32>(device + 0x3738, R<u32>(light + 0x36c));
        W<u32>(device + 0x373c, 0);
        std::memcpy(reinterpret_cast<void*>(device + 0x3750), reinterpret_cast<const void*>(light + 0x340), 0x10);
        std::memcpy(reinterpret_cast<void*>(device + 0x3740), reinterpret_cast<const void*>(light + 0x350), 0x10);
        std::memcpy(reinterpret_cast<void*>(device + 0x3760), reinterpret_cast<const void*>(at(0x1a0)), 0x20);
        Context{ctx()}.UpdateSubresource(R<u64>(device + 0x3780), device + 0x3650);
        // pass 1: the volume into the stencil (no colour), 36 vertices of the device's volume vertex range
        {
            const u64 c = ctx();
            W<u32>(c + 0x44e8, 1);
            W<u32>(c + 0x44ec, 0);
            W<u32>(c + 0x44f0, 0);
            W<float>(c + 0x44f4, static_cast<float>(R<u32>(targets + 0x84)));
            W<float>(c + 0x44f8, static_cast<float>(R<u32>(targets + 0x88)));
            W<u32>(c + 0x44fc, 0);
            W<float>(c + 0x4500, 1.0f);
            W<u8>(c + 0x466c, 1);
        }
        output_state(depth);
        pipeline_state(R<u64>(device + 0x3ce0), R<u64>(device + 0x3c70), 0, R<u64>(device + 0x3ff8), 4);
        SetCounted(ctx() + 0x4698, R<u64>(device + 0x7a8), ctx() + 0x46a0, 1);
        {
            const u64 c = ctx(), pixel = R<u64>(c + 0x4690);
            if (pixel != 0) {
                if (std::atomic_ref<s64>(*reinterpret_cast<s64*>(pixel + 8)).fetch_sub(1) == 1) {
                    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Virtual(pixel, 0x10))(pixel);
                }
                W<u64>(c + 0x4690, 0);
                W<u8>(c + 0x46a0, R<u8>(c + 0x46a0) | 2);
            }
        }
        draw(0x24, first_vertex + 0x24 * v);
        // pass 2: the lit pixels (a fullscreen quad against the stencil)
        {
            const u64 c = ctx();
            W<u32>(c + 0x4484, 1);
            W<u64>(c + 0x4488, R<u64>(targets + 0x50));
            std::memset(reinterpret_cast<void*>(c + 0x4490), 0, 0x38);
            W<u8>(c + 0x44c8, 1);
            W<u64>(c + 0x44d0, depth);
            W<u8>(c + 0x44d8, 1);
        }
        {
            const u64 c = ctx();
            W<u64>(c + 0x980, depth_view);
            std::memcpy(reinterpret_cast<void*>(c + 0x988), inputs, sizeof(inputs));
            W<u64>(c + 0x9c0, R<u64>(at(0x150)));
            std::memcpy(reinterpret_cast<void*>(c + 0x9b0), reinterpret_cast<const void*>(at(0x140)), 0x10);
        }
        pipeline_state(R<u64>(device + 0x3cd0), R<u64>(device + 0x3c78), 1, R<u64>(device + 0x4018), 5);
        const u32 flags = R<u32>(element);
        u32 variant = 0x3a;
        if ((flags & 0x1000) == 0) {
            const u32 shadow_bit = (flags >> 7) & 2;
            if (eye == 1) {
                variant = (flags & 0x80) != 0 ? (shadow_bit | 0x3d) : ((flags & 0x40) != 0 ? (shadow_bit | 0x3c) : 0x3b);
            } else {
                variant = (flags & 0x80) != 0 ? (shadow_bit + 0x37) : ((flags & 0x40) != 0 ? (shadow_bit + 0x36) : 0x35);
            }
        }
        SetCounted(ctx() + 0x4698, R<u64>(device + 0x7d8), ctx() + 0x46a0, 1);
        SetCounted(ctx() + 0x4690, R<u64>(device + 0x8e8 + 0x10ull * variant), ctx() + 0x46a0, 2);
        // the light's textures (+ 0x378, then + 0x380 [1..3])
        const u32 count = R<u32>(light + 0x388);
        u64 textures[4] = {};
        for (u32 k = 0; k < 4 && k < count; ++k) {
            u64 texture = 0;
            if (k == 0) {
                texture = R<u64>(light + 0x378);
            } else if (R<s32>(light + 0x388) > static_cast<s32>(k)) {
                texture = R<u64>(R<u64>(light + 0x380) + 8ull * k);
            }
            textures[k] = LightTextureView(device, texture);
        }
        {
            const u64 c = ctx();
            std::memcpy(reinterpret_cast<void*>(c + 0x9b0), textures, sizeof(textures));
            std::memcpy(reinterpret_cast<void*>(c + 0x9d0), reinterpret_cast<const void*>(at(0x168)), 0x10);
        }
        draw(4, 0);
        std::memset(reinterpret_cast<void*>(ctx() + 0x980), 0, 0x400);
        lv_volumes.fetch_add(1, std::memory_order_relaxed);
        if (shadowed != 0) {
            lv_shadowed.fetch_add(1, std::memory_order_relaxed);
        }
    }
    {
        const u64 c = ctx();
        std::memset(reinterpret_cast<void*>(c + 0x980), 0, 0x48);
    }
}
} // namespace

u64 PS4_SYSV_ABI DrawLightVolumes(u64 device, u64 gbuffer, u64 targets, u64 depth, u64 view, u64 depth_view, u64, u64 caller_rsp) {
    if (LegacyOn()) {
        return 0;
    }
    const u32 eye = R<u32>(caller_rsp);
    if (VerifyOn("lv")) {
        traced_args = {device, gbuffer, targets, depth, view, depth_view, eye, 0};
        lv_engine_snaps = new std::vector<DrawSnapshot>;
        NativeCtxTrace::BeginEngine(R<u64>(device + 0x2d8));
        return 0;
    }
    DrawLightVolumesBody(device, gbuffer, targets, depth, view, depth_view, eye);
    lv_calls.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

u64 PS4_SYSV_ABI DrawLightVolumesSnap1(GuestHooks::MidContext* c) {
    // the engine's first DrawAuto of a volume (0x01c78c7e): r13 = the context, r15d = the volume, [sp + 0x80] = the first vertex
    if (lv_engine_snaps != nullptr) {
        lv_engine_snaps->push_back(TakeSnapshot(c->r12, c->r13, 0x24, R<u32>(c->rsp + 0x80) + 0x24 * static_cast<u32>(c->r15)));
    }
    return 0;
}
u64 PS4_SYSV_ABI DrawLightVolumesSnap2(GuestHooks::MidContext* c) {
    // the engine's second DrawAuto (0x01c7935a): r12 = the render device
    if (lv_engine_snaps != nullptr) {
        lv_engine_snaps->push_back(TakeSnapshot(c->r12, R<u64>(c->r12 + 0x2d8), 4, 0));
    }
    return 0;
}
u64 PS4_SYSV_ABI DrawLightVolumesEnd(GuestHooks::MidContext*) {
    if (lv_engine_snaps == nullptr) {
        return 0;
    }
    std::vector<DrawSnapshot> ours;
    lv_our_snaps = &ours;
    const auto a = traced_args;
    NativeCtxTrace::Finish("light_volumes", [&] { DrawLightVolumesBody(a[0], a[1], a[2], a[3], a[4], a[5], static_cast<u32>(a[6])); });
    lv_our_snaps = nullptr;
    const bool same = ours == *lv_engine_snaps;
    {
        std::lock_guard lock{lvv_mutex};
        if (!same && lvv_first.empty()) {
            std::string s = "draws engine " + std::to_string(lv_engine_snaps->size()) + " / ours " + std::to_string(ours.size());
            for (size_t k = 0; k < std::min(ours.size(), lv_engine_snaps->size()); ++k) {
                const auto& e = (*lv_engine_snaps)[k];
                const auto& o = ours[k];
                if (!(e == o)) {
                    s += "; draw " + std::to_string(k) + " count " + std::to_string(e.count) + "/" + std::to_string(o.count) + " start " + std::to_string(e.start) + "/" +
                         std::to_string(o.start);
                    for (size_t b = 0; b < std::min(e.state.size(), o.state.size()); ++b) {
                        if (e.state[b] != o.state[b]) {
                            s += " state byte " + std::to_string(b);
                            break;
                        }
                    }
                    break;
                }
            }
            lvv_first = s;
        }
    }
    lvv_runs.fetch_add(1, std::memory_order_relaxed);
    (same ? lvv_same : lvv_differ).fetch_add(1, std::memory_order_relaxed);
    delete lv_engine_snaps;
    lv_engine_snaps = nullptr;
    return 0;
}

namespace {

// Engine render API descriptors. Texture creation and view publication stay on the
// existing API so the Vulkan backend sees the same resource and lifetime events.
struct SetupTextureDesc {
    u32 width;
    u32 height;
    u32 mip_levels;
    u32 array_size;
    u32 format;
    u32 sample_count;
    u32 sample_quality;
    u32 usage;
    u32 bind_flags;
    u32 cpu_access;
    u32 misc_flags;
};
static_assert(sizeof(SetupTextureDesc) == 0x2c);
constexpr u32 Texture2DView = 4;
constexpr u32 PostProcessBindings = 0xa8;
constexpr u32 BloomBindings = 0x88;
constexpr u32 BloomMipLevels = 5;
constexpr u64 SetupCreateTexture2D = 0x02477370;
constexpr u64 SetupCreateSrv = 0x02493620;
constexpr u64 SetupCreateUav = 0x024999e0;
constexpr u64 SetupCreateRtv = 0x02491370;
constexpr u64 SetupHandled = 1ull << 63;

struct SetupCounters {
    std::atomic<u64> calls{0};
    std::atomic<u64> fallback_calls{0};
    std::atomic<u64> textures{0};
    std::atomic<u64> srvs{0};
    std::atomic<u64> uavs{0};
    std::atomic<u64> rtvs{0};
    std::atomic<u64> failures{0};
};
SetupCounters post_setup, bloom_setup;

struct SetupInput {
    std::mutex mutex;
    u64 calls = 0;
    u32 width = 0;
    u32 height = 0;
    u32 option = 0;

    void Observe(u32 new_width, u32 new_height, u32 new_option) {
        std::lock_guard lock{mutex};
        width = new_width;
        height = new_height;
        option = new_option;
        ++calls;
    }

    nlohmann::json Report(std::string_view option_name = {}) {
        std::lock_guard lock{mutex};
        nlohmann::json report = {{"calls", calls}, {"width", width}, {"height", height}};
        if (!option_name.empty()) {
            report[std::string{option_name}] = option;
        }
        return report;
    }
};
SetupInput post_input, bloom_input, smaa_input, tile_setup_input;

bool LegacySetup(std::string_view part) {
    static const char* off = std::getenv("TLG_LEGACY_ENGINE_POST_SETUP");
    if (LegacyOn() || (off != nullptr && std::string_view{off} == "1")) {
        return true;
    }
    std::string_view list = off != nullptr ? off : "";
    while (!list.empty()) {
        const auto end = list.find(',');
        if (list.substr(0, end) == part) {
            return true;
        }
        if (end == std::string_view::npos) {
            break;
        }
        list.remove_prefix(end + 1);
    }
    return false;
}

bool RecordSetupResult(s32 result, u64 slot, std::atomic<u64>& count, SetupCounters& stats, std::string_view part,
                       std::string_view resource) {
    if (result >= 0 && R<u64>(slot) != 0) {
        count.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    stats.failures.fetch_add(1, std::memory_order_relaxed);
    LOG_ERROR(Core, "A10 {}: failed to create {} (result {:#x})", part, resource, static_cast<u32>(result));
    return false;
}

bool CreateSetupTexture(u64 slot, const SetupTextureDesc& desc, SetupCounters& stats, std::string_view part) {
    const u64 js_device = R<u64>(Device() + 0x2c8);
    using Create = s32(PS4_SYSV_ABI*)(u64, const SetupTextureDesc*, u64, u64);
    const s32 result = reinterpret_cast<Create>(Global(SetupCreateTexture2D))(js_device, &desc, 0, slot);
    return RecordSetupResult(result, slot, stats.textures, stats, part, "texture");
}

void CreateSetupView(u64 entry, u64 texture, const u32* desc, u64 slot, std::atomic<u64>& count, SetupCounters& stats,
                     std::string_view part, std::string_view resource) {
    using Create = s32(PS4_SYSV_ABI*)(u64, const u32*, u64);
    const s32 result = reinterpret_cast<Create>(Global(entry))(texture, desc, slot);
    RecordSetupResult(result, slot, count, stats, part, resource);
}

void CreateSetupSrv(u64 texture, u32 format, u32 mip_levels, u64 slot, SetupCounters& stats, std::string_view part) {
    const std::array<u32, 6> desc{format, Texture2DView, 0, mip_levels, 0, 0};
    CreateSetupView(SetupCreateSrv, texture, desc.data(), slot, stats.srvs, stats, part, "SRV");
}

void CreateSetupUav(u64 texture, u32 format, u32 mip, u64 slot, SetupCounters& stats, std::string_view part) {
    const std::array<u32, 5> desc{format, Texture2DView, mip, 0, 0};
    CreateSetupView(SetupCreateUav, texture, desc.data(), slot, stats.uavs, stats, part, "UAV");
}

u64 PS4_SYSV_ABI PostProcessSetup(u64 bundle, u64 width, u64 height, u64 format, u64, u64, u64, u64) {
    constexpr std::string_view part = "postprocess";
    post_input.Observe(static_cast<u32>(width), static_cast<u32>(height), static_cast<u32>(format));
    if (LegacySetup(part)) {
        post_setup.fallback_calls.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    post_setup.calls.fetch_add(1, std::memory_order_relaxed);
    const u32 dxgi_format = static_cast<u32>(format);
    W<u32>(bundle, dxgi_format);
    const SetupTextureDesc desc{static_cast<u32>(width), static_cast<u32>(height), 1, 1, dxgi_format, 1, 0, 0,
                                PostProcessBindings, 0, 0};
    if (CreateSetupTexture(bundle + 0x08, desc, post_setup, part)) {
        const u64 texture = R<u64>(bundle + 0x08);
        CreateSetupSrv(texture, dxgi_format, 1, bundle + 0x10, post_setup, part);
        CreateSetupUav(texture, dxgi_format, 0, bundle + 0x18, post_setup, part);
        CreateSetupView(SetupCreateRtv, texture, nullptr, bundle + 0x20, post_setup.rtvs, post_setup, part, "RTV");
    }
    return SetupHandled;
}

u64 PS4_SYSV_ABI BloomSetup(u64 bundle, u64 width, u64 height, u64 format, u64, u64, u64, u64) {
    constexpr std::string_view part = "bloom";
    bloom_input.Observe(static_cast<u32>(width), static_cast<u32>(height), static_cast<u32>(format));
    if (LegacySetup(part)) {
        bloom_setup.fallback_calls.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    bloom_setup.calls.fetch_add(1, std::memory_order_relaxed);
    const u32 dxgi_format = static_cast<u32>(format);
    const SetupTextureDesc desc{static_cast<u32>(width), static_cast<u32>(height), BloomMipLevels, 1, dxgi_format, 1, 0, 0,
                                BloomBindings, 0, 0};
    W<u32>(bundle + 0x60, desc.width);
    W<u32>(bundle + 0x64, desc.height);
    if (CreateSetupTexture(bundle, desc, bloom_setup, part)) {
        const u64 texture = R<u64>(bundle);
        CreateSetupSrv(texture, dxgi_format, BloomMipLevels, bundle + 0x08, bloom_setup, part);
        for (u32 mip = 0; mip < BloomMipLevels; ++mip) {
            CreateSetupUav(texture, dxgi_format, mip, bundle + 0x38 + sizeof(u64) * mip, bloom_setup, part);
        }
    }
    return SetupHandled;
}

// ---- A10 setup, the rest: SMAA 0x01eebfc0 (+ 0x01eecf40) and tile cull 0x01eee4a0 -------------------------------------------------------
// Both are sequences of render API calls (texture / view / buffer / state creation, the engine's target wrappers 0x01c96220 / 0x01c81180 /
// 0x01c81670) on objects with the engine's ABI. Ours
// makes the same calls with the same descriptors in the same order, builds the owner objects with the same vtables and fields, and
// builds SMAA's two render-target views inline as the engine does (not through 0x02491370, whose backend hook would see them earlier).
// Check: TLG_POST_SETUP_TRACE=1 logs every render API call made inside these setups ("setup-trace" lines, pointers named by the slot
// they came from), for the engine's run (TLG_LEGACY_ENGINE_POST_SETUP=smaa,tile) and ours, to be compared line by line.

template <class... A>
u64 CallG(u64 ghidra, A... a) {
    return reinterpret_cast<u64(PS4_SYSV_ABI*)(A...)>(Global(ghidra))(a...);
}
constexpr u64 GuestNew = 0x024bd918, GuestNewArray = 0x024bd9e8, GuestDeleteArray = 0x024bd9f8, ObjectInit = 0x01c80b60;
constexpr u64 GuestDelete = 0x024bd8a8;
constexpr u64 TargetInit = 0x01c96220, TargetSetInit = 0x01c81180, DepthOwnerInit = 0x01c81670, ViewInit = 0x02491080;
constexpr u64 CreateTexture1D = 0x02477740, CreateBuffer = 0x0246ddd0, CreateBlend = 0x0246d7f0, CreateDepthStencil = 0x02474e00;

/// A render API object's reference dropped (64-bit count at + 8; the last one destroys it through vtable + 0x10).
void JsRelease(u64 o) {
    if (std::atomic_ref<u64>(*reinterpret_cast<u64*>(o + 8)).fetch_sub(1) == 1) {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(R<u64>(R<u64>(o) + 0x10))(o);
    }
}

void ReleaseSlot(u64 slot) {
    if (const u64 object = R<u64>(slot); object != 0) {
        JsRelease(object);
        W<u64>(slot, 0);
    }
}

void CallDestructor(u64 object) {
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(R<u64>(R<u64>(object) + 8))(object);
}

void ReleaseTileVolumes(u64 volumes) {
    for (const u32 offset : {0x18, 0x20, 0x28}) {
        if (const u64 object = R<u64>(volumes + offset); object != 0) {
            CallDestructor(object);
            W<u64>(volumes + offset, 0);
        }
    }
    if (const u64 object = R<u64>(volumes + 0x40); object != 0) {
        JsRelease(object);
    }
    CallG(GuestDelete, volumes);
}

void ReleaseTileBuffers(u64 buffers) {
    // Setup gives the last tile grid buffer both an SRV at +0x90 and a UAV at +0x98.
    // Drop the UAV too, so it cannot keep the old buffer alive across a rebuild.
    for (const u32 offset : {0x150, 0x98, 0x90, 0x88, 0x80, 0x78, 0x10, 0x18, 0x20, 0x28,
                             0x38, 0x48, 0x30, 0x40, 0x50, 0x60, 0x68, 0x70, 0x150}) {
        ReleaseSlot(buffers + offset);
    }
    CallG(GuestDelete, buffers);
}

void ReleaseSmaa(u64 smaa) {
    // Five arrays of four render API objects, released in the owner's order. The cleanup
    // checks them again after the first round of child cleanup, including on partially built owners.
    const auto release_arrays = [smaa](std::initializer_list<u32> starts) {
        for (const u32 start : starts) {
            for (u32 index = 0; index < 4; ++index) {
                ReleaseSlot(smaa + 8 * (start + index));
            }
        }
    };
    const auto release_bloom = [smaa](std::initializer_list<u32> offsets) {
        for (const u32 offset : offsets) {
            CallG(0x01f828f0, smaa + offset);
        }
    };
    release_arrays({0x2ab, 0x2a6});
    for (const u32 index : {8, 10, 0xd, 0xc, 0xb, 0, 3, 2, 1}) {
        ReleaseSlot(smaa + 8 * index);
    }
    release_arrays({0x2a1, 0x29c, 0x297});
    CallG(0x01c95980, smaa + 0x300); // Tile/SMAA embedded target bundle.
    release_bloom({0x110, 0x178, 0x1e0, 0x248});
    ReleaseSlot(smaa + 0x2d0);
    ReleaseSlot(smaa + 0x2f0);
    CallG(0x01c95800, smaa + 0x80); // Embedded target set.

    release_arrays({0x2ab, 0x2a6, 0x2a1, 0x29c, 0x297});
    CallG(0x01c95980, smaa + 0x300);
    ReleaseSlot(smaa + 0x1450);
    release_bloom({0x110, 0x178, 0x1e0, 0x248});
    ReleaseSlot(smaa + 0x2d0);
    if (R<u64>(smaa + 0x2f0) != 0) {
        ReleaseSlot(smaa + 0x2f0);
        ReleaseSlot(smaa + 0x2d0);
    }
    release_bloom({0x248, 0x1e0, 0x178, 0x110});
    CallG(0x01c95800, smaa + 0x80);
    ReleaseSlot(smaa + 0xd0);
    if (const u64 object = R<u64>(smaa + 0x40); object != 0) {
        JsRelease(object);
    }
    CallG(GuestDelete, smaa);
}

std::atomic<u64> teardown_calls{0}, teardown_fallback{0}, teardown_populated{0};

u64 ReleaseTileTargets(u64 bundle) {
    const auto slots = R<std::array<u64, 11>>(bundle);
    const bool populated = std::any_of(slots.begin(), slots.end(), [](u64 object) { return object != 0; });
    if (populated) {
        teardown_populated.fetch_add(1, std::memory_order_relaxed);
    }
    if (LegacySetup("teardown")) {
        teardown_fallback.fetch_add(1, std::memory_order_relaxed);
        return 0; // Run the original entry.
    }
    teardown_calls.fetch_add(1, std::memory_order_relaxed);
    for (const u32 offset : {0x18, 0x20, 0x08, 0x10, 0x00, 0x28, 0x30}) {
        const u64 object = R<u64>(bundle + offset);
        if (object != 0) {
            const u32 refs = R<u32>(object + 8);
            W<u32>(object + 8, refs - 1);
            if (static_cast<s32>(refs) <= 1) {
                CallDestructor(object);
            }
            W<u64>(bundle + offset, 0);
        }
    }
    if (const u64 volumes = R<u64>(bundle + 0x50); volumes != 0) {
        ReleaseTileVolumes(volumes);
    }
    if (const u64 buffers = R<u64>(bundle + 0x38); buffers != 0) {
        ReleaseTileBuffers(buffers);
    }
    if (const u64 smaa = R<u64>(bundle + 0x48); smaa != 0) {
        ReleaseSmaa(smaa);
    }
    CallG(0x01ee3aa0, R<u64>(bundle + 0x40)); // Shared helper release and allocator bookkeeping.
    std::memset(reinterpret_cast<void*>(bundle + 0x38), 0, 0x24);
    return SetupHandled;
}
s32 Tex2D(const std::array<u32, 11>& desc, u64 init, u64 out) {
    return static_cast<s32>(CallG(SetupCreateTexture2D, R<u64>(Device() + 0x2c8), reinterpret_cast<u64>(desc.data()), init, out));
}
s32 Srv(u64 res, const std::array<u32, 4>& desc, u64 out) {
    return static_cast<s32>(CallG(SetupCreateSrv, res, reinterpret_cast<u64>(desc.data()), out));
}
s32 Uav(u64 res, const std::array<u32, 5>& desc, u64 out) {
    return static_cast<s32>(CallG(SetupCreateUav, res, reinterpret_cast<u64>(desc.data()), out));
}
void Buffer(u64 js, const std::array<u32, 6>& desc, u64 out) {
    CallG(CreateBuffer, js, reinterpret_cast<u64>(desc.data()), u64{0}, out);
}
/// The initial data of an immutable texture: data, row pitch, slice pitch.
struct InitData {
    u64 data;
    u32 pitch, slice;
};
std::array<u32, 8> Const8(u64 ghidra) {
    std::array<u32, 8> v;
    std::memcpy(v.data(), reinterpret_cast<const void*>(Global(ghidra)), 32);
    return v;
}
std::array<u32, 4> Const4(u64 ghidra) {
    std::array<u32, 4> v;
    std::memcpy(v.data(), reinterpret_cast<const void*>(Global(ghidra)), 16);
    return v;
}
/// SMAA's immutable lookup textures (160x560 / 64x16 2D, 90 / 128 texel 1D) with initial data from the image: the temporary texture
/// reference is dropped once its view exists.
void LookupTexture2D(u64 desc_ghidra, u64 data_ghidra, u32 pitch, u32 slice, u64 srv_ghidra, u64 srv_out) {
    const std::array<u32, 8> c = Const8(desc_ghidra);
    const std::array<u32, 11> desc{c[0], c[1], c[2], c[3], c[4], c[5], c[6], c[7], 8, 0, 0};
    const InitData init{Global(data_ghidra), pitch, slice};
    u64 tex = 0;
    Tex2D(desc, reinterpret_cast<u64>(&init), reinterpret_cast<u64>(&tex));
    Srv(tex, Const4(srv_ghidra), srv_out);
    JsRelease(tex);
}
void LookupTexture1D(u32 width, u64 data_ghidra, u32 pitch, u64 srv_out) {
    std::array<u32, 8> desc = Const8(0x02500760);
    desc[0] = width;
    const InitData init{Global(data_ghidra), pitch, pitch};
    u64 tex = 0;
    CallG(CreateTexture1D, R<u64>(Device() + 0x2c8), reinterpret_cast<u64>(desc.data()), reinterpret_cast<u64>(&init),
          reinterpret_cast<u64>(&tex));
    Srv(tex, Const4(0x025290f0), srv_out);
    JsRelease(tex);
}
/// SMAA's render-target wrapper (0x68 bytes, vtable 0x026e74c0): the target (0x01c96220) and its render-target view built in place as
/// the engine's SMAA setup does (vtables 0x026fe4b0 -> 0x026fe110 -> 0x026fe3b0, the next view id, the live-view count, then 0x02491080).
u64 SmaaTargetWrapper() {
    const u64 o = CallG(GuestNew, u64{0x68});
    CallG(ObjectInit, o);
    std::memset(reinterpret_cast<void*>(o + 0x20), 0, 0x10);
    W<u64>(o + 0x30, 0);
    std::memset(reinterpret_cast<void*>(o + 0x40), 0, 0x20);
    W<u64>(o, Global(0x026e74c0));
    W<u64>(o + 0x60, 0);
    return o;
}
void SmaaTarget(u64 wrapper, u32 w, u32 h, u32 format) {
    CallG(TargetInit, wrapper, u64{w}, u64{h}, u64{0}, u64{1}, u64{0x28}, u64{format}, u64{format}, u64{0}, u64{1}, u64{1}, u64{0}, u64{0});
    const u64 tex = R<u64>(wrapper + 0x40);
    const u64 v = CallG(GuestNew, u64{0x98});
    W<u64>(v, Global(0x026fe4b0));
    W<u64>(v + 8, 1);
    W<u32>(v + 0x18, 0x16);
    W<u64>(v + 0x10, std::atomic_ref<u64>(*reinterpret_cast<u64*>(Global(0x067d6b28))).fetch_add(1));
    W<u64>(v, Global(0x026fe110));
    W<u64>(v + 0x20, 0);
    W<u64>(v + 0x28, 0xffffffff00000000ull);
    const u64 holder = R<u64>(Global(0x06b03558));
    std::atomic_ref<u64>(*reinterpret_cast<u64*>(holder + 0x10090)).fetch_add(1);
    std::memset(reinterpret_cast<void*>(v + 0x30), 0, 0x10);
    W<u64>(v, Global(0x026fe3b0));
    W<u64>(v + 0x30, tex);
    std::atomic_ref<u64>(*reinterpret_cast<u64*>(tex + 8)).fetch_add(1);
    W<u64>(v + 0x40, (u64{4} << 32) | format);
    W<u32>(v + 0x48, 0);
    W<u64>(v + 0x4c, 0); // the engine leaves 8 stack bytes here (unused words of the view description)
    CallG(ViewInit, v);
    W<u64>(wrapper + 0x60, v);
}
/// 0x01eecf40: a 16x16 texture (format 0x29, shader resource + unordered access) with its views, and a CPU-readable staging copy.
void ExposureTextures(u64 b) {
    const std::array<u32, 8> c = Const8(0x025007a0);
    std::array<u32, 11> desc{c[0], c[1], c[2], c[3], c[4], c[5], c[6], c[7], 0x88, 0, 0};
    Tex2D(desc, 0, b);
    desc[7] = 3;
    desc[8] = 0;
    desc[9] = 0x20000;
    Tex2D(desc, 0, b + 0x18);
    Srv(R<u64>(b), Const4(0x02529110), b + 8);
    Uav(R<u64>(b), {0x29, 4, 0, 0, 0}, b + 0x10);
}
/// 0x01eebfc0: SMAA's resources for a w x h frame: the area / search lookup textures, two render targets at the display size (format by
/// the device's +0x18a51), constants, the blend state and three depth-stencil states, four bloom chains at half size, two constant buffers,
/// the SSAO block (+0x300: constants, cleared fields, 0x01c95b90, two 1D lookups), five post-process targets (+0x1500's format 0x1c without
/// +0x18a51), the two exposure texture sets, last a constant buffer at +0x40.
void SmaaSetupOurs(u64 s, u32 w, u32 h) {
    const u64 dev = Device();
    W<u32>(s + 0x1578, w);
    W<u32>(s + 0x157c, h);
    const u32 format = R<u8>(dev + 0x18a53) != 0 ? 0xa : 0x1a;
    const u32 disp = R<u32>(Global(0x069b1820));
    const u32 dw = (disp & 0xffff) << (R<u16>(Global(0x069b1828)) != 0 ? 1 : 0), dh = disp >> 16;
    W<u32>(s + 0x100, dw);
    W<u32>(s + 0x104, dh);
    LookupTexture2D(0x025006e0, 0x025b1760, 0x140, 0x2bc00, 0x02529090, s + 0x80);
    LookupTexture2D(0x02500700, 0x025dd360, 0x40, 0x400, 0x025290a0, s + 0x88);
    W<u64>(s + 0x90, SmaaTargetWrapper());
    W<u64>(s + 0x98, SmaaTargetWrapper());
    const u32 target_format = R<u8>(Device() + 0x18a51) != 0 ? 0x1a : 0x57;
    SmaaTarget(R<u64>(s + 0x90), dw, dh, target_format);
    SmaaTarget(R<u64>(s + 0x98), dw, dh, target_format);
    W<u32>(s + 0xa0, 0);
    const u64 js = R<u64>(Device() + 0x2c8);
    const std::array<u32, 4> cb32 = Const4(0x025290b0), cb16 = Const4(0x025290d0);
    Buffer(js, {cb32[0], cb32[1], cb32[2], cb32[3], 0, 0}, s + 0xd0);
    {
        // blend: alpha-to-coverage and independent blend off, eight targets with blending off, the factors from 0x025290c0, mask 0xf
        alignas(16) u8 blend[0x104] = {};
        const std::array<u32, 4> f = Const4(0x025290c0);
        for (u32 k = 0; k < 8; ++k) {
            const u32 e = 4 + 0x20 * k;
            std::memcpy(blend + e + 4, f.data(), 16);
            blend[e + 0x1c] = 0xf;
        }
        CallG(CreateBlend, reinterpret_cast<u64>(blend), s + 0xe0);
    }
    {
        alignas(16) u8 ds[0x30] = {};
        CallG(CreateDepthStencil, reinterpret_cast<u64>(ds), s + 0xe8);
        ds[0xc] = 1;
        ds[0xd] = 0xff;
        ds[0xe] = 0xff;
        std::memcpy(ds + 0x10, reinterpret_cast<const void*>(Global(0x02500720)), 0x20);
        CallG(CreateDepthStencil, reinterpret_cast<u64>(ds), s + 0xf0);
        std::memcpy(ds + 0x10, reinterpret_cast<const void*>(Global(0x02500740)), 0x20);
        CallG(CreateDepthStencil, reinterpret_cast<u64>(ds), s + 0xf8);
    }
    const u64 js2 = R<u64>(Device() + 0x2c8);
    W<u32>(s + 0x2b0, w);
    W<u32>(s + 0x2b4, h);
    Buffer(js2, {cb16[0], cb16[1], cb16[2], cb16[3], 0, 0}, s + 0x2d0);
    Buffer(js2, {cb16[0], cb16[1], cb16[2], cb16[3], 0, 0}, s + 0x2f0);
    for (const u32 off : {0x110u, 0x178u, 0x1e0u, 0x248u}) {
        CallG(0x01f82b50, s + off, u64{w >> 1}, u64{h >> 1}, u64{format});
    }
    const std::array<u32, 4> cbs = Const4(0x025290e0);
    const u64 js3 = R<u64>(Device() + 0x2c8);
    W<u32>(s + 0x300, w);
    W<u32>(s + 0x304, h >> (h > 0x438 ? 1 : 0));
    Buffer(js3, {cbs[0], cbs[1], cbs[2], cbs[3], 0, 0}, s + 0x1450);
    std::memset(reinterpret_cast<void*>(s + 0x1460), 0, 0x40);
    W<u64>(s + 0x14a0, 0);
    CallG(0x01c95b90, s + 0x300, u64{0});
    LookupTexture1D(0x5a, 0x02714200, 0x2d0, s + 0x1498);
    LookupTexture1D(0x80, 0x027144d0, 0x400, s + 0x14a0);
    CallG(0x01eebdf0, s + 0x14b0, u64{w}, u64{h}, u64{format});
    CallG(0x01eebdf0, s + 0x14d8, u64{w}, u64{h}, u64{format});
    W<u32>(s + 0x1580, 0);
    CallG(0x01eebdf0, s + 0x1500, u64{w}, u64{h}, u64{R<u8>(Device() + 0x18a51) != 0 ? format : 0x1cu});
    CallG(0x01eebdf0, s + 0x1528, u64{w}, u64{h}, u64{format});
    CallG(0x01eebdf0, s + 0x1550, u64{w}, u64{h}, u64{format});
    ExposureTextures(s);
    ExposureTextures(s + 0x50);
    Buffer(R<u64>(Device() + 0x2c8), {cb16[0], cb16[1], cb16[2], cb16[3], 0, 0}, s + 0x40);
}
/// The tile-cull target set wrapper (0x90 bytes, vtable 0x026e74e0) made through 0x01c81180 (formats, count, size, clear, flags).
void TargetSet(u64 slot, u64 formats, u32 count, u32 w, u32 h, u32 clear, u32 flags) {
    const u64 o = CallG(GuestNew, u64{0x90});
    CallG(ObjectInit, o);
    W<u64>(o, Global(0x026e74e0));
    std::memset(reinterpret_cast<void*>(o + 0x20), 0, 0x6c);
    W<u64>(slot, o);
    CallG(TargetSetInit, o, formats, u64{count}, u64{w}, u64{h}, u64{clear}, u64{flags});
}
/// A structured buffer (size, the descriptor words from 0x02529130 or `c`, last word) with a buffer view and an unordered view of
/// `elements` elements of `format`.
void TileBuffer(u64 js, u32 bytes, const std::array<u32, 4>& c, u32 last, u64 out, u32 format, u32 elements, u64 srv, u64 uav) {
    Buffer(js, {bytes, c[0], c[1], c[2], c[3], last}, out);
    Srv(R<u64>(out), {format, 1, 0, elements}, srv);
    Uav(R<u64>(out), {format, 1, 0, elements, 0}, uav);
}
/// 0x01eee4a0: the tile-cull resources for a w x h frame (bundle t, flags): the old ones released first (0x01eed240), two
/// depth owners (+0x28 / +0x30), four target sets (+0 / +8 / +0x18 / +0x20, +0x18 depth-like when flags bit 8 of +0x59), with flag 2 the
/// per-tile light lists (32-pixel tiles: four buffers with their views, the counters, the 8-pixel tile grid), the helper at +0x40, the
/// 128x72x128 volume pair (+0x50, two 3D targets from one cleared 9 MB block, sized by 0x01eeaff0), with flag 4 the SMAA child (+0x48,
/// 0x01eebfc0) and its target set (+0x10).
void TileSetupOurs(u64 t, u32 w, u32 h, u32 flags) {
    CallG(0x01eed240, t, u64{w}, u64{h}, u64{flags});
    W<u32>(t + 0x58, flags);
    const bool alt = R<u8>(Device() + 0x18a53) != 0;
    for (const u32 off : {0x28u, 0x30u}) {
        const u64 o = CallG(GuestNew, u64{0x68});
        CallG(ObjectInit, o);
        W<u64>(o, Global(0x026f0190));
        std::memset(reinterpret_cast<void*>(o + 0x40), 0, 0x20);
        std::memset(reinterpret_cast<void*>(o + 0x20), 0, 0x20);
        W<u64>(o + 0x60, 0);
        W<u64>(t + off, o);
        CallG(DepthOwnerInit, o, u64{w}, u64{h});
    }
    const u32 format = alt ? 0xa : 0x1a;
    alignas(16) u32 formats[4] = {0x18, format, 0x1c, 0x1c};
    const u64 f = reinterpret_cast<u64>(formats);
    TargetSet(t, f, 4, w, h, 0, 0x20);
    formats[0] = format;
    TargetSet(t + 8, f, 1, w, h, 0, 0xa0);
    if ((R<u8>(t + 0x59) & 1) == 0) {
        formats[0] = format;
        TargetSet(t + 0x18, f, 1, w, h, 0, 0x20);
    } else {
        TargetSet(t + 0x18, Global(0x025de990), 1, w, h, 0xffff, 0x20);
    }
    TargetSet(t + 0x20, Global(0x025de994), 1, w, h, 0, 0x20);
    if ((R<u8>(t + 0x58) & 2) != 0) {
        const u64 b = CallG(GuestNew, u64{0x160});
        std::memset(reinterpret_cast<void*>(b), 0, 0x158);
        W<u64>(t + 0x38, b);
        const u64 js = R<u64>(Device() + 0x2c8);
        const std::array<u32, 4> c120 = Const4(0x02529120), c130 = Const4(0x02529130), c140 = Const4(0x02529140),
                                 c150 = Const4(0x02529150), c160 = Const4(0x02529160);
        Buffer(js, {c120[0], c120[1], c120[2], c120[3], 0, 0}, b + 0x150);
        const u32 tx = (w + 0x1f) >> 5, ty = (h + 0x1f) >> 5, tiles = tx * ty;
        TileBuffer(js, tiles * 0x80, c130, 0, b + 0x10, 0x39, tiles * 0x40, b + 0x18, b + 0x20);
        TileBuffer(js, tiles * 0x20, c130, 0, b + 0x28, 0x39, tiles * 0x10, b + 0x38, b + 0x48);
        TileBuffer(js, tiles * 0x10, c130, 0, b + 0x30, 0x39, tiles * 8, b + 0x40, b + 0x50);
        TileBuffer(js, tiles * 8, c130, 0, b + 0x60, 0x11, tiles, b + 0x68, b + 0x70);
        Buffer(js, {c140[0], c140[1], c140[2], c140[3], 0x30, 0xc}, b + 0x78);
        Uav(R<u64>(b + 0x78), {c150[0], c150[1], c150[2], c150[3], 1}, b + 0x80);
        Buffer(js, {tiles * 0x80, c160[0], c160[1], c160[2], c160[3], 4}, b + 0x88);
        Srv(R<u64>(b + 0x88), {0, 1, 0, tiles * 0x20}, b + 0x90);
        Uav(R<u64>(b + 0x88), {0, 1, 0, tiles * 0x20, 0}, b + 0x98);
        const u32 gx = (w + 7) >> 3;
        W<u32>(b, tx);
        W<u32>(b + 4, ty);
        W<u32>(b + 8, gx);
        W<u32>(b + 0xc, ((h + 7) >> 3) * gx);
        W<u32>(b + 0x58, (tx + 0x3f) >> 6);
    }
    W<u64>(t + 0x40, CallG(0x01ee4170));
    const u64 v = CallG(GuestNew, u64{0x50});
    std::memset(reinterpret_cast<void*>(v + 0xc), 0, 0x3c);
    W<u64>(t + 0x50, v);
    // Experiment (TLG_FOG_GRID=64x36, default the game's 128x72): cells of the fog volume across the view. It has the same size at every resolution, so at 320x180 a cell is 2.5 pixels wide
    // and the fog is the third most expensive pass. The program takes both numbers from its constants (LV_Size, 0x01eeaff0); the 128 steps in depth are fixed in it
    static const std::array<u32, 2> grid = [] {
        unsigned x = 0, y = 0;
        const char* e = std::getenv("TLG_FOG_GRID");
        return e != nullptr && std::sscanf(e, "%ux%u", &x, &y) == 2 && x >= 16 && x <= 0x80 && y >= 9 && y <= 0x48 ? std::array<u32, 2>{x, y} : std::array<u32, 2>{0x80, 0x48};
    }();
    W<u32>(v, grid[0]);
    W<u32>(v + 4, grid[1]);
    W<u32>(v + 8, 0x80);
    const u32 disp = R<u32>(Global(0x069b1820));
    const u64 block = CallG(GuestNewArray, u64{0x900000});
    std::memset(reinterpret_cast<void*>(block), 0, 0x900000);
    for (const u32 off : {0x18u, 0x20u}) {
        const u64 o = CallG(GuestNew, u64{0x60});
        CallG(ObjectInit, o);
        const u64 size = R<u64>(v);
        const u32 depth = R<u32>(v + 8);
        W<u64>(o, Global(0x026e7670));
        std::memset(reinterpret_cast<void*>(o + 0x20), 0, 0x10);
        W<u64>(o + 0x30, 0);
        std::memset(reinterpret_cast<void*>(o + 0x40), 0, 0x20);
        CallG(TargetInit, o, size & 0xffffffffu, size >> 32, u64{depth}, u64{1}, u64{0x80}, u64{0xa}, u64{0}, block, u64{1}, u64{1}, u64{0}, u64{0});
        W<u64>(v + off, o);
    }
    CallG(GuestDeleteArray, block);
    CallG(0x01eeaff0, v, u64{(disp >> 1) & 0x7fff}, u64{disp >> 17});
    if ((R<u8>(t + 0x58) & 4) != 0) {
        const u64 s = CallG(GuestNew, u64{0x1590});
        std::memset(reinterpret_cast<void*>(s), 0, 0x20);
        W<u32>(s + 0x20, 0x3f800000);
        std::memset(reinterpret_cast<void*>(s + 0x30), 0, 0x10);
        W<u64>(s + 0x40, 0);
        std::memset(reinterpret_cast<void*>(s + 0x50), 0, 0x20);
        W<u32>(s + 0x70, 0x3f800000);
        W<u32>(s + 0xa0, 0);
        std::memset(reinterpret_cast<void*>(s + 0xb0), 0, 0x20);
        W<u64>(s + 0xd0, 0);
        W<u64>(s + 0xe0, 0);
        std::memset(reinterpret_cast<void*>(s + 0x80), 0, 0x10);
        std::memset(reinterpret_cast<void*>(s + 0x2c0), 0, 0x10);
        W<u64>(s + 0x2d0, 0);
        std::memset(reinterpret_cast<void*>(s + 0x2e0), 0, 0x10);
        W<u64>(s + 0x2f0, 0);
        std::memset(reinterpret_cast<void*>(s + 0x310), 0, 0x1148);
        std::memset(reinterpret_cast<void*>(s + 0x1460), 0, 0x40);
        W<u64>(s + 0x14a0, 0);
        for (const u32 off : {0x14b8u, 0x14e0u, 0x1508u, 0x1530u, 0x1558u}) {
            std::memset(reinterpret_cast<void*>(s + off), 0, 0x20);
        }
        std::memset(reinterpret_cast<void*>(s + 0x100), 0, 0x1b8);
        W<u64>(t + 0x48, s);
        CallG(0x01eebfc0, s, u64{w}, u64{h});
        formats[0] = format;
        TargetSet(t + 0x10, f, 1, w, h, 0, 0xa0);
    }
}

// ---- the setup trace (TLG_POST_SETUP_TRACE=1) ----
struct TraceCall {
    std::string text;
    std::vector<u64> pointers; ///< raw pointer arguments, named at the end
    u64 out = 0;               ///< the slot the call writes its object into (0: none)
};
thread_local std::vector<TraceCall>* t_trace = nullptr;
thread_local int t_trace_depth = 0;
std::atomic<u64> trace_runs{0}, trace_calls{0};
bool TraceOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_POST_SETUP_TRACE"); return e != nullptr && e[0] == '1'; }();
    return on;
}
std::string Hex(u64 p, u32 n) {
    std::string s;
    for (u32 i = 0; i < n; ++i) {
        s += fmt::format("{:02x}", R<u8>(p + i));
    }
    return s;
}
/// One traced call: its name, the plain words, descriptor bytes as hex, pointer arguments as placeholders "@k".
void Trace(std::string_view name, std::initializer_list<u64> pointers, std::string text, u64 out = 0) {
    if (t_trace == nullptr) {
        return;
    }
    TraceCall c{fmt::format("{} {}", name, text), std::vector<u64>(pointers), out};
    t_trace->push_back(std::move(c));
    trace_calls.fetch_add(1, std::memory_order_relaxed);
}
u64 PS4_SYSV_ABI TraceTex2D(u64, u64 desc, u64 init, u64 out, u64, u64, u64, u64) {
    if (t_trace != nullptr) {
        Trace("tex2d", {init != 0 ? R<u64>(init) : 0, out}, fmt::format("desc {} init {} out @1", Hex(desc, 0x2c), init != 0 ? "@0 " + Hex(init + 8, 8) : "none"), out);
    }
    return 0;
}
u64 PS4_SYSV_ABI TraceTex1D(u64, u64 desc, u64 init, u64 out, u64, u64, u64, u64) {
    if (t_trace != nullptr) {
        Trace("tex1d", {init != 0 ? R<u64>(init) : 0, out}, fmt::format("desc {} init {} out @1", Hex(desc, 0x1c), init != 0 ? "@0 " + Hex(init + 8, 8) : "none"), out);
    }
    return 0;
}
u64 PS4_SYSV_ABI TraceSrv(u64 res, u64 desc, u64 out, u64, u64, u64, u64, u64) {
    if (t_trace != nullptr) {
        Trace("srv", {res, out}, fmt::format("res @0 desc {} out @1", Hex(desc, 0x10)), out);
    }
    return 0;
}
u64 PS4_SYSV_ABI TraceUav(u64 res, u64 desc, u64 out, u64, u64, u64, u64, u64) {
    if (t_trace != nullptr) {
        Trace("uav", {res, out}, fmt::format("res @0 desc {} out @1", Hex(desc, R<u32>(desc + 4) == 4 ? 12 : 0x14)), out);
    }
    return 0;
}
u64 PS4_SYSV_ABI TraceViewInit(u64 view, u64, u64, u64, u64, u64, u64, u64) {
    if (t_trace != nullptr) {
        Trace("viewinit", {R<u64>(view + 0x30), R<u64>(view), R<u64>(view + 8)},
              fmt::format("res @0 vt @1 refs {} kind {:x} desc {} +0x20 {:x} +0x28 {:x}", R<u64>(view + 8), R<u32>(view + 0x18),
                          Hex(view + 0x40, 12), R<u64>(view + 0x20), R<u64>(view + 0x28)));
    }
    return 0;
}
u64 PS4_SYSV_ABI TraceBuffer(u64, u64 desc, u64 init, u64 out, u64, u64, u64, u64) {
    if (t_trace != nullptr) {
        Trace("buffer", {out}, fmt::format("desc {} init {:x} out @0", Hex(desc, 0x18), init), out);
    }
    return 0;
}
u64 PS4_SYSV_ABI TraceBlend(u64 desc, u64 out, u64, u64, u64, u64, u64, u64) {
    if (t_trace != nullptr) {
        std::string d = Hex(desc, 2);
        for (u32 k = 0; k < 8; ++k) {
            const u64 e = desc + 4 + 0x20 * k;
            d += " " + Hex(e, 1) + "." + Hex(e + 4, 0x18) + "." + Hex(e + 0x1c, 1);
        }
        Trace("blend", {out}, fmt::format("desc {} out @0", d), out);
    }
    return 0;
}
u64 PS4_SYSV_ABI TraceDepthStencil(u64 desc, u64 out, u64, u64, u64, u64, u64, u64) {
    if (t_trace != nullptr) {
        Trace("depthstencil", {out}, fmt::format("desc {} out @0", Hex(desc, 0x30)), out);
    }
    return 0;
}
u64 PS4_SYSV_ABI TraceTargetInit(u64 o, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64, u64 rsp) {
    if (t_trace != nullptr) {
        Trace("target", {o, R<u64>(rsp + 0x10)},
              fmt::format("obj @0 vt {:x} {} {} {} {} {:x} | {:x} {:x} data @1 {:x} {:x} {:x} {:x}", R<u64>(o) - NativeDraw::ImageBase(), static_cast<u32>(a1),
                          static_cast<u32>(a2), static_cast<u32>(a3), static_cast<u32>(a4), static_cast<u32>(a5), R<u32>(rsp), R<u32>(rsp + 8),
                          R<u32>(rsp + 0x18), R<u32>(rsp + 0x20), R<u64>(rsp + 0x28), R<u32>(rsp + 0x30)));
    }
    return 0;
}
u64 PS4_SYSV_ABI TraceTargetSet(u64 o, u64 formats, u64 count, u64 w, u64 h, u64 clear, u64, u64 rsp) {
    if (t_trace != nullptr) {
        Trace("targetset", {o}, fmt::format("obj @0 vt {:x} formats {} count {} {}x{} clear {:x} flags {:x}", R<u64>(o) - NativeDraw::ImageBase(),
                                            Hex(formats, 4 * static_cast<u32>(count)), static_cast<u32>(count), static_cast<u32>(w),
                                            static_cast<u32>(h), static_cast<u32>(clear), R<u32>(rsp)));
    }
    return 0;
}
u64 PS4_SYSV_ABI TraceDepthOwner(u64 o, u64 w, u64 h, u64, u64, u64, u64, u64) {
    if (t_trace != nullptr) {
        Trace("depthowner", {o}, fmt::format("obj @0 vt {:x} {}x{}", R<u64>(o) - NativeDraw::ImageBase(), static_cast<u32>(w), static_cast<u32>(h)));
    }
    return 0;
}
u64 PS4_SYSV_ABI TileTeardown(u64 t, u64, u64, u64, u64, u64, u64, u64) {
    if (t_trace != nullptr) {
        Trace("release", {t}, "bundle @0");
    }
    return ReleaseTileTargets(t);
}
u64 PS4_SYSV_ABI TraceVolumeSize(u64 o, u64 a, u64 b, u64, u64, u64, u64, u64) {
    if (t_trace != nullptr) {
        Trace("volumesize", {o}, fmt::format("obj @0 {} {} | {}", static_cast<u32>(a), static_cast<u32>(b), Hex(o, 0x50)));
    }
    return 0;
}
u64 PS4_SYSV_ABI TraceSsao(u64 o, u64 a, u64, u64, u64, u64, u64, u64) {
    if (t_trace != nullptr) {
        Trace("ssao", {o}, fmt::format("obj @0 {} | {}", static_cast<u32>(a), Hex(o, 0x10)));
    }
    return 0;
}
/// The trace's pointers named: an object reached from the root's slots (labels by path), a slot inside one, an object some earlier call
/// wrote into its slot, an image address, a stack address.
void TraceFlush(u64 root, std::string_view what) {
    std::vector<TraceCall>& calls = *t_trace;
    struct Obj {
        u64 base, size;
        std::string label;
    };
    std::vector<Obj> objs{{root, what == "tile" ? 0x60u : 0x1590u, std::string{what}}};
    const auto add = [&](u64 p, u64 size, std::string label) {
        if (p > 0x10000 && (p >> 47) == 0) {
            objs.push_back({p, size, std::move(label)});
        }
    };
    if (what == "tile") {
        for (u32 off = 0; off < 0x58; off += 8) {
            add(R<u64>(root + off), off == 0x38 ? 0x160 : off == 0x48 ? 0x1590 : off == 0x50 ? 0x50 : 0x90, fmt::format("tile+{:x}", off));
        }
        if (const u64 v = R<u64>(root + 0x50); v != 0) {
            add(R<u64>(v + 0x18), 0x60, "tile+50+18");
            add(R<u64>(v + 0x20), 0x60, "tile+50+20");
        }
    }
    const u64 smaa = what == "tile" ? R<u64>(root + 0x48) : root;
    if (smaa != 0) {
        for (const u32 off : {0x90u, 0x98u}) {
            const u64 wr = R<u64>(smaa + off);
            add(wr, 0x68, fmt::format("smaa+{:x}", off));
            if (wr != 0) {
                add(R<u64>(wr + 0x60), 0x98, fmt::format("smaa+{:x}+60", off));
            }
        }
    }
    const u64 image = NativeDraw::ImageBase();
    u8 here = 0;
    const u64 stack = reinterpret_cast<u64>(&here);
    const auto name = [&](u64 p, size_t at) -> std::string {
        if (p == 0) {
            return "0";
        }
        for (const Obj& o : objs) {
            if (p >= o.base && p < o.base + o.size) {
                return fmt::format("[{}+{:x}]", o.label, p - o.base);
            }
        }
        for (size_t k = 0; k < at; ++k) {
            if (calls[k].out != 0 && R<u64>(calls[k].out) == p) {
                return fmt::format("obj#{}", k);
            }
        }
        if (p >= image && p < image + 0x6000000) {
            return fmt::format("G{:x}", p - image + 0x1000000);
        }
        if (p - stack + 0x100000 < 0x200000) {
            return "stack";
        }
        return "heap";
    };
    for (size_t k = 0; k < calls.size(); ++k) {
        std::string line = calls[k].text;
        for (size_t i = calls[k].pointers.size(); i-- > 0;) {
            const std::string token = fmt::format("@{}", i);
            for (size_t pos = line.find(token); pos != std::string::npos; pos = line.find(token, pos + 1)) {
                line.replace(pos, token.size(), name(calls[k].pointers[i], k));
            }
        }
        LOG_WARNING(Core, "setup-trace {} {}: {}", what, k, line);
    }
    for (const Obj& o : objs) {
        LOG_WARNING(Core, "setup-trace {} object {} size {:x}: vt {}", what, o.label, o.size, name(R<u64>(o.base), calls.size()));
    }
}
/// Runs a setup (ours or the engine's) with the trace on when asked; nested setups (SMAA inside tile cull) join the outer trace.
template <class F>
void Traced(u64 root, std::string_view what, F&& run) {
    if (!TraceOn()) {
        run();
        return;
    }
    std::vector<TraceCall> local;
    const bool outer = t_trace == nullptr;
    if (outer) {
        t_trace = &local;
    }
    ++t_trace_depth;
    run();
    --t_trace_depth;
    if (outer) {
        trace_runs.fetch_add(1, std::memory_order_relaxed);
        TraceFlush(root, what);
        t_trace = nullptr;
    }
}
SetupCounters smaa_setup, tile_setup;

u64 PS4_SYSV_ABI SmaaSetup(u64 s, u64 w, u64 h, u64, u64, u64, u64, u64) {
    smaa_input.Observe(static_cast<u32>(w), static_cast<u32>(h), 0);
    // start-up builds twice (1080p, then 4K); a third build is a size change during play
    if (static std::atomic<u32> builds{0}; builds.fetch_add(1, std::memory_order_relaxed) >= 2) {
        TLG_C_PATH("a10_smaa_rebuild", "rebuilt at {}x{} after {} presents", w, h, Core::DebugServer::PresentCount());
    }
    if (LegacySetup("smaa")) {
        smaa_setup.fallback_calls.fetch_add(1, std::memory_order_relaxed);
        static const u64 original = Core::GuestHooks::OriginalEntry("SmaaResourceSetup");
        Traced(s, "smaa", [&] { reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64)>(original)(s, w, h); });
        return SetupHandled;
    }
    smaa_setup.calls.fetch_add(1, std::memory_order_relaxed);
    Traced(s, "smaa", [&] { SmaaSetupOurs(s, static_cast<u32>(w), static_cast<u32>(h)); });
    return SetupHandled;
}
u64 PS4_SYSV_ABI TileSetup(u64 t, u64 w, u64 h, u64 flags, u64, u64, u64, u64) {
    tile_setup_input.Observe(static_cast<u32>(w), static_cast<u32>(h), static_cast<u32>(flags));
    // start-up builds twice (1080p, then 4K); a third build is a size change during play
    if (static std::atomic<u32> builds{0}; builds.fetch_add(1, std::memory_order_relaxed) >= 2) {
        TLG_C_PATH("a10_tile_rebuild", "rebuilt at {}x{} after {} presents", w, h, Core::DebugServer::PresentCount());
    }
    if (LegacySetup("tile")) {
        tile_setup.fallback_calls.fetch_add(1, std::memory_order_relaxed);
        static const u64 original = Core::GuestHooks::OriginalEntry("TileCullResourceSetup");
        Traced(t, "tile", [&] { reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(original)(t, w, h, flags); });
        return SetupHandled;
    }
    tile_setup.calls.fetch_add(1, std::memory_order_relaxed);
    Traced(t, "tile", [&] { TileSetupOurs(t, static_cast<u32>(w), static_cast<u32>(h), static_cast<u32>(flags)); });
    return SetupHandled;
}

nlohmann::json SetupReport(const SetupCounters& stats) {
    return {{"calls", stats.calls.load()}, {"fallback_calls", stats.fallback_calls.load()},
            {"textures", stats.textures.load()}, {"srvs", stats.srvs.load()}, {"uavs", stats.uavs.load()},
            {"rtvs", stats.rtvs.load()}, {"failures", stats.failures.load()}};
}

} // namespace

u64 FindHandler(const char* name) {
    const std::string_view n{name};
    if (n == "postprocess_setup") {
        return reinterpret_cast<u64>(&PostProcessSetup);
    }
    if (n == "bloom_setup") {
        return reinterpret_cast<u64>(&BloomSetup);
    }
    if (n == "smaa_setup") {
        return reinterpret_cast<u64>(&SmaaSetup);
    }
    if (n == "tile_setup") {
        return reinterpret_cast<u64>(&TileSetup);
    }
    if (n == "tile_teardown") {
        return reinterpret_cast<u64>(&TileTeardown);
    }
    if (n == "setup_trace_tex2d") {
        return reinterpret_cast<u64>(&TraceTex2D);
    }
    if (n == "setup_trace_tex1d") {
        return reinterpret_cast<u64>(&TraceTex1D);
    }
    if (n == "setup_trace_srv") {
        return reinterpret_cast<u64>(&TraceSrv);
    }
    if (n == "setup_trace_uav") {
        return reinterpret_cast<u64>(&TraceUav);
    }
    if (n == "setup_trace_viewinit") {
        return reinterpret_cast<u64>(&TraceViewInit);
    }
    if (n == "setup_trace_buffer") {
        return reinterpret_cast<u64>(&TraceBuffer);
    }
    if (n == "setup_trace_blend") {
        return reinterpret_cast<u64>(&TraceBlend);
    }
    if (n == "setup_trace_depthstencil") {
        return reinterpret_cast<u64>(&TraceDepthStencil);
    }
    if (n == "setup_trace_target") {
        return reinterpret_cast<u64>(&TraceTargetInit);
    }
    if (n == "setup_trace_targetset") {
        return reinterpret_cast<u64>(&TraceTargetSet);
    }
    if (n == "setup_trace_depthowner") {
        return reinterpret_cast<u64>(&TraceDepthOwner);
    }
    if (n == "setup_trace_volumesize") {
        return reinterpret_cast<u64>(&TraceVolumeSize);
    }
    if (n == "setup_trace_ssao") {
        return reinterpret_cast<u64>(&TraceSsao);
    }
    if (n == "post_tile_cull") {
        return reinterpret_cast<u64>(&TileLightCull);
    }
    if (n == "post_tile_cull_end") {
        return reinterpret_cast<u64>(&TileLightCullEnd);
    }
    if (n == "post_volume_list") {
        return reinterpret_cast<u64>(&VolumeListPass);
    }
    if (n == "post_volume_list_verify") {
        return reinterpret_cast<u64>(&VolumeListVerify);
    }
    if (n == "post_filter") {
        return reinterpret_cast<u64>(&PostFilterDriver);
    }
    if (n == "post_filter_end") {
        return reinterpret_cast<u64>(&PostFilterEnd);
    }
    if (n == "post_light_volumes") {
        return reinterpret_cast<u64>(&DrawLightVolumes);
    }
    if (n == "post_light_volumes_snap1") {
        return reinterpret_cast<u64>(&DrawLightVolumesSnap1);
    }
    if (n == "post_light_volumes_snap2") {
        return reinterpret_cast<u64>(&DrawLightVolumesSnap2);
    }
    if (n == "post_light_volumes_end") {
        return reinterpret_cast<u64>(&DrawLightVolumesEnd);
    }
    if (n == "post_shadow_views") {
        return reinterpret_cast<u64>(&ShadowViewPass);
    }
    if (n == "post_shadow_views_verify") {
        return reinterpret_cast<u64>(&ShadowViewVerify);
    }
    return 0;
}

nlohmann::json Report() {
    return {{"enabled", !LegacyOn()},
            {"setup", {{"postprocess", SetupReport(post_setup)}, {"bloom", SetupReport(bloom_setup)}, {"smaa", SetupReport(smaa_setup)},
                       {"tile_cull", SetupReport(tile_setup)}, {"trace", {{"runs", trace_runs.load()}, {"calls", trace_calls.load()}}},
                       {"teardown", {{"calls", teardown_calls.load()}, {"fallback_calls", teardown_fallback.load()},
                                     {"populated_calls", teardown_populated.load()}}},
                       {"inputs", {{"postprocess", post_input.Report("format")}, {"bloom", bloom_input.Report("format")},
                                   {"smaa", smaa_input.Report()}, {"tile_cull", tile_setup_input.Report("flags")}}}}},
            {"trace", NativeCtxTrace::Report()},
            {"tile_cull", {{"calls", cull_calls.load()}}},
            {"shadow_views", {{"calls", sv_calls.load()}, {"points", sv_points.load()}, {"views", sv_views.load()}, {"singular", sv_singular.load()},
                              {"map_failed", sv_map_failed.load()}}},
            {"volume_list", {{"calls", vl_calls.load()}, {"rows", vl_rows.load()}, {"dispatches", vl_dispatches.load()}, {"added", vl_added.load()},
                             {"removed", vl_removed.load()}}},
            {"volume_list_verify", {{"calls", vlv_calls.load()}, {"words_differ", vlv_words_differ.load()}}},
            {"post_filter", {{"calls", pf_calls.load()}, {"engine_variant", pf_engine_variant.load()}, {"off", pf_skipped.load()},
                             {"modes", {pf_mode[0].load(), pf_mode[1].load(), pf_mode[2].load(), pf_mode[3].load()}}, {"exposure", pf_exposure.load()},
                             {"bloom", pf_bloom.load()}, {"lens", pf_lens.load()}}},
            {"light_volumes", {{"calls", lv_calls.load()}, {"volumes", lv_volumes.load()}, {"skipped", lv_skipped.load()}, {"shadowed", lv_shadowed.load()}}},
            {"light_volumes_verify", {{"runs", lvv_runs.load()}, {"same", lvv_same.load()}, {"differ", lvv_differ.load()}, {"first", [] {
                                          std::lock_guard lock{lvv_mutex};
                                          return lvv_first;
                                      }()}}},
            {"shadow_views_verify", {{"calls", svv_calls.load()}, {"views", svv_views.load()}, {"words_differ", svv_words_differ.load()}}}};
}

} // namespace Core::NativePostEffects
