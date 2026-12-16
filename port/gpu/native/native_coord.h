// SPDX-License-Identifier: GPL-2.0-or-later
// COORD-1212-bazzite (native plan/render-coordination-plan-bazzite.md, 2026-12-14): the coordination path after C3/C3b.
//   C4  ordered submission of the ready part of a batch (split_submit)
//   C5a resource footprints, dependency graph and a scheduler on one queue (sched)
//   C5b a compute queue route with cross-queue waits and retirement (compute_route)
// Every switch is off by default and live: /coord?split_submit=1&split_min=64&sched=0|1|2&compute_route=1 (?off restores the defaults below).
// Defaults: TLG_COORD_SPLIT_SUBMIT, TLG_COORD_SPLIT_MIN, TLG_COORD_SCHED, TLG_COORD_COMPUTE_ROUTE (the compute queue itself: TLG_COORD_COMPUTE_QUEUE=1 at start).
#pragma once

#include <atomic>
#include <span>
#include <vector>
#include <nlohmann/json_fwd.hpp>
#include "common/types.h"

namespace Core::Vkb::Coord {

// ------------------------------------------------------------------------------------------------ switches
/// Registers /coord (the stream's Init)
void Init();
/// The whole /coord report (configuration, C4, C5a, C5b)
[[nodiscard]] nlohmann::json Report();
/// Sections other parts add to /coord (name, report; the stream's publication counters, the frame graph); set once at their Init
void AddReport(const char* name, nlohmann::json (*report)());
/// C4: a released pre-recorded segment whose lane is still recording it goes to the GPU in parts: what is recorded so far (at least SplitMin draws) is
/// submitted without the timeline signal, the rest follows; only the last part signals the segment's value
[[nodiscard]] bool SplitSubmit();
[[nodiscard]] u32 SplitMin();
/// C5a: 0 off, 1 shadow (footprints, graph and proposed order only: nothing changes on the GPU), 2 issue (a proven-independent ready unit goes to the GPU ahead
/// of an unready predecessor, through the C4 owner; its timeline signal stays in value order)
[[nodiscard]] u32 Sched();
/// C6 (D5): engine producers publish their uses at resolve time (dispatches today); off by default (/coord?declare=1, TLG_COORD_DECLARE)
[[nodiscard]] bool DeclareOn();
/// C6d: whether this value's recorded footprint is audited against its declaration (`TLG_COORD_AUDIT` / `/coord?audit=N`: every Nth value, 0 none)
[[nodiscard]] bool AuditWanted(u64 value);
/// C6d: the submitting thread's footprint work for one value (seal, census, audit) and the audit's part of it
void NoteFootprintSubmit(u64 ns, u64 audit_ns);
/// C6d: one declaration audit (the submitter's, after the queue submit)
void NoteAudit(u64 ns);
/// C6b (D18): /coord?cpu_boundary=1 (TLG_COORD_CPU_BOUNDARY, default off): a CPU consumer (readback, AA hand-over: its recording reads the exact value) is
/// an ordering boundary as before. Off: it is ordered by its declared uses only. That is safe because issued-ahead work is signalled in value order (a
/// CPU waiting on the value never sees it before the work in front of it), and the exact-value recording is kept by keeping it off the prerecord lanes.
[[nodiscard]] bool CpuConsumerBoundary();
/// C6b (D23, TLG_COORD_UNIFIED / /coord?unified=, off): one set of recording workers. Each worker (Graph::PoolSize of them with the graph on) owns a lane of held
/// segments and also takes the graph's stream tasks; its lane comes first, also while a stream task waits on its producer. Off: three held lanes and a separate pool.
[[nodiscard]] bool UnifiedWorkers();
/// C5b: pre-recorded segments of the game's compute queues go to our compute queue (when there is one); 0: the single-queue path
[[nodiscard]] bool ComputeRoute();
/// C5b bisection: the work kinds that may be routed (bits: 1 dispatch, 2 buffer copy, 4 fill, 8 GDS copy; default 15) and the one game queue routed (0: all)
[[nodiscard]] u32 RouteKinds();
[[nodiscard]] u32 RouteQueue();
/// C5b: join before every graphics submission (no graphics work beside routed work; the conservative mode)
[[nodiscard]] bool RouteStrict();
/// Any C4/C5 path needs the one submission owner (C3b's) for the frame stream's lane and worker submissions
[[nodiscard]] bool NeedsOwner();
/// The effective configuration (for logs and reports): the switches, and what actually ran (fallbacks)
[[nodiscard]] nlohmann::json Config();

// ------------------------------------------------------------------------------------------------ C4: identity and life of a batch
/// A job's stable identity: the frame (flips so far) it was made in, its game queue, its batch (the segment, or the submission it joined) and its place in it
struct JobKey {
    u32 frame{};
    u8 queue{0xff};
    u64 batch{};
    u32 index{};
};
/// The separate steps of a batch's life (each a time in steady ns, 0: not yet)
enum class Step : u8 { Published, Recorded, Authorized, Submitted, Completed, Count };
/// Why the owner held a ready part back (C4 diagnostics)
enum class HoldWhy : u8 { NotReleased, BelowMin, QueryOpen, SwitchOff, Count };
void NoteSplitProposed();
void NoteSplitHeld(HoldWhy why);
void NoteChunk(u64 value, u32 index, u32 weight, bool last);
void NoteBatchStep(u64 batch, Step step);
[[nodiscard]] u32 CurrentFrame();

// ------------------------------------------------------------------------------------------------ C5a: resources, footprints, dependencies, scheduling
/// What a unit's GPU work does to one resource: a byte range of a buffer, or a subresource range of an image (mip << 16 | layer, both ends inclusive-exclusive;
/// [0, ~0) is all of it), by allocation identity (the Vulkan handle and its generation: a handle reused after a destroy is another resource)
enum Agent : u8 { AgentGraphics = 1, AgentCompute = 2, AgentTransfer = 4, AgentHost = 8 };
struct Range {
    u64 handle{};
    u32 generation{};
    bool image{};
    bool write{};
    u8 agents{};
    u64 begin{}, end{};
};
/// Why a footprint cannot be trusted as complete (any bit: the unit is an ordering boundary)
enum Unknown : u32 {
    UnknownNone = 0,
    UnknownUndeclared = 1,   ///< a job that records GPU work declared no use
    UnknownQuery = 2,        ///< an occlusion query (its result block is written by our completion thread)
    UnknownLabel = 4,        ///< a game label signal / wait (a cross-queue edge the game owns)
    UnknownCpuConsumer = 8,  ///< a readback or other job whose recording reads the exact value (no_prerecord: a CPU consumer waits on it)
    UnknownPresent = 16,     ///< presentation / the flip's images
    UnknownIncomplete = 32,  ///< recording has not finished (its later jobs are not known yet)
    UnknownPendingWrite = 64,///< the game may still write its inputs (not authorized)
    UnknownCancelled = 128,  ///< the unit was dropped (switch change, teardown): never issue ahead of it
};
struct Footprint {
    std::vector<Range> ranges; ///< merged: one entry per (resource, read/write) where ranges touch
    u32 unknown{UnknownNone};
    u32 uses{};                ///< uses noted (before merging)
    bool declared{};           ///< published by its producer before recording (not observed while recording)
    void Add(u64 handle, u64 begin, u64 end, bool write, u8 agent, bool image = false);
    void Merge(const Footprint& other);
    void Clear();
    /// Sorted by resource and start, overlapping entries of one kind merged: done once the footprint is complete (DependsOn / BarrierFor need it)
    void Seal();
    bool sealed{};
    [[nodiscard]] bool Known() const {
        return unknown == UnknownNone;
    }
};
/// The resource generation table: a destroyed handle's next use is a new resource (our objects' deferred destroy calls Retire)
[[nodiscard]] u32 Generation(u64 handle);
void Retire(u64 handle);
/// Image registry (aspect bits as VkImageAspectFlags, from the image's move to the general layout): ownership transfers and subresource ranges need it
void NoteImage(u64 handle, u32 aspect);
[[nodiscard]] u32 ImageAspect(u64 handle);
/// C6 (D10): an image's layout when it is not GENERAL (the stream's layout for engine images; a CPU-only texture can stay read-only); ownership transfers keep it
void NoteImageLayout(u64 handle, u32 layout);
[[nodiscard]] u32 ImageLayout(u64 handle); ///< VK_IMAGE_LAYOUT_GENERAL unless noted otherwise ///< 0: unknown
/// The dependency of `later` on `earlier` (later runs after earlier in stream order): read after write, write after read, write after write on overlapping
/// ranges of the same resource; any unknown bit on either side is a dependency too (an ordering boundary)
enum class Dep : u8 { None, Raw, War, Waw, Unknown };
[[nodiscard]] Dep DependsOn(const Footprint& later, const Footprint& earlier);
/// The barrier `later` needs after `earlier` (stage / access bits as VkPipelineStageFlags2 / VkAccessFlags2); none when they are independent
struct BarrierSpec {
    bool needed{};
    u64 src_stages{}, src_access{}, dst_stages{}, dst_access{};
};
[[nodiscard]] BarrierSpec BarrierFor(const Footprint& later, const Footprint& earlier);
[[nodiscard]] u64 StagesOf(u8 agents);

/// A scheduling unit: one timeline value of the frame stream (a pre-recorded segment or a recording thread's submission)
struct Unit {
    u64 value{};
    u64 batch{};            ///< its segment (0: a recording thread's submission)
    u8 queue{0xff};         ///< the game queue (0xff: none / mixed)
    bool authorized{};      ///< released at the game's submit of its queue (or an earlier producer authorization)
    bool recorded{};        ///< its command buffers are complete
    bool submitted{};
    const Footprint* fp{};  ///< observed (recorded) or declared
};
/// The scheduler's verdict for a ready unit behind unready predecessors in value order
enum class Verdict : u8 { InOrder, Issue, HeldUnknown, HeldConflict, HeldNotReady, HeldCycle, Count };
struct Decision {
    Verdict verdict{Verdict::InOrder};
    u64 blocked_by{};       ///< the predecessor that decided it (0: none)
    Dep dep{Dep::None};
};
/// The graph over `window` (in value order, unsubmitted units): which ready unit may go ahead of the unready ones before it. Builds the edges (each later unit
/// against every earlier one), checks they are acyclic (Kahn; extra edges from cross-queue waits included), and returns per unit the verdict. Proposed order:
/// the ready units in value order, each after the units it depends on.
struct Edge {
    u64 from{}, to{}; ///< `to` must wait for `from`
};
std::vector<Decision> Propose(std::span<const Unit> window, std::span<const Edge> extra_edges = {});
/// Notes a decision (counters, the last proposals ring, the trace's Proposal event)
void NoteDecision(const Unit& unit, const Decision& d, bool issued);
/// C6 (D5): the recorded footprint of `value` against what its producers declared (when they did): every recorded range must lie in a declared range of the same
/// resource, a write in a declared write; misses are counted by kind (`/coord` c5a.declarations). The scheduler trusts a declaration only for an unrecorded unit.
void AuditDeclared(u64 value, const Footprint& recorded);
/// What the scheduler decided for `value` (the last 4096 values with a decision other than in order): any decision, issued ahead, held for a conflict
struct ValueDecisions {
    bool any{}, issued{}, conflict{};
};
[[nodiscard]] ValueDecisions DecisionsFor(u64 value);
/// Declared footprints: a producer publishes its unit's uses before it is recorded (C5a publication, separate from authorization)
void Declare(u64 value, Footprint fp);
[[nodiscard]] const Footprint* Declared(u64 value);
void ForgetDeclared(u64 below_value);
/// Producer authorization (earlier than the game's submit): only for work whose producer proved its inputs final; off unless sched is 2
[[nodiscard]] bool ProducerAuthorizationOn();
void NoteProducerAuthorized();
/// Barrier generation: a unit issued ahead whose predecessors need no barrier against it (the full barrier it starts with could be narrowed; counted)
void NoteNarrowable(u32 n);
/// A complete footprint the owner received (counts trusted ones and, per unknown bit, the others: C6 audit of what keeps units from going ahead)
void NoteFootprintSeen(const Footprint& fp);
[[nodiscard]] nlohmann::json SchedReport();
/// Any overlap of two footprints on one resource, reads included (a queue-family ownership transfer is needed for any access, not only for writes)
[[nodiscard]] bool AnyOverlap(const Footprint& a, const Footprint& b);

// ------------------------------------------------------------------------------------------------ C5b: compute queue route
/// Set by the stream at Init: whether the device has the coordination compute queue, its family, and whether it is the graphics family
void SetComputeQueue(bool available, u32 family, bool same_family);
[[nodiscard]] bool ComputeQueueAvailable();
enum class RouteFallback : u8 { NoQueue, SwitchOff, NotComputeQueue, WorkKind, Transitions, NoPrerecord, SingleRecorder, Failed, DirectPathActive, UnknownAspect, Count };
void NoteRouteFallback(RouteFallback why);
void NoteRouted(u64 value, u64 compute_value, u32 transfers);
void NoteJoin(u64 graphics_value, u64 compute_value, bool forced, u32 transfers);
/// The game's compute-queue submit whose results (labels, readbacks: e.g. physics units) depend on routed work: the graphics value its records wait for and
/// the compute value it implies (collection pairs a result with the generation that produced it)
void NoteCollection(u32 game_queue, u64 graphics_value, u64 compute_value);
[[nodiscard]] nlohmann::json RouteReport();

} // namespace Core::Vkb::Coord
