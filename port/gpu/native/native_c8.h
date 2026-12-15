// SPDX-License-Identifier: GPL-2.0-or-later
// C8 native render front end (native plan/c8-native-render-frontend.md, C8b-C8d; checker design in native plan/c8/c8cf-validation.md section 3): the mode
// selector, the coverage counters and the differential checker. Everything here is off unless TLG_C8_MODE is set.
//
//   TLG_C8_MODE=off|verify|pilot   read once at the first call (default off). verify: the reference path runs and draws as today, the candidate only builds
//                                  its record; both records go to the sink and are compared. pilot: the candidate executes; no comparison.
//   TLG_C8_PASSES=decal[,..]       the pass families the mode applies to (comma list: decal, spot, light_mask, gbuffer; "all" = every family). Unset = decal
//                                  (the C8b set; the C8c / C8d families are opt-in by name).
//
// Endpoint /c8 (registered at the first mode read when the mode is not off; ?selftest=1 runs the negative controls on a synthetic record). The same report
// is meant for the /zpassgen key "c8".
//
// Producers build a whole PassRecord per pass instance and Submit it from their side. A pass instance is matched across the two sides by PassIdentity only,
// never by an address. Records hold canonical values: program keys, a fixed-state hash with its raw words, resource handles with their generation, and
// constant bytes. Comparison stops at the first divergence and reports it.

#pragma once

#include <array>
#include <cstddef>
#include <vector>
#include <nlohmann/json_fwd.hpp>
#include "common/types.h"

namespace Core::C8 {

// ---------------------------------------------------------------------------------------------------------------------------------------------------------
// Mode selector.

/// Outcheck: verify, plus on sampled instances the native pass drawn after the original into the same targets and both outputs compared bit for bit
/// (TLG_C8_OUTCHECK_EVERY, TLG_C8_OUTCHECK_CONTROL, TLG_C8_OUTCHECK_MB; the copies and the compare: native_vkb_stream.h Outcheck).
enum class RunMode : u8 { Off = 0, Verify = 1, Pilot = 2, Outcheck = 3 };
/// C8c: Spot = the spot shadow atlas Z pass (views 1 / 2 on the P1 workers), LightMask = the shadowed spot-light mask (render thread). The C8c families are selected
/// by name only (TLG_C8_PASSES=spot / light_mask, or all): unset TLG_C8_PASSES keeps the C8b set (decal).
/// C8d: GBuffer = the main G-buffer list on the P1 workers (one instance per chunk: PassIdentity.pass_index = chunk; coverage kind = chunk | (colour targets
/// - 4) << 2), opt-in by name (TLG_C8_PASSES=gbuffer).
/// C8e: ZPass = the render thread's Z views of the depth loop (view 0 and the cascades 5 / 6 / 7; coverage kind = the view type), opt-in by name
/// (TLG_C8_PASSES=zpass).
/// C8f: TileCull = the tile light cull's three compute dispatches (S13, A10a; render thread; DispatchNative), opt-in by name (TLG_C8_PASSES=tile_cull).
/// C8g: Forward = the forward lists (DrawForwardPass: S16 / S18b / S20; render thread; coverage kind = the pass mode), opt-in by name (TLG_C8_PASSES=forward).
/// C8h: Instancing = the GPU instancing pass's compute dispatches (B4 GenerateInst; DispatchNative), opt-in by name (TLG_C8_PASSES=instancing), not in `all`.
/// C8j: Post = the port's fullscreen post draws (S20 temporal resolve, S24 SMAA; render thread; one instance per effect call; coverage kind = the effect),
/// opt-in by name (TLG_C8_PASSES=post), not in `all`.
/// C8k: DeferredDecal = S7's projected decals (DeferredDecals, render thread; one unit cube per decal into the G-buffer; The Nest only), opt-in by name
/// (TLG_C8_PASSES=deferred_decal), not in `all`.
/// C8l (W4): GBufferMode1 = S6's mode 1 list (DrawGBufferPrimitives kind 1, view + 0x6b8; render thread; needs TLG_GEN_MODE1=1; coverage kind 1), opt-in
/// by name (TLG_C8_PASSES=gbuffer_mode1), not in `all`.
/// C8 async: Skin = the skinning loop's dispatches on the async compute context (B3 GenerateSkin; DispatchNative on the async queue), opt-in by name
/// (TLG_C8_PASSES=skin), not in `all`. Wet = the wet simulation's dispatches (B5 GenerateWet), on the async queue (TLG_C8_PASSES=wet), not in `all`.
/// (Integration: Skin/Wet were 10/11 in their worktree; GBufferMode1 kept 10.)
/// C8p: Particles = the particle simulation's dispatch tail (0x01cf0490 from 0x01cf1e37, S13 item callback; render thread; DispatchNative), opt-in by name
/// (TLG_C8_PASSES=particles), not in `all`.
/// C8r: A4f = RenderFrame's render jobs (A4f, render thread; one instance per job call; coverage kind = the job's class index), with TLG_C8_A4F_PORT=1,
/// opt-in by name (TLG_C8_PASSES=a4f), not in `all`.
enum class Pass : u8 { Decal = 0, Spot = 1, LightMask = 2, GBuffer = 3, ZPass = 4, TileCull = 5, Forward = 6, Instancing = 7, Post = 8, DeferredDecal = 9, GBufferMode1 = 10, Skin = 11, Wet = 12, Particles = 13, A4f = 14, Count };

/// The launch mode (TLG_C8_MODE, read once). Any thread.
RunMode Mode();
const char* ModeName(RunMode mode);
/// True when the mode is not off and `pass` is selected by TLG_C8_PASSES.
bool PassOn(Pass pass);
/// PassOn and the mode is verify (outcheck included), or pilot.
bool VerifyOn(Pass pass);
bool PilotOn(Pass pass);
/// PassOn and the mode is outcheck
bool OutcheckOn(Pass pass);
/// The output proof's report (the "outcheck" block of Report; the backend provides it, so this file keeps no dependency on it). Null: none.
void SetOutcheckReport(nlohmann::json (*report)());
const char* PassName(Pass pass);

// ---------------------------------------------------------------------------------------------------------------------------------------------------------
// Counters (relaxed atomics, per pass family).

enum class Counter : u8 {
    ViewsAttempted,       // pass instances that reached the selector with the family on
    ViewsEligible,        // instances the candidate accepted (a record was built, or it executed)
    ViewsFallback,        // instances that went back to the original path; Fallback() counts them with a reason
    ViewsExecutedNative,  // pilot: instances the candidate executed
    ViewsVerified,        // verify: compared and equal
    ViewsMismatched,      // verify: compared and different
    ViewsUnresolved,      // verify: compared equal, but a record holds a value it could not canonicalize; not counted as verified
    DrawsNative,          // draws the candidate built (verify) or issued (pilot)
    DrawsReference,       // draws the reference path made for selected instances
    ControlsRun,          // negative controls run on real records
    ControlsCaught,       // of those, detected with the expected kind and field
    ControlsNotApplicable, // controls a real record had nothing to mutate for (for example no binding)
    Count
};
enum class LegacyKind : u8 {
    CtxWrite,          // the per-draw context words
    UpdateSubresource, // the per-draw constant buffer update
    FindVariant,       // the engine's variant search
    SetIndexBuffer,    // the engine's index buffer call
    InlineDrawHook,    // the inlined draw through the draw hook (context capture)
    Recapture,
    HandleLookup,      // the engine's render data lookup (FUN_01c59060), per view
    ForwardPrologue,   // the forward prologue (FUN_01c710f0, or its port)
    EngineLoop,        // the engine's own loop function ran the instance
    Count
};
/// Whose original-path call it is. NativeInstance: inside an instance the candidate executes (pilot): the bypass leak gate, 0 by requirement. Fallback: an
/// instance that went back to the original path (counted by reason as well). Reference: the verify reference run (the original path by design).
enum class LegacyScope : u8 { NativeInstance, Fallback, Reference, Count };
/// The original calls a native instance still makes on purpose (temporary adapters), counted apart from the leak gate.
/// C8c (spot): GroupPublish = ParPublishGroups per published group batch (render thread, pass order); AtlasClear 0x024860c0, ViewConstants 0x01c90e20,
/// DecompressDepth 0x0247c680: A4h's calls around the pass (once per pass); FrameRing also counts ParSend's worker ring arena per pass.
/// C8d ViewLookup: a texture view looked up on the render thread at the hand-over for a worker instance (the G-buffer's PS SRV 60, once per pass)
/// C8e (zpass): the engine leaf functions the render thread's Z pass state setup (Generate) still calls on a native instance: ResourceSet = FUN_01c92f30 (the
/// resource set bind; TLG_GEN_NATIVE_LEAF < 4 or a buffer of another shape), GroupBind = FUN_01ee4e50 (the instance group bind; TLG_GEN_NATIVE_LEAF < 5 or
/// another shape); per call. The native leaf versions count FrameRing (their ring block) instead.
enum class AdapterKind : u8 {
    FindVariant,
    DefaultLookup,
    FrameRing,
    UpdateSubresource,
    GroupPublish,
    AtlasClear,
    ViewConstants,
    DecompressDepth,
    ViewLookup,
    ResourceSet,
    GroupBind,
    CtxSetter, ///< C8f: an engine context setter replayed at a native compute pass's end (the tile cull's SetCsUavs / SetCsResources / SetCsShader / SetCsConstants)
    ForwardPrologue, ///< C8g: FUN_01c710f0, the forward pass constants and user tables (TLG_GEN_NATIVE_LEAF < 2), per pass
    SpecialToken,    ///< C8g: a forward batch's special entry's virtual + 0x48 (the vertex modifier handle) when the port's answer is not available, per primitive
    VariantCache,    ///< C8j: the engine's shader variant cache 0x01c8ffd0 (S18a, S20), per call
    ClearRtv,        ///< C8j: the engine's render target clear inside a post effect (SMAA), per call
    TextureLookup,   ///< C8 native leaves (TLG_C8_NATIVE_LEAVES=1): FUN_01c59060 still called by a native zpass / forward instance (no render data yet, or a pending update)
    ContextWait,     ///< C8 async: the context's wait virtual (+ 0x78) a compute loop calls after its dispatches (the skinning loop's), per call
    Pm4Packet,       ///< C8 async: the context's PM4 packet virtual (+ 0xb8) a compute loop calls (the wet loop's, at its start and end), per call
    Readback,        ///< C8 async: a readback of the wet loop (CopyResource into its staging resource, Map, memcpy, Unmap), per object
    SpecialTable,    ///< C8 special entries (TLG_C8_SPECIAL=1): the vertex modifier entry's resource table virtual (+ 0x58, class 0x26dbfc8) the native resource set leaf
                     ///< calls for a special-entry batch (FUN_01c92f30's own call), per primitive
    Count
};

void Count(Pass pass, Counter counter, u64 n = 1);
[[nodiscard]] u64 Get(Pass pass, Counter counter);
/// An original-path call reached inside a selected instance, by scope. Report key legacy_calls_on_native_instances: the NativeInstance total, which must stay 0.
/// A/B live switch (/test_delay c8=0|1, default 1): 0 sends every selected instance to the original path (fallback reason live_off) without changing the mode
void SetLive(bool on);
[[nodiscard]] bool Live();
void NoteLegacy(Pass pass, LegacyKind kind, u64 n = 1, LegacyScope scope = LegacyScope::NativeInstance);
[[nodiscard]] u64 GetLegacy(Pass pass, LegacyKind kind, LegacyScope scope = LegacyScope::NativeInstance);
/// A temporary adapter call made for a native or candidate instance (not a leak; listed as remaining work).
void NoteAdapter(Pass pass, AdapterKind kind, u64 n = 1);
[[nodiscard]] u64 GetAdapter(Pass pass, AdapterKind kind);
/// One instance fell back to the original path (counts ViewsFallback too). `reason` must have static storage duration: use one of Reason:: or a literal.
/// The table keeps 32 distinct reasons per family; more go to an overflow counter.
void Fallback(Pass pass, const char* reason);
[[nodiscard]] u64 GetFallback(Pass pass, const char* reason);
/// Coverage by view type (the family's own numbering, for decals the list kind 6 .. 11; 0 .. 15, larger values count as 15): one attempted instance with `draws`
/// work items (primitives scanned), and whether it was eligible (`native`: described in verify, executed in pilot) with `native_draws` draws.
void NoteCoverage(Pass pass, u32 kind, u64 draws, bool native, u64 native_draws);

namespace Reason {
inline constexpr char EmptyView[] = "empty_view";
inline constexpr char UnsupportedState[] = "unsupported_state";
inline constexpr char UnsupportedResource[] = "unsupported_resource";
inline constexpr char UnstableInput[] = "unstable_input";
inline constexpr char Transition[] = "transition";
inline constexpr char RecordOverflow[] = "record_overflow";
inline constexpr char BuildError[] = "build_error";
} // namespace Reason

// ---------------------------------------------------------------------------------------------------------------------------------------------------------
// Differential records.

inline constexpr u32 MaxStateWords = 32;
inline constexpr u32 MaxBindings = 64; // C8b: a decal pixel stage alone names 5 per-draw views plus the pass table (c8b-vkb-typed-entry.md section 10)
inline constexpr u32 ConstHeadBytes = 0x200;
/// C8d: the constant ranges a record keeps a hash of each (a canonical record's constants are [u32 size][size bytes] per UniformBuffer binding, in binding order)
inline constexpr u32 MaxConstRanges = 32;

/// FNV-1a 64. Both sides must hash with this so that the hashes compare.
[[nodiscard]] u64 Hash64(const void* data, size_t size, u64 seed = 0xcbf29ce484222325ull);

/// The identity of one pass instance: never an address. `epoch` changes at each stage load, `frame` is the tick of the frame data, `image` is 1 for a twin or
/// extra image, `view` the view (atlas slot or engine view id), `pass_index` the order of the instance among same-family instances of the tick.
struct PassIdentity {
    Pass pass = Pass::Decal;
    u8 image = 0;
    u32 epoch = 0;
    u64 frame = 0;
    u64 view = 0;
    u32 pass_index = 0;
    bool operator==(const PassIdentity&) const = default;
};

enum class BindKind : u8 { None, Texture, Sampler, UniformBuffer, StorageBuffer, VertexBuffer, IndexBuffer, ColorTarget, DepthTarget, Other };

struct Binding {
    u16 slot = 0;
    u8 kind = 0;        // BindKind
    u64 handle = 0;     // canonical handle: engine id, or Vulkan handle
    u64 generation = 0; // the handle's generation (Coord::Generation, ObjectPointerGen, texture version)
    u64 offset = 0;
    u64 size = 0;
};

/// C8f: Draw (vertices, instances, first) or Dispatch (vertices = x, instances = y, groups_z = z; DispatchIndirect: all 0, the argument address is a binding)
enum class ArgsKind : u8 { Draw = 0, Dispatch = 1, DispatchIndirect = 2 };
struct DrawArgs {
    u32 vertices = 0;
    u32 instances = 0;
    u32 first = 0;
    u32 groups_z = 0;               // dispatches only (0 for draws)
    ArgsKind kind = ArgsKind::Draw;
};

struct DrawRecord {
    // Identity (stable across the two sides).
    u32 epoch = 0;
    u64 frame = 0;
    u64 view = 0;
    u32 pass_index = 0;
    u32 ordinal = 0; // position in the pass
    // Content.
    u64 vs = 0, ps = 0;      // program keys
    u64 state_hash = 0;      // over every fixed-state word, not only the kept ones
    u32 state_total = 0;     // words hashed
    u8 state_count = 0;      // words kept in `state`
    std::array<u32, MaxStateWords> state{};
    u8 binding_count = 0;
    std::array<Binding, MaxBindings> bindings{};
    u64 const_hash = 0;      // over all constant bytes
    u32 const_size = 0;
    std::array<u8, ConstHeadBytes> const_head{}; // the first bytes, kept for the diff
    // C8d: the constants read as ranges ([u32 size][bytes] each, exactly covering them; range_count 0 when they do not parse so). With ranges, const_hash is the
    // hash of the range hashes (every byte still covered); a range is located on a hash difference, and verify can take one range's bytes from the other side
    u8 range_count = 0;
    std::array<u32, MaxConstRanges> range_at{};   // the range's offset in the constants (its size word)
    std::array<u64, MaxConstRanges> range_hash{}; // over its size word and bytes
    DrawArgs args;
    bool overflow = false;   // a binding was dropped: the draw cannot be verified

    /// Hashes `count` words and keeps the first MaxStateWords.
    void SetState(const u32* words, u32 count);
    /// Hashes `size` bytes and keeps the first ConstHeadBytes.
    void SetConstants(const void* data, u32 size);
    /// C8d verify: range `r` (its hash and its bytes in the head) taken from `from`, as one capture of an engine-owned range both sides name by the same object
    /// (the caller checks the identity). False: not done (no ranges, a different layout or size word) or nothing changed.
    bool AdoptRange(const DrawRecord& from, u32 r);
    /// C8d verify: the engine object's identity `id` mixed into range `r`'s hash (both sides do it for the same range: a different object is a difference even
    /// with equal bytes). False: no such range.
    bool MixRangeIdentity(u32 r, u64 id);
    /// False (and `overflow` set) past MaxBindings.
    bool AddBinding(const Binding& binding);
};

enum class Effect : u8 { Clear, Barrier, Upload, Copy, QueryBegin, QueryEnd, Readback, Label, Release, Other };
struct SideEffect {
    Effect kind = Effect::Other;
    u64 value = 0;
    bool operator==(const SideEffect&) const = default;
};

struct PassRecord {
    PassIdentity id;
    std::vector<DrawRecord> draws;
    std::vector<SideEffect> effects;
    bool unresolved = false; // a value could not be canonicalized: an equal comparison counts as unresolved, not verified

    /// Appends a draw stamped with the record's identity and the next ordinal.
    DrawRecord& AddDraw();
};

enum class MismatchKind : u8 { None, Identity, Field, Reorder, Missing, Extra, SideEffect, Unresolved };

/// The first divergence. `field` is a static string. `index` is the sub-index of the field (state word, binding, constant byte, effect); `ref`/`cand` its
/// values. For Reorder: `ref` is the reference ordinal and `cand` where that draw sits in the candidate. For a count difference `field` is "draw_count" and
/// `ref`/`cand` are the counts.
struct Mismatch {
    MismatchKind kind = MismatchKind::None;
    PassIdentity id;
    u32 ordinal = 0;
    const char* field = "";
    u32 index = 0;
    u64 ref = 0, cand = 0;
    u32 ref_draws = 0, cand_draws = 0;
    // C8c: where a field difference sits (located: set for binding.* and for constants.byte). binding.*: the reference's binding `index` (slot: stage << 8 |
    // slot for shader slots; kind: BindKind). constants.byte: the constant range holding byte `index` of the canonical constants (each UniformBuffer binding in
    // record order owns [4-byte size][size bytes]): its slot and size, and the byte's offset inside the range (range_offset ~0u: in the size word).
    bool located = false;
    u16 bind_slot = 0;
    u8 bind_kind = 0;
    u32 range_offset = 0, range_size = 0;
    bool range_only = false; // C8d: constants.hash located to a range (the first whose hash differs; `index` is the range's offset in the constants)
    explicit operator bool() const {
        return kind != MismatchKind::None;
    }
};

[[nodiscard]] Mismatch Compare(const PassRecord& ref, const PassRecord& cand);
/// Equal content (identity and ordinal ignored).
[[nodiscard]] bool SameContent(const DrawRecord& a, const DrawRecord& b);
const char* KindName(MismatchKind kind);
[[nodiscard]] nlohmann::json ToJson(const Mismatch& m);

// ---------------------------------------------------------------------------------------------------------------------------------------------------------
// Negative controls (on copies only).

enum class Control : u8 { DropDraw, StaleGeneration, SwapDraws, FlipConstByte, WrongBindingOffset, FlipEffect, Count };
const char* ControlName(Control control);

/// The copy with one mutation, ordinals renumbered by position. `applied` is false when the record has nothing to mutate for that control.
[[nodiscard]] PassRecord Perturb(PassRecord copy, Control control, bool* applied = nullptr);

struct ControlResult {
    bool applied = false;
    bool detected = false; // any mismatch
    bool caught = false;   // the expected kind and field
    Mismatch mismatch;
};
struct SelfTestResult {
    bool ok = false;             // baseline equal and every applied control caught (and, on a synthetic record, every control applied)
    bool baseline_equal = false; // Compare(record, record) found nothing
    u32 run = 0, caught = 0, not_applicable = 0;
    std::array<ControlResult, static_cast<size_t>(Control::Count)> controls{};
};
/// The five controls on `record`. With `count` the family's ControlsRun / ControlsCaught / ControlsNotApplicable advance.
SelfTestResult RunControls(const PassRecord& record, bool count);
/// A record of `draws` distinct draws with state words, bindings, constants and effects.
[[nodiscard]] PassRecord MakeSyntheticRecord(Pass pass, u32 draws = 6);
/// The controls on a synthetic record and, when given, on a copy of `real` (counted). True only if every control is caught. Results go to the report.
bool SelfTest(const PassRecord* real = nullptr);

// ---------------------------------------------------------------------------------------------------------------------------------------------------------
// Sink (verify mode). Thread safe: any thread (the render thread, the P1 workers) submits; the two sides of an instance pair by PassIdentity only, whichever
// threads they come from. A pair is compared on the thread that completes it. At most MaxOutstanding instances wait for their other side; one more evicts the
// oldest (counted). On the first verified-equal pair and every 256th after it, the controls run on a copy of the reference record.

enum class Side : u8 { Reference = 0, Candidate = 1 };
inline constexpr u32 MaxOutstanding = 16; // C8c: 8 -> 16 (two spot workers and the render thread's families at once)

/// No effect unless the mode is verify (or outcheck).
void Submit(Side side, PassRecord&& record);
/// The instance will not get its other side (for example the candidate fell back): drop what waits for it.
void Abandon(const PassIdentity& id);

// ---------------------------------------------------------------------------------------------------------------------------------------------------------
// Report.

/// Mode, passes, counters, fallbacks, legacy calls, the sink, the last 4 first mismatches and the self-test results.
[[nodiscard]] nlohmann::json Report();
/// Registers /c8 on the debug server (once). Not in the standalone build.
void RegisterEndpoint();
/// The standalone checks of this file (Compare, controls, sink, fallback table). They add to the counters: for the standalone build, not for a game run.
bool RunSelfTests();

} // namespace Core::C8
