// SPDX-License-Identifier: GPL-2.0-or-later
// COORD-1212 C0 / C1 (documents/native plan/render-coordination-plan.md), 2026-12-12: observation-only event trace of the frame stream. Test only: compiled in,
// inert until armed (/coord_trace?frames=N; ?dump=1 writes the events; ?reset=1). Every job that enters the stream gets an id while armed; its life is logged
// with one steady-clock time domain: enqueue (thread, kind, game queue, mark, the placeholder it goes into), the resolver taking it, held / released (issue 74),
// the submission it joins, its recording (thread, submission value) and every resource range it declares to the barrier tracker (Stream::Hazard / UsePass);
// the resolver's waits at placeholders, run-ahead hand-offs, the game's submits (call and the resolver reaching them), vkQueueSubmit, the GPU interval of each
// submission (calibrated stamps) and flips. Offline: scratchpad coord_graph.py builds the dependency graph from it.
#pragma once

#include <atomic>

#include "common/types.h"

namespace Core::Vkb::CoordTrace {

enum Type : u8 {
    Enq = 1,      ///< id, a: work | queue << 8 | mark << 16 | locked << 24 | is_placeholder << 25 | into_placeholder << 26; b: placeholder id (0: the stream)
    MoverPush,    ///< id, b: placeholder id (the heap mover put the job into the oldest open placeholder)
    Resolve,      ///< id (the resolver takes it, in stream order)
    Hold,         ///< id (held until its queue's game submit)
    Release,      ///< id (released at a game submit)
    Add,          ///< id, a: submission value
    RecBegin,     ///< id, a: submission value (recording thread)
    RecEnd,       ///< id
    Use,          ///< id (the job being recorded), a: handle, b: begin, c: end | write << 63
    QueueSubmit,  ///< a: value
    GameSubmitCall,  ///< a: queue (the game's thread)
    GameSubmitReach, ///< a: queue (the resolver reaches the engine's submit job)
    SpliceReach,  ///< id: placeholder (the resolver reaches it)
    SpliceLeave,  ///< id: placeholder, a: wait ns
    Ahead,        ///< id: placeholder, a: the runner's submission value
    Gpu,          ///< a: value, b: GPU begin (steady ns), c: GPU end
    Flip,
    SpliceClose,  ///< id: placeholder (its worker closed it)
    // COORD-1212-bazzite (appended: older dumps keep their numbers)
    Chunk,        ///< C4: a part of a submission went to the queue: a: value, b: part index, c: 1 when it is the last part (carries the signal)
    Proposal,     ///< C5a: the scheduler proposed a unit ahead of an unready predecessor: a: its value, b: the predecessor's value, c: 1 issued, 0 held (why in /coord)
    Route,        ///< C5b: a unit went to the compute queue: a: its value, b: the compute timeline value it signals
    Join,    ///< C5b: the graphics queue waits for the compute queue: a: the graphics value that waits, b: the compute value
    // exp-shadow-scene. Use: bit 63 of b a write, bit 62 an image (the end of a whole range has bit 63 set by itself)
    Task,         ///< id: which piece of the native passes' CPU work (shadow_live/own.cpp, geometry_live/own.cpp: the meters' numbers), a: how long it took until now, ns
    Native,       ///< id: the job being recorded is a native pass; a: 1 the shadow slot, 2 the G-buffer
    Checked,      ///< id: the barrier rule decided (Hazard): a: waited for | serves << 8 (kinds; 0: no barrier) | the command's kind << 16 | lantern << 24 | begin of a command buffer << 25; b: how many of the
                  ///< Use events before it, on this thread, are its command's; c: the program. The barrier is in front of that command
    Input,        ///< id: a dispatch; a: which of its buffers it only reads, b: a hash of the bytes (0: the CPU cannot see them, or too many), c: how many (native_gpu_costs.h)
    // M5. Keep the 40-byte format. All identities are local to the capture.
    Needs,        ///< id: wait, a: earlier matching signal job id (one per held generation)
    Grant,        ///< id: held item, a: queue, b: publication sequence, c: emergency
    Callback,     ///< a: queue, b: publication sequence, c: covering timeline
    Packet,       ///< id: native job, a: closed timeline, b: native tag
    Unit,         ///< id: query sequence, a: label unit
    Complete,     ///< id: query sequence or 0, a: timeline, b: lane, c: number of entries
    Table,        ///< id: query sequence, a: table version, b: family, c: groups
    ReadUnit,     ///< a: waited label unit, b: latest recording
    ReadTable,    ///< id: query sequence, a: table version, b: family, c: number of record lookups
    DropTable,    ///< id: query sequence, a: table version, b: family
    Display,      ///< a: ready tick, b: presenter frame, c: 1 prepared, 2 sampled, 3 submitted, 4 presented, 5 fence, 6 skipped, 7 present failed
    Decision,     ///< a: queue, b: publication sequence, c: scheduler mode
    ReturnTable,  ///< id: query sequence, a: version, b: family, c: invalid lookups
    PreparedUse,  ///< id: job, same encoding as Use before recording
    Prepared,     ///< id: job, a: native tag (0 dispatch), b: count, c: bindings available
    ContractBase, ///< same encoding as Use, original dispatch
    ContractExtra,///< same encoding as Use, possible native or comparison work
    Contract,     ///< program, base count, extra count
    SelectedUse,  ///< same encoding as Use, selected additional work
    Selected,     ///< program, path (0 fallback, 1 native, 2 compare, 3 plain, 4 blocked), extra count
    UploadSource, ///< guest address, engine buffer id, CPU write kind
    UploadFrozen, ///< device handle, bytes, payload tag at Prepare
    UploadInline, ///< device handle, bytes, payload tag at record
    DrawSource,   ///< device handle, guest stream address, packed matrix owner index or 0
    UploadCandidate, ///< guest address, update kind, device flags for diagnosis
    UploadPacket, ///< last job, physical value, count, bytes (only when sent independently)
    PriorPose,    ///< slot 88 as resolved in the camera job, Use encoding
    MaskUse,      ///< native S11 actual bindings, Use encoding, not a second barrier
    MaskTargets,  ///< S11 recorded, a target, b depth/stencil, c expected scene colour
    CameraLane,   ///< single camera recording token held for normal release
    DrawAdmitted, ///< id owns its release after queue predecessors. a: pending dispatch, b: pass, c: shared buffer
    ProducerRead, ///< a: declaration index, b: guest address or view id, c: original allocation id
    ProducerVersion, ///< a: index | observation flags << 32, b: original stamp, c: stamp at cut
    ProducerCut, ///< a: graphics cut, b/c: completed write labels at bind and cut
    ProducerKeep, ///< a: graphics cut, b: count of retained reads, c: all declared reads
    SnapshotRead, ///< a: index | slot<<32 | pose<<62 | equal<<63, b: ring address, c: active bytes
    SnapshotBind, ///< a: index | replaced<<63, b/c: actual descriptor buffer and offset at record
    SideUnit,     ///< a unit went to another queue: a: its value in the stream, b: its ticket there, c: 0 the physics question's queue, 1 the game's async compute
    SideWait,     ///< who waits for whom across queues: a: the waiting unit's value, b: what it waits for (a stream value, or a ticket), c: whose count that is: 0 question, 1 async compute, 2 the picture
};

extern std::atomic<bool> g_armed;
[[nodiscard]] inline bool Armed() {
    return g_armed.load(std::memory_order_relaxed);
}
/// A new job id (0 when not armed)
[[nodiscard]] u32 NewId();
void Ev(u8 type, u32 id, u64 a = 0, u64 b = 0, u64 c = 0);
/// The job being recorded on this thread (for Use events)
void SetCurrent(u32 id);
[[nodiscard]] u32 Current();
/// At every flip (counts the armed frames down)
void NoteFlip();

} // namespace Core::Vkb::CoordTrace
