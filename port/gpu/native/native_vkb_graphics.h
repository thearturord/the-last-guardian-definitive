// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <memory>
#include <span>
#include <utility>
#include <vector>
#include <nlohmann/json_fwd.hpp>
#include "common/types.h"

namespace VkbShader {
struct Info;
}
namespace VkbVulkan {
struct FixedState;
}
namespace Core::C8 {
struct DrawRecord;
struct PassRecord;
}

/// V4 of the engine-to-Vulkan backend (documents/tlg/native plan/engine-vulkan-backend.md): the engine's draws as our own graphics pipelines and passes.
/// V4a: a draw of the device context finds (or compiles, once per variant) our pipeline for the bound vertex and pixel shaders: the programs from their Gnm blocks, the shader
/// environments from the shader objects, the user data their input usage tables describe (the fetch shader and the vertex buffer table included), the fixed-function state from the
/// engine's state objects, the colour and depth target descriptions from the bound views; the slot map of both stages and of the vertex attributes. Nothing is drawn yet.
namespace Core::Vkb::Graphics {

/// A draw of the device context `ctx` (game thread): kind 0 indexed, 1 auto, 2 indirect; the engine's arguments
void Draw(u64 ctx, u32 kind, u64 a1, u64 a2, u64 a3);

/// C8b (native plan/c8/c8b-vkb-typed-entry.md): a draw described explicitly, with no device context. The engine's resources are named by object, id (+0x10,
/// never reused) and pointer generation; the backend resolves them to its own objects as for a captured draw. Owned constant bytes are copied into the host
/// ring by DrawNative on the calling thread; the caller keeps them until it returns.
struct Site {
    u64 ghidra{}; ///< the original draw site this draw replaces (the decal loop's 0x01c727a7); 0: none
    u8 family{};  ///< Core::C8::Pass
    std::atomic<u64>* particle_rows{}; ///< opt in to S21 record twins, count issued rows
};
struct ObjectRef {
    u64 object{};
    u64 id{};          ///< object + 0x10 when the producer took it (0: not checked)
    u32 pointer_gen{}; ///< Core::Vkb::ObjectPointerGen(object) when the producer took it
};
/// C8 rev3 r3g7: an immutable constant block shared by many draws (a unit's material or pass block). Made once by the producer (MakeConstBlock: the bytes are
/// moved in, the hash computed there once); never changed afterwards. Draws refer to it by ConstRange::Kind::Shared; the backend binds it through its owned
/// block dedupe with this hash (no per-draw copy into DrawDesc::constants, no rehash). The bytes bound and the canonical record are those of an Owned range
/// holding the same bytes.
struct ConstBlock {
    std::vector<u8> bytes;
    u64 hash{}; ///< ConstBlockHash(bytes)
};
/// The owned block hash the backend's dedupe uses (FNV-1a over 8-byte words, then the tail bytes, seeded with the size; folded)
[[nodiscard]] u64 ConstBlockHash(std::span<const u8> bytes);
/// The only way to make a ConstBlock (non-empty bytes; the hash set). Thread-safe; the block may be shared across threads and units.
[[nodiscard]] std::shared_ptr<const ConstBlock> MakeConstBlock(std::vector<u8> bytes);
struct ConstRange {
    enum class Kind : u8 { None, Owned, Engine, Shared };
    Kind kind{Kind::None};
    u32 offset{}, size{}; ///< Owned: the bytes [offset, offset + size) of DrawDesc::constants. Shared: unused (0): the whole block is bound
    ObjectRef buffer{};   ///< Engine: the engine's constant buffer, bound where the engine renamed it (a legacy dependency, counted). Owned / Shared: optional
                          ///< (the engine buffer it replaces, for the producer's audits)
    std::shared_ptr<const ConstBlock> block; ///< Shared (r3g7): the block (kept alive by the description; graphics draws only, a dispatch refuses it)
};
struct SlotBinding {
    u8 stage{}; ///< 0 vertex, 1 pixel
    u8 kind{};  ///< 1 shader resource view, 2 sampler, 3 constant buffer
    u8 slot{};
    ObjectRef object{}; ///< kinds 1 and 2
    ConstRange cb{};    ///< kind 3
};
/// C8c: the index buffer of an indexed or indirect draw: the engine's index view object (ctx + 0x58), its format (ctx + 0x60) and type (ctx + 0x64)
struct IndexBinding {
    ObjectRef view{};
    u32 format{}; ///< 0x39 (R16_UINT) is the only one taken, as for a captured draw
    u32 type{};   ///< 0: 16 bit, 1: 32 bit
};
/// C8c (P-A6): one vertex buffer slot of a draw with vertex input (ctx + 0x70 / + 0x170 / + 0x1f0 for that slot)
struct VertexBinding {
    u8 slot{};
    ObjectRef buffer{};
    u32 stride{}, offset{};
};
/// C8 rev3 r3g10: an immutable binding list shared by the draws that bind the same slots (MakeSlotSet sorts it and hashes it once). A DrawDesc with
/// `slot_set` set has an empty `slots`; every reader goes through SlotsOf. Records are those of the same list held in `slots`.
struct SlotSet {
    std::vector<SlotBinding> slots; ///< sorted by (stage, kind, slot)
    u64 hash{};                     ///< over every field the backend reads (objects, ids, generations, constant ranges and block pointers)
};
[[nodiscard]] std::shared_ptr<const SlotSet> MakeSlotSet(std::vector<SlotBinding> slots);
struct PortDraw; ///< r3g8: a description's port handles (PortResolver; opaque)
struct PortUnit;
struct DrawDesc {
    u32 kind{1}; ///< 0 indexed (count, first, base_vertex), 1 auto (count, first), 2 indirect (its arguments at args + args_offset); 0 and 2 need `index`
    u32 count{}, first{}, instances{1}; ///< (kind 2: the arguments hold count, first and instances; these are not used)
    s32 base_vertex{};    ///< kind 0: the engine's third draw argument
    IndexBinding index{}; ///< kinds 0 and 2
    ObjectRef args{};     ///< kind 2: the argument buffer object (20 bytes: VkDrawIndexedIndirectCommand)
    u32 args_offset{};    ///< kind 2: their byte offset in it (4-aligned)
    ObjectRef vs{}, ps{};
    u64 fetch{}, input_layout{};               ///< vertex input: the fetch object (FetchObjectOf's answer) and the input layout object; both 0 without
    std::array<VertexBinding, 2> vertex{};     ///< with input_layout: the vertex buffer slots its elements name
    u8 vertex_count{};
    const VkbVulkan::FixedState* fixed{}; ///< interned (Core::NativeDraw::FixedStateFrom)
    std::array<u64, 24> fixed_key{};      ///< its key words (FixedStateFrom's `key`)
    u32 rtv_count{};
    std::array<ObjectRef, 8> rtv{}; ///< slot 7: the target-7 object
    ObjectRef dsv{};
    std::vector<SlotBinding> slots; ///< sorted by (stage, kind, slot): every slot the stages read and every SRV slot their masks name (empty with slot_set)
    std::shared_ptr<const SlotSet> slot_set; ///< r3g10: set: the shared list in place of `slots` (read through SlotsOf)
    std::vector<u8> constants;
    /// r3g8 (TLG_C8_PORT_HANDLES=1): set by PortResolver::Resolve at publication. When present (and the switch on) the record path uses it instead of the engine
    /// objects: the variant, the input elements and port-owned copies of every referenced object's words; no engine-object read, no pointer-generation check.
    std::shared_ptr<const PortDraw> port;
    /// Back to the defaults; the two vectors keep their capacity (one DrawDesc per producer thread)
    void Clear() {
        std::vector<SlotBinding> keep_slots = std::move(slots);
        std::vector<u8> keep_constants = std::move(constants);
        keep_slots.clear(), keep_constants.clear();
        *this = DrawDesc{};
        slots = std::move(keep_slots), constants = std::move(keep_constants);
    }
};
/// r3g10: the description's binding list (the shared slot set when there is one)
[[nodiscard]] inline const std::vector<SlotBinding>& SlotsOf(const DrawDesc& d) {
    return d.slot_set ? d.slot_set->slots : d.slots;
}
/// On the recording thread, by a job that bound graphics state of its own: the next draw sends everything again
void ForgetDrawState();
/// Refusal reasons of DrawNative / CanDrawNative (graphics report "native.refused")
/// C8d (P-A7) FetchMissing: an input layout with no fetch shader for the vertex shader yet (the captured path's fetch gate: the engine makes it at a captured draw),
/// or a fetch object other than the one the vertex shader has now (Core::NativeDraw::FetchObjectFor)
/// C8l: HandOver is no longer given (the AA / frame generation / HDR output hand-overs are made from the job, as for a captured draw), unless
/// TLG_C8_NATIVE_HANDOVER=0.
/// C8i: flat user-data stages are described (FlatStage is no longer given). FlatSlotMissing: a slot the stage's flat layout reads (a direct input, or a slot the
/// engine's masks name for a table input) has no entry in `slots` (an entry naming no object is an empty slot), or a vertex buffer slot an input layout
/// element uses has no entry in `vertex`. FlatInput: an input the layout cannot be built from a description for (an unordered access view in a graphics
/// stage, the global table, an unknown type; at stage 0 the fetch shader without `fetch`, the vertex table without `input_layout`).
enum class NativeWhy : u32 {
    NotReady, Kind, NoFixed, VariantMissing, FlatStage, RecordStage, Attributes, SlotMissing, Unsupported, HandOver, ObjectStale, FetchMissing, FlatSlotMissing, FlatInput,
    Count
};
/// The draw is issued through the same resolution, publication and recording as a captured one (graphics queue). False: nothing was done (refused, counted
/// by reason). True with the report's native.submit_failed advanced: the draw was dropped while it was resolved, as a captured draw would be; the caller must
/// not issue it again. (C8 rev. 3: a wrapper of DrawNativeEx, `Issued()`.)
[[nodiscard]] bool DrawNative(const DrawDesc& desc, Site site);
/// What DrawNative checks before it does anything, with no side effect (a whole pass is checked before its first draw)
[[nodiscard]] bool CanDrawNative(const DrawDesc& desc, NativeWhy* why = nullptr);
/// C8m: does this draw hand work to the AA, frame generation or the HDR output from its job (the HDR output pass, the motion pass, the final enlarge quad,
/// the game's SMAA: CanDrawNativeLocked's C8l list)? 1 yes, 0 no, -1 unknown (no variant of its key yet, or the description's own checks refuse it). An
/// outcheck must not draw such a draw a second time (the hand-over would run twice); no side effect.
[[nodiscard]] int HandOverDraw(const DrawDesc& desc);
/// C8d (P-A5, TLG_C8_NATIVE_LEAN=1, default off): the native lean row. CanDrawNative and DrawNative find the variant through a per-thread cache keyed by the
/// description's words (the graphics mutex only on a miss). In a record pass (a cascade or worker z pass, or every pass with TLG_VKB_RECORD_ALL on), an
/// indexed or indirect draw whose variant has a record-mode twin appends a row to the open batch of its targets, as a lean captured draw does; the first draw
/// of a batch opens it through Submit with the twin. Owned constant blocks are written into the host ring once per distinct block. Any other draw, and a
/// draw whose row cannot be built, takes the current path. DescribeNative is not changed.
[[nodiscard]] bool NativeLeanOn();
/// W2 (TLG_C8_NATIVE_LEAN_RT=1, default off): a native draw the lean row does not take (auto draws, variants with no record-mode twin: the render-thread
/// families) finds its plain variant through the same per-thread cache and is submitted without the graphics mutex, unless a stage of the variant has flat
/// user data (BindStage writes the variant's shared flat state). A lean batch opened through Submit with the twin skips the mutex too. CanDrawNative uses the
/// cache as with the lean row. The work recorded is the plain path's. Report: graphics native.w2 (draws by path, mutex acquisitions, owned blocks by site).
[[nodiscard]] bool NativeLeanRtOn();
/// C8 rev. 3 §4 (/c8_bench): native draws by path (lean_append, lean_open_*, rt_free, rt_locked, plain), all threads and par workers (vkb:Pass*) apart; whether
/// the lean and the RT rows are on (cumulative)
[[nodiscard]] nlohmann::json NativePathReport();
/// C8 rev3 r3g8: port handles (TLG_C8_PORT_HANDLES=1, read once; default off). At publication a unit's resolver turns each description's engine references
/// into what the port owns: the variant (pipeline and modules, never destroyed), the decoded vertex input elements, and a port-owned copy of the words of every
/// referenced engine object (targets, depth, index, arguments, vertex buffers, shader resource views and the resource or buffer behind each view, samplers,
/// engine constant buffers): each distinct object copied once per resolver (memoized). The record path (DrawNativeEx, CanDrawNative, DecodeFromDesc, Submit,
/// BindStage, NativeRow) then reads only those copies: the Vulkan objects are found by the port's own tables (views and attachments by engine view id, buffers
/// by id / memory / size as the late buffers are, samplers by id), so a late record stays valid while the port objects live; a view or image the port no longer
/// has is the usual tolerated drop. No engine pointer generation is checked at record. Refused (the description keeps the current path): a variant with a flat
/// stage (its layout is built from the shader object at the bind), a draw CanDrawNativeLocked refuses at publication, an object whose copy window leaves the
/// heap. Report: NativePathReport().port. One resolver per unit (or per rendered frame): the copies are taken when Resolve runs.
[[nodiscard]] bool PortHandlesOn();
/// r3m3: drop every cross-frame resolved-draw entry (level load, resize); TLG_C8_PORT_REUSE=1 only
void PortReuseRetireAll();
class PortResolver {
public:
    PortResolver();
    ~PortResolver();
    PortResolver(const PortResolver&) = delete;
    PortResolver& operator=(const PortResolver&) = delete;
    /// Sets desc.port (false: not resolved, desc.port empty, `why` set; the draw then takes the current path). Takes the graphics mutex once. Its engine
    /// reads are the publication's (inside a NoGuestReadScope they are counted under Reads site "resolve", not the record path's).
    bool Resolve(DrawDesc& desc, NativeWhy* why = nullptr);
    [[nodiscard]] u32 Objects() const; ///< distinct engine objects copied so far
private:
    std::shared_ptr<PortUnit> unit_;
};
/// C8 rev3 r3g6: one unit's validation window on this thread (the graph opens it around a unit's preflight and record; nestable). Inside it each distinct
/// object reference is validated once: its id (+0x10, a guest read) is compared at its first use and remembered with the pointer generation it was taken
/// with; later uses of the same (object, id, generation) only compare the pointer generation (a host table, no guest read), so a deleted or replaced object
/// is still refused per draw. The shader checks (vs/ps + 0x120, vs + 0x420), the fetch gate (FetchObjectFor) and the variant key (VariantKeyFrom, keyed by
/// the description's object, id and generation words) are remembered the same way. Outside a window nothing changes. TLG_C8_UNIT_MEMO=0: off (A/B).
/// Report: NativePathReport().unit_memo (hits / misses by kind).
struct UnitValidation {
    UnitValidation();
    ~UnitValidation();
    UnitValidation(const UnitValidation&) = delete;
    UnitValidation& operator=(const UnitValidation&) = delete;
};
/// C8c verify: the candidate's canonical record (no side effect); false: refused
bool DescribeNative(const DrawDesc& desc, Core::C8::DrawRecord& out);
/// C8b: native draws whose Submit failed after DrawNative accepted them (DrawNative still returns true: the work may be half built). A diagnostic total
/// only: a per-draw decision uses DrawNativeEx (another thread's drop moves this counter too).
[[nodiscard]] u64 NativeSubmitFailed();
/// C8d (P-A8): why the last DrawNative on this thread had its Submit fail; None when it did not (or nothing was submitted). Image: an image or texture view the
/// backend does not know yet (submit_failed_by bind_image / bind_image_late), which the captured path also skips draw by draw (c_skip_image): a producer may count
/// it as a skipped draw rather than a pass failure. Other: any other drop.
enum class NativeDrop : u8 { None, Image, Other };
[[nodiscard]] NativeDrop LastNativeDrop();
/// C8d: the Submit exit behind LastNativeDrop (a graphics.native.submit_failed_by name; "none" when it did not fail). Static storage.
[[nodiscard]] const char* LastNativeDropName();
/// C8 rev. 3 (native plan/c8/c8t-rev3-interfaces.md §1): the explicit outcome of one native draw, decided on the calling thread at the point of the drop.
/// Replaces the producers' NativeSubmitFailed() before/after delta (a process-wide counter another worker can move). Outcomes:
///   Rejected  refused before anything was resolved, allocated or enqueued (`why` says why); the caller may take its legacy path for it
///   Accepted  passed the checks but not issued (never returned by DrawNativeEx: the C8 graph's preflight reports a staged, uncommitted draw with it)
///   Dropped   accepted, then dropped while it was resolved (Submit or a BindStage it called; ring slices may be pinned): the caller must not issue it again
///   Recorded  its job (or lean row) is in the stream on this thread's behalf; GPU completion is observed later through the C8 graph's ticket fence
enum class DrawOutcome : u8 { Rejected, Accepted, Dropped, Recorded };
/// C8 rev. 3: how a drop is treated (the C8 graph's blocking policy, the producers' counters)
///   Tolerated  an image or texture view the backend does not know yet (bind_image / bind_image_late; a compute dispatch's image skip): the captured path
///              skips the same draw, so dropping it matches the reference; typical right after a load. Never blocks a path.
///   Injected   the TLG_C8_INJECT_DROP test hook: fails its own pass only.
///   Failure    any other drop: a real disagreement with the captured path.
enum class DropClass : u8 { None, Tolerated, Injected, Failure };
struct DrawResult {
    DrawOutcome outcome{DrawOutcome::Rejected};
    NativeWhy why{NativeWhy::Count}; ///< Rejected: the refusal reason (Count otherwise)
    /// Recorded / Dropped: this draw's native key ((thread slot << 48) | per-thread serial; never 0). It is not the stream's Coord::JobKey: the stream gives
    /// its jobs coord_frame / coord_index after the hand-over (native_vkb_stream.cpp). 0: nothing was issued.
    u64 job_key{};
    NativeDrop drop{NativeDrop::None}; ///< Dropped: Image (the captured path skips the same draw) or Other
    u8 drop_code{};                    ///< Dropped: the Submit exit (DropName)
    bool injected{};                   ///< Dropped by the TLG_C8_INJECT_DROP test hook (nothing was resolved or enqueued)
    [[nodiscard]] bool Issued() const { ///< DrawNative's answer: true unless refused
        return outcome == DrawOutcome::Dropped || outcome == DrawOutcome::Recorded;
    }
    [[nodiscard]] DropClass Class() const {
        return outcome != DrawOutcome::Dropped ? DropClass::None
               : injected                      ? DropClass::Injected
               : drop == NativeDrop::Image     ? DropClass::Tolerated
                                               : DropClass::Failure;
    }
};
/// C8 rev. 3 producer counter scheme (native plan/c8/c8t-attribution.md): one tally per pass attempt, fed every DrawNativeEx / DispatchNativeEx result in
/// order. A mid-pass rejection is not a submit failure: it is `rejected_mid` (the pass is partial; nothing was dropped by the backend).
struct PassTally {
    u32 recorded{}, rejected_first{}, rejected_mid{}, dropped_tolerated{}, dropped_injected{}, dropped_failure{};
    enum class Verdict : u8 { Complete, Refused, Partial };
    template <class R>
    void Note(const R& r) {
        switch (r.outcome) {
        case DrawOutcome::Recorded: ++recorded; break;
        case DrawOutcome::Rejected: ++(Issued() == 0 ? rejected_first : rejected_mid); break;
        case DrawOutcome::Dropped: {
            const DropClass c = r.Class();
            ++(c == DropClass::Tolerated ? dropped_tolerated : c == DropClass::Injected ? dropped_injected : dropped_failure);
            break;
        }
        default: break;
        }
    }
    [[nodiscard]] u32 Issued() const { ///< results that reached the backend (recorded or dropped)
        return recorded + dropped_tolerated + dropped_injected + dropped_failure;
    }
    /// Complete: every result Recorded. Refused: the first result was Rejected and nothing reached the backend (the fallback may run for the whole pass).
    /// Partial: anything else (never a success; the legacy path must not replay what was issued).
    [[nodiscard]] Verdict Of() const {
        if (Issued() == recorded && rejected_first == 0 && rejected_mid == 0) {
            return Verdict::Complete;
        }
        return Issued() == 0 ? Verdict::Refused : Verdict::Partial;
    }
    /// The path should be switched off only for this (a tolerated or injected drop fails its own pass, nothing more)
    [[nodiscard]] bool RealFailure() const {
        return dropped_failure != 0;
    }
};
/// C8 rev. 3: the per-thread TLG_C8_INJECT_DROP / SetInjectDrop hook, one tick (draws and native dispatches share it); true: drop this one
[[nodiscard]] bool ConsumeInjectDrop();
/// C8 rev. 3: a fresh native key (DrawResult::job_key's scheme) for this thread
[[nodiscard]] u64 NextNativeKey();
[[nodiscard]] DrawResult DrawNativeEx(const DrawDesc& desc, const Site& site);
[[nodiscard]] DrawResult LastDrawResult(); ///< rev3: this thread's latest DrawNativeEx / DrawNative result (replaces the NativeSubmitFailed() delta)
DrawResult DrawNativeExImpl(const DrawDesc& desc, const Site& site);
/// A drop code's name (graphics.native.submit_failed_by); static storage
[[nodiscard]] const char* DropName(u8 code);
/// Test hook (C8 rev. 3 attribution): every `every`-th DrawNativeEx on THIS thread is dropped after its checks pass (0: off). Nothing is resolved or
/// enqueued for it; it counts as a Submit failure (submit_failed, submit_failed_by.injected, native.injected_drops). Env TLG_C8_INJECT_DROP=<name>[:<every>]
/// arms it on every thread whose name contains <name> (default every 1), so two workers can run where only one fails.
void SetInjectDrop(u32 every);
[[nodiscard]] u64 NativeInjectedDrops();
/// C8d stage 0 census: while `tag` (1 .. 15; 0 off) is set on this thread, every captured draw is counted under it with the variant it uses (graphics report
/// native.census.<tag>: draws by kind, lean, variants with a flat stage, with attributes, with attributes and no input layout, with no pixel shader, record-mode,
/// layout without a fetch shader, distinct variants). The G-buffer producer tags view 15.
void SetCensusTag(u32 tag);
/// C8b outcheck: a draw with this fixed state may write its depth stencil target (depth write or clear; stencil test with a write mask, or a stencil clear)
[[nodiscard]] bool WritesDepthStencil(const VkbVulkan::FixedState& fixed);
/// C8b L4: bindings of native draws that are still staged from guest memory at recording time (a remaining legacy dependency, reported)
[[nodiscard]] u64 NativeStageableBindings();
/// C8c verify: while set on this thread, every captured draw appends its canonical record (built before resolution) to `sink` (null: off)
void SetReferenceSink(Core::C8::PassRecord* sink);
/// note 109 census (debug): this thread is inside a shadow cascade pass (set by the Z pass hook)
void SetDepthPass(bool on);
/// R3b: the open batch of record-mode draws goes into the stream (the end of a pass)
void FlushBatch();
/// R7 step B: the generator says which batch / material it issues the next draw for (a pipeline cache by these objects skips the fixed state and the variant key)
void SetStepHint(u64 batch, u64 material);
void ClearStepHint();

/// R2: can a record-mode stage's resources all be found through the global set and the draw's row. False: `why` (when given) is the reason's
/// number in the report's record refusals. The game's Compile refuses a record-mode twin by it; the pipeline warm-up skips such twins by it.
[[nodiscard]] bool RecordEligibleStage(const VkbShader::Info& info, u32* why = nullptr);

[[nodiscard]] nlohmann::json Report();

} // namespace Core::Vkb::Graphics
