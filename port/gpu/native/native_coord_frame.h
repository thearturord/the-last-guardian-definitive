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
/// A job of the open task: its pass kind and weight, and whether it published its uses (its uses are added with AddUses before)
void AddJob(u64 task, Pass pass, u32 weight, bool published);
/// Its published uses (the stream's UseSink adds them)
Footprint* TaskFootprint(u64 task);
/// Closes it: edges from the version table, its versions recorded. Returns the task's dominant pass kind.
Pass Close(u64 task);
void SetValue(u64 task, u64 value);
void NoteState(u64 task, State s);
/// A task's dominant pass kind so far (the open task's: by weight)
[[nodiscard]] Pass KindOf(u64 task);
/// Its footprint when complete (all jobs published, closed), sealed; null otherwise. Valid until it retires.
[[nodiscard]] const Footprint* CompleteFootprint(u64 task);
/// GPU execution readiness, for the scheduler: the values of the unsubmitted tasks `value`'s task must follow (its producers, a boundary before it); none:
/// it may execute once recorded and authorized. (Recording readiness is apart: a task records as soon as it has its value.)
void ProducerValues(u64 value, std::vector<u64>& out);
/// Submissions in value order reached the queue up to `value` / completed up to `done`: tasks move to Submitted / Retired, versions and frames are dropped
void NoteSubmittedUpTo(u64 value);
void Retire(u64 done);
/// Pool counters (the stream's pool threads)
void NotePoolTake(Pass preferred, Pass taken, bool stole, u32 recording_now);
void NotePoolWait(u64 us);

[[nodiscard]] nlohmann::json Report();

} // namespace Core::Vkb::Coord::Graph
