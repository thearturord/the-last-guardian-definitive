// SPDX-License-Identifier: GPL-2.0-or-later
// pass_graph: a described depth pass + the frame's resource facts -> a frozen Schedule: exact uses, producer waits, recording spans. All checks happen here,
// before a worker is chosen; a failed unit has produced no command.
#pragma once
#include <memory>
#include <vector>
#include "render_core/graph.h"
#include "shadow_scene/depth_planner.h"

namespace shadow {

struct CompileOptions {
    u32 node{1};                ///< this pass's id in the graph
    u32 packets_per_span{256};  ///< contiguous packet spans for independent recording
    std::vector<Node> others;
};
struct Span {
    u32 first{}, count{};
};
/// Immutable; owns everything recording needs. A recorder gets this and nothing else (no store, no snapshot lookups).
struct ScheduleData : Dependencies {
    u32 node{};
    Pass pass;
    std::vector<Span> spans; ///< at least one (the clear of an empty view)
};
using Schedule = std::shared_ptr<const ScheduleData>;
Result<Schedule> Compile(Pass pass, const ResourceTable& table, const CompileOptions& opt);
} // namespace shadow
