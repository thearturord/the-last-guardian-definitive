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
/// C4: a released pre-recorded segment whose lane is still recording it goes to the GPU in parts: what is recorded so far (at least SplitMin draws) is
/// submitted without the timeline signal, the rest follows; only the last part signals the segment's value
[[nodiscard]] bool SplitSubmit();
[[nodiscard]] u32 SplitMin();
/// C5a: 0 off, 1 shadow (footprints, graph and proposed order only: nothing changes on the GPU), 2 issue (a proven-independent ready unit goes to the GPU ahead
/// of an unready predecessor, through the C4 owner; its timeline signal stays in value order)
[[nodiscard]] u32 Sched();
/// C5b: pre-recorded segments of the game's compute queues go to our compute queue (when there is one); 0: the single-queue path
[[nodiscard]] bool ComputeRoute();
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

} // namespace Core::Vkb::Coord
