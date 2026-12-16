// COORD-1212-bazzite C5d / C5e: stable frame data and the early frame dependency graph.
//
// Every recording unit the resolver produces is a task of the frame it was made in: a stream submission (graph mode: recorded by the shared pool) or a held
// segment (recorded by a prerecord lane). A task owns nothing the game thread can still change: its jobs captured their engine state when they were resolved,
// and they are owned by the task's item queue until a recording thread takes them. Tasks are built incrementally (jobs are added as the resolver makes them; a
// task is recordable as soon as it has its timeline value, before it is closed), so there is no full-frame collection barrier.
//
// At a task's close its published footprint (C5c) goes through the resource version table (per allocation: handle + generation, byte or subresource range;
// kept across frames until the writer retires): it gets producer edges (RAW / WAR / WAW) to the unretired tasks it depends on, and becomes the new version of
// what it writes. A task that could not publish everything is a boundary: it depends on every unretired task before it and every later task depends on it.
// Recording readiness (a value; nothing a recording reads is made by another recording) is kept apart from GPU execution readiness (every producer submitted).
// The submission scheduler (C5a) stays the downstream authority: the graph gives it declared footprints and producer edges before the work is recorded.
#pragma once

#include <span>
#include <vector>
#include <nlohmann/json_fwd.hpp>
#include "common/types.h"
#include "native/native_coord.h"

namespace Core::Vkb::Coord::Graph {

/// /coord?graph=1 (env TLG_COORD_GRAPH): graph mode for the stream's submissions (taken at the next submission boundary); default off
[[nodiscard]] bool On();
void SetOn(bool on);
[[nodiscard]] bool EnvDefault(); ///< TLG_COORD_GRAPH (what /coord?off restores)
/// The pool's size (TLG_COORD_POOL; default: half the hardware threads, 2..8)
[[nodiscard]] u32 PoolSize();
/// Pass-aware cutting (/coord?pass_cut=N, TLG_COORD_PASS_CUT): a stream task ends where the pass kind changes once it has N jobs (0: never; default 16)
[[nodiscard]] u32 PassCut();

/// The logical recording workloads (C5g)
enum class Pass : u8 { Shadow = 0, GBuffer = 1, Compute = 2, Other = 3, Count = 4 };
[[nodiscard]] const char* PassName(Pass p);

enum class State : u8 { Open, Closed, Recording, Recorded, Submitted, Retired };

/// Opens a task (`value` 0: not known yet, a held segment's comes at its release). Returns its id.
u64 Open(u64 value, u8 game_queue, bool held);
/// C6b (D18): why a job could not vouch for its footprint (bits)
enum Boundary : u8 { Label = 1, Splice = 2, Token = 4, Query = 8, InsideQuery = 16, CpuConsumer = 32, Debugger = 64, Unpublished = 128 };
/// C6b (D19): a draw's pass shape (colour targets << 1 | depth); NoShape for a job outside a pass
constexpr u16 NoShape = 0xffff;
/// A job of the open task: its pass kind and weight, whether it published its uses (added through TaskFootprint before), why not, its pass shape
void AddJob(u64 task, Pass pass, u32 weight, bool published, u8 why = 0, u16 shape = NoShape);
/// Its published uses (the stream's UseSink adds them)
Footprint* TaskFootprint(u64 task);
/// Closes it. The builder thread then seals its footprint, makes its edges from the version table, records its versions and, with `declare_value`,
/// declares its footprint as that value's (C5a) when complete. Returns the task's dominant pass kind.
Pass Close(u64 task, u64 declare_value = 0);
void SetValue(u64 task, u64 value);
void NoteState(u64 task, State s);
/// GPU execution readiness, for the scheduler: the values of the unsubmitted tasks `value`'s task must follow (its producers, a boundary before it); none:
/// it may execute once recorded and authorized. (Recording readiness is apart: a task records as soon as it has its value.)
/// False: the task's edges are not made yet (the builder thread makes them after its close): order it after every earlier unit.
bool ProducerValues(u64 value, std::vector<u64>& out);
/// Submissions in value order reached the queue up to `value` / completed up to `done`: tasks move to Submitted / Retired, versions and frames are dropped
void NoteSubmittedUpTo(u64 value);
void Retire(u64 done);
/// Pool counters (the stream's pool threads)
void NotePoolTake(Pass preferred, Pass taken, bool stole, u32 recording_now);
void NotePoolWait(u64 us);
/// C6b (D20): a pool thread's time recording a task and stalled on its producer (waiting for the task's next items)
void NotePoolRecord(u64 record_us, u64 stall_us);
/// D23: a unified worker recorded held work (counted in the pool's utilization)
void NoteHeldRecord(u64 us);
/// C6d: the timing and pool statistics start again (a measurement window of its own)
void ResetStats();
/// C6b: the ready queues' depth when a pool thread takes a task
void NoteReadyDepth(u32 depth);
/// C6b: a stream task went to the ready queue
void NoteDispatched(u64 task);

[[nodiscard]] nlohmann::json Report();

} // namespace Core::Vkb::Coord::Graph
