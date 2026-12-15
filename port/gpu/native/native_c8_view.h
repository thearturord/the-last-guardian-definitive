// SPDX-License-Identifier: GPL-2.0-or-later
// C8 revision 3, milestone S1 (native plan/c8-native-render-frontend.md §1-§2; interfaces native plan/c8/c8t-rev3-interfaces.md, owner P; publication trace
// native plan/c8/c8t-spot-publication.md): one spotlight atlas view (slot 0 first) as an immutable published input and a pure pass plan.
//
//   PublishSpot     at the proven publication point (the spot Z-pass hand-over on the render thread, inside A4h, after the slot's clear, the view constants
//                   and the group publish): reads the engine once, translates its layout into named fields, copies every mutable CPU byte the view needs
//                   (per-object, material, resource-set, group and inherited constant buffers) and names every GPU-resident input by id + pointer
//                   generation + producing dependency. The material constant ring is never read for bytes here: the bytes come from the version store,
//                   filled at the producer event (the light-buffer fill) and selected by the frame's material epoch (stamped at the end of SceneDraw).
//   BuildSpotPlan   a pure function of the input: the ordered unit (atlas load, every caster draw as Graphics::DrawDesc, depth store) plus the declared
//                   accesses of the whole unit. No guest reads, no context, no engine calls, no reference data.
//   NoGuestReadScope / NoteGuestRead   the read-site instrumentation the integrator wraps around the builder and the recorder (must count 0).
//   SelfTest        private fixtures: ring advance after publication, stale generation, slot reuse, load cancellation, guard sensitivity.
//
// Default off: TLG_C8_SPOT_VIEW=1 selects it (On()); the integrator wires the hooks (NoteMaterialConstants in LightWrites, NoteSceneDrawEnd at
// XtickPublished, CancelLoad at stage load / reload / teardown) and the endpoint /c8_view_selftest.

#pragma once

#include <array>
#include <memory>
#include <span>
#include <utility>
#include <vector>
#include <nlohmann/json_fwd.hpp>
#include "common/types.h"
#include "native/native_vkb_graphics.h"

namespace Core::C8::View {
namespace G = Core::Vkb::Graphics;

/// TLG_C8_SPOT_VIEW=1 (read once; default off)
[[nodiscard]] bool On();

// ------------------------------------------------------------------------------------------------------------------- read-site instrumentation (deliverable 4)
/// Per thread: while depth > 0 every NoteGuestRead counts. `reads` only grows (a scope compares against its start).
struct GuestReadState {
    u32 depth{0};
    u32 global{0};        ///< scopes on this thread that also feed the process-wide violation counter
    u64 reads{0};
    u64 first_address{0}; ///< the first read seen while forbidden (diagnostics)
    const char* first_site{nullptr};
};
inline thread_local GuestReadState t_guest_reads{};
/// Process-wide: reads seen inside a counting scope (the integrator's /c8 counter "producer_guest_reads", must stay 0)
void NoteGuestReadViolation(u64 address, const char* site);
/// Is this thread inside a NoGuestReadScope? (cheap; the integrator may test it in hot readers)
[[nodiscard]] inline bool GuestReadsForbidden() {
    return t_guest_reads.depth != 0;
}
/// To be called by every guest reader the integrator instruments (the producer's R<T>, C8Ref, the material reread, Graphics' object reads on the native
/// path): a no-op outside a scope; inside one it counts the read.
inline void NoteGuestRead(u64 address, const char* site = nullptr) {
    GuestReadState& s = t_guest_reads;
    if (s.depth != 0) [[unlikely]] {
        if (s.reads++ == 0 || s.first_site == nullptr) {
            s.first_address = address, s.first_site = site;
        }
        if (s.global != 0) {
            NoteGuestReadViolation(address, site);
        }
    }
}
/// RAII: guest reads are forbidden on this thread for the scope's life. `count_global` false: a self-test scope (its reads do not reach the process counter).
class NoGuestReadScope {
public:
    explicit NoGuestReadScope(bool count_global = true) : start_(t_guest_reads.reads), global_(count_global) {
        ++t_guest_reads.depth;
        t_guest_reads.global += global_ ? 1u : 0u;
    }
    ~NoGuestReadScope() {
        --t_guest_reads.depth;
        t_guest_reads.global -= global_ ? 1u : 0u;
    }
    NoGuestReadScope(const NoGuestReadScope&) = delete;
    NoGuestReadScope& operator=(const NoGuestReadScope&) = delete;
    /// Guest reads counted on this thread since the scope opened (nested scopes included)
    [[nodiscard]] u64 Reads() const {
        return t_guest_reads.reads - start_;
    }

private:
    u64 start_;
    bool global_;
};
[[nodiscard]] u64 GuestReadViolations();

// ------------------------------------------------------------------------------------------------------------------------------- identity and versions
/// load_epoch: CancelLoad count (stage load / reload / teardown); frame: the integrator's render frame tick; seq: per-slot publication sequence (monotonic);
/// material_epoch: the material epoch the frame data was stamped with at the end of its SceneDraw (selects material constant versions)
struct Version {
    u64 load_epoch{}, frame{}, seq{}, material_epoch{};
    bool operator==(const Version&) const = default;
};
struct Rect {
    u32 x{}, y{}, w{}, h{};
    bool operator==(const Rect&) const = default;
};
/// Who produces a GPU-resident input the view reads (the dependency the graph must see complete before the unit executes)
enum class Producer : u8 {
    Load,            ///< created / uploaded at load or stream-in (E0): meshes, index buffers, textures, samplers, shader and state objects
    FrameGpu,        ///< written by earlier GPU work of this frame in stream order (vertex data views that may be skinning output: CS_Skinning)
    InstanceCompute, ///< InstanceBufferCompute_Run 0x01ee5130 of this frame (indirect arguments, instance views), before LabelInstancesWait
    AtlasExternal,   ///< the atlas slot image: A4h's clear before the unit, its decompress after
    Owned,           ///< bytes copied at publication (no engine dependency)
};
struct GpuRef {
    G::ObjectRef ref{};
    Producer producer{Producer::Load};
};

/// Copied constant bytes (all of them owned by the input; the builder binds them as ConstRange::Owned)
enum class ConstSource : u8 {
    Inherited,      ///< a constant buffer the A4h context bound before the pass (view constants rd+0x2910 among them), bytes at its V# at publication
    PassObject,     ///< the batch's per-object constants ([batch+0x68]+0x130), written by SceneDraw's batch helper 0x01e03e40, per frame data slot
    Material,       ///< CB 2: the material light buffer's group 1 (version store, selected by material epoch)
    MaterialSecond, ///< CB 3: group 2 (secondary material)
    ResourceSet,    ///< CB 12: rd+0x2910+0xe80 block with the primitive's matrices (one block per resource-set update in plan order)
    Group,          ///< the instance group's CB (stage 1 slot 8, ctx+0x340): bytes at the group buffer's V# after ParPublishGroups
};
struct BufferBytes {
    ConstSource source{};
    u64 engine_object{}; ///< the engine buffer object the bytes stand for (identity for flat tables and diagnostics; never dereferenced after publication)
    u64 id{};            ///< its +0x10 id at publication
    u32 ring_index{~0u}; ///< material: the ring entry the version was written to
    u64 version{};       ///< material: the store's fill sequence; others 0
    std::vector<u8> bytes;
    u64 owner{};         ///< material: the light buffer object (the store's key; identity only)
    u64 epoch{};         ///< material: the epoch of the selected version
    u64 store_seq_at_publication{}; ///< material (r3p16): the store's fill sequence when the publication began (a newer version above it was filled later)
    /// (r3p11) the same bytes as one immutable shared block (Graphics::MakeConstBlock at publication: its hash taken once there); the plan's draws bind it as
    /// ConstRange::Kind::Shared (no per-draw copy). Null: TLG_C8_VIEW_SHARED=0, or a private copy whose bytes were changed (DropShared): the draws copy
    /// `bytes` as Owned ranges.
    std::shared_ptr<const G::ConstBlock> shared;
};
inline constexpr u32 NoBlock = ~0u;
/// One slot binding of a caster: kind 1 view, 2 sampler, 3 constant buffer (block: index into SpotViewInput::constants, NoBlock: empty slot)
struct Binding {
    u8 stage{}, kind{}, slot{};
    G::ObjectRef object{}; ///< kinds 1/2: the engine object; kind 3: the engine CB object the bytes stand for
    u32 block{NoBlock};
    Producer producer{Producer::Load};
};
/// An interned fixed state (made at publication by Core::NativeDraw::FixedStateFrom; port memory, immutable)
struct FixedEntry {
    const VkbVulkan::FixedState* fixed{};
    std::array<u64, 24> key{};
    u64 raster{}, ps{};
};
/// One caster draw, fully resolved, in the order the view requires
struct SpotCaster {
    u32 step{}, batch{};
    u32 kind{0}; ///< 0 indexed, 2 indirect (instance group)
    u32 count{}, first{}, instances{1};
    s32 base_vertex{0};
    s32 triangles{0};
    G::IndexBinding index{};
    GpuRef args{}; ///< kind 2: the group's argument buffer (group object + 0x110), InstanceCompute
    u32 args_offset{};
    G::ObjectRef vs{}, ps{};
    u32 fixed{}; ///< index into SpotViewInput::fixed
    std::vector<Binding> bindings; ///< sorted by (stage, kind, slot)
    u64 material_id{}; ///< the light buffer object's ring buffer id (diagnostics)
    bool alpha_test{false}; ///< the pixel shader samples (a cutout caster: any PS SRV slot named by its masks)
    /// (r3p14) the binding class: the index of the first caster of this input with an equal `bindings` list (its own index when it is the first; ~0: none
    /// known, e.g. a private copy whose bindings were changed). The plan makes one shared slot set per class (TLG_C8_VIEW_SLOTSET).
    u32 twin{~0u};
};
/// Shared atlas operations outside the unit, with exact order (negative: before the first draw, positive: after the last)
enum class ExternalKind : u8 { AtlasClear, DepthDecompress, LightingRead, AoRead }; ///< AoRead (r3p14): S15's shadowed AO (async), after the unit
struct ExternalOp {
    ExternalKind kind{};
    G::ObjectRef resource{};
    Rect rect{};
    s32 order{};
    u64 site{}; ///< the engine call (Ghidra address) that performs it today
};
/// Engine-visible effects the legacy path leaves (contract c8c §5.1 E1-E3), applied once by the integrator at a counted boundary outside the producer
struct SideEffects {
    s64 triangles{0};
    u32 draws{0};
    u32 stamp{0};                                    ///< ctx+0x47ac at publication (E2 last-use stamp value)
    std::vector<u64> stamp_objects;                  ///< E2: distinct VS, PS, blend, raster, depth-stencil objects in draw order
    std::vector<std::pair<u64, u64>> variant_stores; ///< E3: (record+0x28 data object, variant) per step that reaches its shaders
};
/// Fields copied at publication whose writer is not yet traced to a proven event (c8t-spot-publication.md §4); a nonzero mask is reported, never hidden
enum Unproven : u32 {
    UnprovenMaterialMatrices = 1u << 0, ///< material+0x178 (the resource set's descriptor pairs): set only when they changed since first seen in this load
    UnprovenGroupStaging = 1u << 1,     ///< no longer set: the group CB version is defined by the engine's group bind (KB note 2487), which is where it is copied
    UnprovenTextureViews = 1u << 2,     ///< no longer set: the views are versioned with the material constants at the fill (the producer event)
    UnprovenPerObjectOverlap = 1u << 3, ///< SceneDraw(N+1) began before publication ended (scene slot group margin 1, see the trace §2 row PassObject)
};
/// The published view: immutable after PublishSpot (shared_ptr<const>); retired when the last holder (the graph ticket) drops it
struct SpotViewInput {
    Version version{};
    u32 view{}, slot{};
    G::ObjectRef dsv{};      ///< the slot's depth view (rd+0x4168[slot], ctx+0x44d0)
    G::ObjectRef target7{};  ///< ctx+0x130e0
    u32 rtv_count{0};
    std::array<G::ObjectRef, 7> rtv{};
    Rect atlas_rect{};       ///< the viewport rectangle the draws cover inside the slot image
    std::array<u32, 6> viewport{}; ///< raw float bits x, y, w, h, near, far
    float clear_depth{1.0f};
    std::vector<FixedEntry> fixed;
    std::vector<BufferBytes> constants;
    std::vector<SpotCaster> casters;
    std::vector<ExternalOp> external;
    SideEffects effects{};
    u32 unproven{0};
    u64 bytes_hash{0}; ///< Hash of the published content (InputHash) taken at publication; 0 when PublishPoint::fingerprint was false
    u64 scene_draws_begun_at_stamp{0}; ///< (r3p16) SceneDraw begins counted when this frame's SceneDraw ended (its material epoch stamp)
    u64 view_cb_object{0}; ///< (r3p8) the per-view constants buffer object at publication (rd+0x2910+0x2b0; identity only: the outcheck's matrix control)
};
[[nodiscard]] u64 InputHash(const SpotViewInput& in);
/// (r3p11) A private copy's blocks back to owned bytes (before its `bytes` are changed: a test mutation, a control)
void DropShared(SpotViewInput& in);

// ------------------------------------------------------------------------------------------------------------------------------ publication (deliverable 2)
/// The scan of the pass (the integrator's adapter from the generator's Plan, made at publication on the render thread). Field meanings as BatchLevel / Step.
struct ScanBatch {
    u64 batch{}, special{};
    bool only_580{false}, group{false}, visibility{false}, bvar54{false};
    u64 value_580{}, view_58{}, pass_object_288{};
    u32 table_count{0};
    std::array<std::pair<u32, u64>, 16> table{};
    u64 group_object{}, indirect_buffer{};
    u64 g70{}, g78{}, g340{};
    u32 g170{}, g174{};
    u32 table_dwords{0};
    std::array<u64, 64> gtable{};
    u32 first_step{0}, step_count{0};
};
struct ScanStep {
    u32 index{};
    u64 record{}, material{}, variant{};
    u32 flag{};
    bool culled{false}; ///< the visibility cache's answer, read once at publication (H7)
};
struct PublishPoint {
    u64 ctx{};  ///< the live render-thread device context at the Z-pass hand-over (A4h state)
    u64 rd{};   ///< the render device
    u64 fd{};   ///< the frame data being rendered (App+0x58[side]); must be in state 2
    u64 object_list{}; ///< R(R(Global(GlobalContext))+0x38): the default / fallback texture holder
    u32 view{}, slot{};
    u64 frame{};
    u32 view_type{};
    std::span<const ScanBatch> batches;
    std::span<const ScanStep> steps;
    bool fingerprint{true}; ///< (r3p9) take SpotViewInput::bytes_hash (InputHash over every copied byte); false: 0 (no later check reads it)
};
enum class PublishWhy : u8 {
    Ok, Off, NoFrameEpoch, FrameState, LoadCancelled, SpecialStage, Unlearned, ResourceSet, Group, MaterialMissing, MaterialEvicted, MaterialIdentity,
    ConstSize, FixedNull, Fault, Count
};
[[nodiscard]] const char* PublishWhyName(PublishWhy why);
/// Null with `why` set: nothing was published (the view takes the existing path, counted). Never publishes a partial unit.
[[nodiscard]] std::shared_ptr<const SpotViewInput> PublishSpot(const PublishPoint& at, PublishWhy* why = nullptr);

// Producer-side hooks (wired by the integrator; cheap no-ops when Off())
/// LightWrites, right after the game's fill 0x01eeb610 (any thread): `group` 0 (+0xc0 ring) or 1 (+0x2d0 ring), the ring entry written (light object
/// + 0x440 after the fill), the entry's buffer object and the `size` bytes now in its memory (buffer + 0x30).
void NoteMaterialConstants(u64 light_object, u32 group, u32 ring_index, u64 buffer_object, const void* bytes, u32 size);
/// SceneDrawTask, right after it sets the frame data's state 1 (before FrameData_Reset): a new SceneDraw has begun
void NoteSceneDrawBegin(u64 fd);
/// XtickPublished(fd) at the end of SceneDraw: stamps `fd` with the current material epoch and opens the next one
void NoteSceneDrawEnd(u64 fd);
/// Verify classification: is `range_hash` (Core::C8 canonical range hash: Hash64 over [u32 size][bytes]) the bytes of a version of (light, group) filled
/// in a later epoch than `epoch` (the published one)? True: the reference bound a newer material version (the legacy N+1 race), not a wrong candidate.
[[nodiscard]] bool NewerMaterialMatches(u64 light, u32 group, u64 epoch, u64 range_hash);
/// (r3p16, the publication boundary audit; owner directive 15 Dec 2026) The class of a reference binding a newer material version than the frame's:
///   AfterPublication (a): the newer version was filled after this unit's publication: the legacy reference saw it only because it reads the live ring later.
///   NextSceneDraw (a): filled before the publication but inside a later SceneDraw: the next frame's update.
///   Boundary (b): filled before the publication, between the frame's SceneDraw end and the next SceneDraw begin: possibly the frame's own update our stamp
///                 left out (a boundary to fix, never by a live-ring read).
///   Unclear (c): no stored newer version matches the reference's bytes.
enum class N1Class : u8 { None, AfterPublication, NextSceneDraw, Boundary, Unclear, Count };
struct N1Info {
    N1Class cls{N1Class::None};
    u64 version_seq{}, version_epoch{}, fill_ns{}, fill_thread{}, begun_at_fill{}, ends_at_fill{};
    bool scene_thread{false};
};
struct BufferBytes;
struct SpotViewInput;
[[nodiscard]] N1Info ClassifyNewerMaterial(const SpotViewInput& in, const BufferBytes& blk, u32 group, u64 range_hash);
[[nodiscard]] const char* N1ClassName(N1Class c);
/// (r3p16) fills by position (inside / between SceneDraws, thread, before / after the stamped frame's kick) and the fills-per-epoch histogram per block
[[nodiscard]] nlohmann::json MaterialBoundaryReport();
/// (r3p16) The seal check: every shared block re-hashed (Graphics::ConstBlockHash) against the hash taken when it was sealed, and its bytes against the
/// published copy. Returns the blocks that differ (must be 0); `checked` gets the blocks looked at.
[[nodiscard]] u32 SealCheck(const SpotViewInput& in, u32& checked);
/// (P, r3p8) Bytes of another stored version of (light, group) than the frame of `epoch` selects: `newer` the newest filled after it (the legacy N+1
/// binding: the outcheck's material control), else any stored version with different bytes (the verify negatives). False: none.
[[nodiscard]] bool OtherMaterialBytes(u64 light, u32 group, u64 epoch, bool newer, std::vector<u8>& out);
/// Stage load / reload / teardown: every published input and stored version of the old load becomes stale
void CancelLoad();
[[nodiscard]] u64 LoadEpoch();
/// The material epoch now (the delayed-worker test measures how far the producer advanced while a unit was held)
[[nodiscard]] u64 MaterialEpochNow();

// ----------------------------------------------------------------------------------------------------------------------------- the plan (deliverable 3)
enum class LoadOp : u8 { ClearExternal, Clear, Load };
enum class StoreOp : u8 { Store, StoreThenDecompressExternal };
enum AccessStage : u32 {
    StageVertex = 1u << 0, StagePixel = 1u << 1, StageIndex = 1u << 2, StageIndirect = 1u << 3, StageDepth = 1u << 4, StageExternal = 1u << 5,
    StageOwned = 1u << 6,
};
/// One declared use. Owned constant blocks carry resource_id = OwnedResourceId(slot, version.seq, block) (no engine object).
struct Access {
    u64 resource_id{};
    u32 generation{};
    u64 object{}; ///< identity only (never dereferenced by the plan)
    u64 offset{0}, size{~0ull};
    Rect rect{};  ///< depth target / external ops: the covered rectangle (w = 0: whole)
    bool write{false};
    u32 stage{};
    Producer producer{Producer::Load};
    s32 order{0}; ///< external ops: their order relative to the unit
};
[[nodiscard]] constexpr u64 OwnedResourceId(u32 slot, u64 seq, u32 block) {
    return (1ull << 63) | (u64{slot & 0x7fu} << 56) | ((seq & 0xfffffffffull) << 20) | (block & 0xfffffu);
}
struct PlannedDraw {
    G::DrawDesc desc;
    u32 caster{};
};
struct ViewPlan {
    Version version{};
    u32 view{}, slot{};
    LoadOp atlas_load{LoadOp::ClearExternal};
    float clear_depth{1.0f};
    Rect atlas_rect{};
    G::ObjectRef dsv{};
    std::vector<PlannedDraw> draws;
    std::vector<Access> accesses; ///< every read and write of the whole unit, declared before recording
    StoreOp depth_store{StoreOp::StoreThenDecompressExternal};
    std::vector<ExternalOp> external;
    SideEffects effects{};
    u32 unproven{0};
};
struct BuildResult {
    bool ok{false};
    const char* reason{nullptr};
    u32 draws{0};
};
/// Pure: reads only `in`. Overwrites `out` (vector capacities kept).
BuildResult BuildSpotPlan(const SpotViewInput& in, ViewPlan& out);
/// Ordered content hash of a plan (draw fields, slots, owned bytes, accesses): two builds from one input must agree
[[nodiscard]] u64 PlanHash(const ViewPlan& plan);
/// References whose pointer generation moved since publication (`current` gives today's generation for an object; Core::Vkb::ObjectPointerGen in the
/// integration). Pure given `current`. Nonzero: the plan must not record (stale generation).
[[nodiscard]] u32 StaleRefs(const ViewPlan& plan, u32 (*current)(u64 object));
/// Do two declared accesses conflict (same resource and generation, overlapping range / rectangle, at least one write)?
[[nodiscard]] bool Conflicts(const Access& a, const Access& b);

// ------------------------------------------------------------------------------------------------------------- admission (slot reuse, load cancellation)
enum class AdmitWhy : u8 { Ok, StaleLoad, SlotReused, Count };
/// Before recording a published view: rejects an input from a cancelled load, or one whose slot a newer publication has already committed (recording it
/// now would overwrite newer slot contents)
[[nodiscard]] AdmitWhy Admit(const SpotViewInput& in);
/// The integrator: the unit of `in` was committed (recorded and enqueued in order); later publications of the slot with a lower seq are then refused
void NoteCommitted(const SpotViewInput& in);

[[nodiscard]] nlohmann::json Report();
/// Private fixtures (no guest memory, no engine): ring_advance, stale_generation, slot_reuse, load_cancel, guard, negative builder cases
[[nodiscard]] nlohmann::json SelfTest();

} // namespace Core::C8::View
