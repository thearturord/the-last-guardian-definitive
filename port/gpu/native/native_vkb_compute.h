// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <vector>
#include <nlohmann/json_fwd.hpp>
#include "common/types.h"
#include "native/native_vkb_graphics.h"

/// V3 of the engine-to-Vulkan backend (documents/tlg/native plan/engine-vulkan-backend-notes.md, note 9): the engine's compute shaders as our own pipelines.
/// V3a: a dispatch of the device context finds (or compiles, once per variant) our pipeline for the bound compute shader: the program from the shader's Gnm block, the user data its
/// input usage table describes, our pipeline layout, and the slot map (which engine slot every resource the module reads is). Nothing is dispatched yet.
namespace Core::Vkb::Compute {

/// V3b: a compiled variant is bound from the engine slots (buffers in place, our image views and samplers) and recorded into the frame stream (native_vkb_stream.h).
/// A dispatch of the device context `ctx` (game thread): group counts, or the guest address of the indirect arguments (x, y, z then unused)
void Dispatch(u64 ctx, u32 x, u32 y, u32 z, u64 indirect_address);
/// V3a part 2: a dispatch of the async compute context `jcc` (its own slot tables and offset-table layout; its append counters' initial values go into our GDS first)
void DispatchAsync(u64 jcc, u32 x, u32 y, u32 z);

/// After the frame's submission has finished (SubmitGraphics): the GPU time of its dispatches, by shader
void FrameDone();

/// Debug (tint hunt, 2026-11-16; /vkb_dump_frame): over the next `submits` graphics submissions, every dispatch dumps each image of at least `min_width` wide
/// it reads or writes, once per image, right after the dispatch, at most `max_images` (log/vkb_image_dump, names in dispatch order). Returns what was armed.
[[nodiscard]] nlohmann::json ArmFrameDump(u32 submits, u32 min_width, u32 max_images);

[[nodiscard]] nlohmann::json Report();

// ---- C8f: the typed compute entry (native plan/c8/c8f-dispatch-native-contract.md, section 2) -----------------------------------------------------------
using Graphics::ConstRange;
using Graphics::ObjectRef;
using Graphics::Site;
/// One engine slot of the compute stage the module reads, by the UserLayout tag kinds (the Source kinds of a compiled variant)
struct SlotRef {
    u8 kind{};              ///< 1 shader resource view (ctx + 0x1980, 128), 2 sampler (+ 0x2000, 16), 3 constant buffer (+ 0x500, 16), 4 unordered access view (+ 0x2098, 8);
                            ///< async: 1 (jcc + 0x1d18, 32), 2 (+ 0x2178, 16), 3 (+ 0x21f8, 16), 4 (+ 0x2118, 8)
    u8 slot{};
    ObjectRef object{};     ///< kinds 1, 2 and 4
    ConstRange cb{};        ///< kind 3: owned bytes of DispatchDesc::constants (with `buffer` naming the engine object, which a flat stage's table needs), or the
                            ///< engine buffer object (bound where the engine renamed it: a counted legacy dependency)
    u32 initial_count{~0u}; ///< kind 4: the append counter's start value (ctx + 0x20d8 + 4 slot; async: jcc + 0x2158 + 4 slot); ~0: kept (no GDS fill)
};
/// A dispatch described explicitly, with no device context. `slots` sorted by (kind, slot): every slot the module's Sources read, and for a module with flat
/// user data every slot of its usage table and of the engine's masks of the tables it uses (async: every slot of the shader's four masks, + 0xe4 samplers,
/// + 0xe0 constant buffers, + 0xf0 resources, + 0x100 unordered access views).
struct DispatchDesc {
    enum class Queue : u8 { Graphics, Async };
    /// Async (C8 async): a dispatch of an async compute context (TagAsc's), on the game queue `async_queue`; its variant is the async one (AsyncVariantKey) and
    /// its user data the async layout, built from `staging` and the words below as BuildAsyncLayout builds it from the context
    Queue queue{Queue::Graphics};
    bool fenced{};                ///< census only: under VKB a fenced dispatch records as a plain one (native_draw.cpp TagDispatchFenced)
    u32 x{}, y{}, z{};            ///< the game's group counts (before the wide-loop patches); unused when `args` is set
    ObjectRef args{};             ///< indirect: the argument buffer object (12 bytes at args_offset)
    u32 args_offset{};
    ObjectRef cs{};               ///< the engine compute shader object (ctx + 0x4670)
    u32 gds_base{};               ///< ctx + 0x130b8 (read once per pass by the producer); async: jcc + 0x22f8
    // async only: the context's words the layout reads, at the dispatch (before its side effects)
    u32 async_queue{};            ///< issue 74: the game queue (NativeDraw::AsyncContextQueue: jcc + 0x1c88; or UnknownQueue / NoQueue as it says)
    u32 counter_range{};          ///< jcc + 0x1940
    u32 immediate{};              ///< jcc + 0x1944
    u64 global_table{};           ///< jcc + 0x118
    std::vector<u32> staging;     ///< jcc + 0x138: at least the shader's table size in dwords (cs + 0x130, u16)
    std::vector<SlotRef> slots;
    std::vector<u8> constants;
    /// Back to the defaults; the vectors keep their capacity
    void Clear() {
        std::vector<SlotRef> keep_slots = std::move(slots);
        std::vector<u8> keep_constants = std::move(constants);
        std::vector<u32> keep_staging = std::move(staging);
        keep_slots.clear(), keep_constants.clear(), keep_staging.clear();
        *this = DispatchDesc{};
        slots = std::move(keep_slots), constants = std::move(keep_constants), staging = std::move(keep_staging);
    }
};
/// Refusal reasons of DispatchNative / CanDispatchNative (compute report "native.refused")
enum class NativeWhy : u32 { NotReady, NoShader, VariantMissing, SlotMissing, FlatUnresolved, Unsupported, HandOver, ObjectStale, QueueMismatch, ZeroGroups, Count };
/// Issued through the same resolution and recording as a captured dispatch of the device context, on the graphics queue (it opens the queue scope itself,
/// issue 74); an Async description as a captured dispatch of the async context, in the scope of its `async_queue` (TagAsc's), with the async kill switches.
/// The async context's side effects (NativeDraw::AsyncContextEffects) are the producer's, as the device context's are. False: nothing was done (refused, counted by reason). True with native.submit_failed advanced: dropped while resolved (as a captured dispatch
/// would be); the caller must not issue it again. Takes none of TakeDispatch's context side effects (stamps, counters, pending maps): the producer's boundary.
[[nodiscard]] bool DispatchNative(const DispatchDesc& desc, Site site); ///< (C8 rev. 3: DispatchNativeEx(...).Issued())
/// What DispatchNative checks before it does anything, with no side effect beyond counters (a whole pass is checked before its first dispatch)
[[nodiscard]] bool CanDispatchNative(const DispatchDesc& desc, NativeWhy* why = nullptr);
// Read the actual pipeline interface before accepting a typed producer.
// Conservative subset: all writes are known buffer UAV slots.
struct BufferWrites { u64 program{}; u32 buffers{}, images{}, samplers{}, mask{}, uavs{}; };
[[nodiscard]] bool InspectBuffers(const DispatchDesc&, BufferWrites&, NativeWhy&);
/// C8f verify: the candidate's canonical record (no side effect); false: refused
bool DescribeNative(const DispatchDesc& desc, Core::C8::DrawRecord& out);
/// C8f verify: while set on this thread, every captured device dispatch appends its canonical record (built before resolution) to `sink` (null: off).
/// `async`: the captured dispatches of the async context instead (an async family's verify); the other queue's are not recorded.
void SetReferenceSink(Core::C8::PassRecord* sink, bool async = false);
/// Native dispatches dropped by Submit after DispatchNative accepted them. A diagnostic total only: a per-dispatch decision uses DispatchNativeEx (another
/// thread's drop moves this counter too).
[[nodiscard]] u64 NativeSubmitFailed();
/// C8 rev. 3: the explicit outcome of one native dispatch, decided on the calling thread at the point of the drop (Graphics::DrawOutcome's model: Rejected,
/// Dropped, Recorded; Accepted is never returned). `drop`: the Submit exit (Image is the captured path's own skip: Graphics::DropClass::Tolerated).
enum class DispatchDrop : u8 { None, MultiBinding, Special, SharedMemory, Buffer, Image, Sampler, IndirectArgs, Injected, Count };
[[nodiscard]] const char* DispatchDropName(DispatchDrop d);
struct DispatchResult {
    Graphics::DrawOutcome outcome{Graphics::DrawOutcome::Rejected};
    NativeWhy why{NativeWhy::Count}; ///< Rejected: the refusal reason
    u64 job_key{};                   ///< Recorded / Dropped: this dispatch's native key (Graphics::DrawResult::job_key's scheme); 0: nothing issued
    DispatchDrop drop{DispatchDrop::None};
    bool injected{};                 ///< the TLG_C8_INJECT_DROP hook (shared with the thread's draws)
    bool killed{};                   ///< a kill experiment skipped it (NoAsyncDispatch, DebugSkip): Recorded, as DispatchNative's true
    [[nodiscard]] bool Issued() const {
        return outcome == Graphics::DrawOutcome::Dropped || outcome == Graphics::DrawOutcome::Recorded;
    }
    [[nodiscard]] Graphics::DropClass Class() const; ///< None / Tolerated (Image) / Injected / Failure
};
[[nodiscard]] DispatchResult DispatchNativeEx(const DispatchDesc& desc, const Site& site);
[[nodiscard]] DispatchResult LastDispatchResult(); ///< this thread's latest DispatchNativeEx / DispatchNative
[[nodiscard]] u64 NativeInjectedDrops();

bool LanternCensusActive();
void LanternDrawRead(u64 address, u64 size, u64 vs_hash, u64 ps_hash, u32 stage, u32 slot);
} // namespace Core::Vkb::Compute
