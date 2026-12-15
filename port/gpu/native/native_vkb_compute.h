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
    u8 kind{};              ///< 1 shader resource view (ctx + 0x1980, 128), 2 sampler (+ 0x2000, 16), 3 constant buffer (+ 0x500, 16), 4 unordered access view (+ 0x2098, 8)
    u8 slot{};
    ObjectRef object{};     ///< kinds 1, 2 and 4
    ConstRange cb{};        ///< kind 3: owned bytes of DispatchDesc::constants (with `buffer` naming the engine object, which a flat stage's table needs), or the
                            ///< engine buffer object (bound where the engine renamed it: a counted legacy dependency)
    u32 initial_count{~0u}; ///< kind 4: the append counter's start value (ctx + 0x20d8 + 4 slot); ~0: kept (no GDS fill)
};
/// A dispatch described explicitly, with no device context. `slots` sorted by (kind, slot): every slot the module's Sources read, and for a module with flat
/// user data every slot of its usage table and of the engine's masks of the tables it uses.
struct DispatchDesc {
    enum class Queue : u8 { Graphics, Async };
    Queue queue{Queue::Graphics}; ///< v1: Graphics only (Async is refused: QueueMismatch)
    bool fenced{};                ///< census only: under VKB a fenced dispatch records as a plain one (native_draw.cpp TagDispatchFenced)
    u32 x{}, y{}, z{};            ///< the game's group counts (before the wide-loop patches); unused when `args` is set
    ObjectRef args{};             ///< indirect: the argument buffer object (12 bytes at args_offset)
    u32 args_offset{};
    ObjectRef cs{};               ///< the engine compute shader object (ctx + 0x4670)
    u32 gds_base{};               ///< ctx + 0x130b8 (read once per pass by the producer)
    std::vector<SlotRef> slots;
    std::vector<u8> constants;
    /// Back to the defaults; the two vectors keep their capacity
    void Clear() {
        std::vector<SlotRef> keep_slots = std::move(slots);
        std::vector<u8> keep_constants = std::move(constants);
        keep_slots.clear(), keep_constants.clear();
        *this = DispatchDesc{};
        slots = std::move(keep_slots), constants = std::move(keep_constants);
    }
};
/// Refusal reasons of DispatchNative / CanDispatchNative (compute report "native.refused")
enum class NativeWhy : u32 { NotReady, NoShader, VariantMissing, SlotMissing, FlatUnresolved, Unsupported, HandOver, ObjectStale, QueueMismatch, ZeroGroups, Count };
/// Issued through the same resolution and recording as a captured dispatch of the device context, on the graphics queue (it opens the queue scope itself,
/// issue 74). False: nothing was done (refused, counted by reason). True with native.submit_failed advanced: dropped while resolved (as a captured dispatch
/// would be); the caller must not issue it again. Takes none of TakeDispatch's context side effects (stamps, counters, pending maps): the producer's boundary.
[[nodiscard]] bool DispatchNative(const DispatchDesc& desc, Site site);
/// What DispatchNative checks before it does anything, with no side effect beyond counters (a whole pass is checked before its first dispatch)
[[nodiscard]] bool CanDispatchNative(const DispatchDesc& desc, NativeWhy* why = nullptr);
/// C8f verify: the candidate's canonical record (no side effect); false: refused
bool DescribeNative(const DispatchDesc& desc, Core::C8::DrawRecord& out);
/// C8f verify: while set on this thread, every captured device dispatch appends its canonical record (built before resolution) to `sink` (null: off)
void SetReferenceSink(Core::C8::PassRecord* sink);
/// Native dispatches dropped by Submit after DispatchNative accepted them (a pass compares it before and after)
[[nodiscard]] u64 NativeSubmitFailed();

bool LanternCensusActive();
void LanternDrawRead(u64 address, u64 size, u64 vs_hash, u64 ps_hash, u32 stage, u32 slot);
} // namespace Core::Vkb::Compute
