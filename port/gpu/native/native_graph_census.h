// SPDX-License-Identifier: GPL-2.0-or-later
// Redesign stage 2b (2026-12-01): the live per-frame task graph and its hand-off gaps, measured in play (TLG_GRAPH_CENSUS=1, off by default; endpoint
// /graph_census). Counters and per-edge samples only, no timeline capture.
#pragma once

#include <string>
#include "common/types.h"

namespace Core::GraphCensus {

/// TLG_GRAPH_CENSUS=1 (read once).
bool On();
/// From the SchedPoll hook (0x01e4b060): the polling manager and the guest return address (expected 0x01e4a399, after the call at 0x01e4a396).
void OnPoll(u64 manager, u64 ret);
/// From the SchedDispatch hook (0x01e4a6f0): a node started by a manager; only the per-frame runner's site (return 0x01e4a3dd) is timed.
void OnDispatch(u64 node, u64 ret);
/// From JobRun (ours): a job of `owner` starts / its body starts / it ended and signalled its owner (the owner's pending count may have reached done).
void OnJobStart(u64 owner);
void OnBodyStart(u64 owner);
void OnJobEnd(u64 owner);

u64 FindHandler(const char* name);
/// The engine task's name (its interned name), else its vtable as text.
std::string NodeNameOf(u64 node);

} // namespace Core::GraphCensus
