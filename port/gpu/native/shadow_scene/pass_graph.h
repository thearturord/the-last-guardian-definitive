// SPDX-License-Identifier: GPL-2.0-or-later
// pass_graph: a described pass + the frame's resource facts -> a frozen Schedule: exact uses, producer waits, recording spans. All checks happen here,
// before a worker is chosen; a failed unit has produced no command.
#pragma once
#include <memory>
#include <vector>
#include "shadow_scene/depth_planner.h"
#include "shadow_scene/resources.h"

namespace shadow {

enum class Stage : u8 { Index, Vertex, DepthTarget, Indirect, Pixel };
struct Use {
    Key resource{};
    u64 content{}, storage{};
    u64 offset{}, bytes{}; ///< exact byte range (an image: its whole backing)
    Stage stage{Stage::Index};
    bool write{};
    std::shared_ptr<const Backing> hold; ///< keeps the storage alive while the schedule lives (until GPU completion in the later adapter)
};
/// Another pass of the frame's graph, as its owner declared it (id > 0; `after`: the nodes it waits for)
struct Node {
    u32 id{};
    std::vector<u32> after;
};
struct CompileOptions {
    u32 node{1};                ///< this pass's id in the graph
    u32 packets_per_span{256};  ///< contiguous packet spans for independent recording
    std::vector<Node> others;
};
struct Span {
    u32 first{}, count{};
};
/// Immutable; owns everything recording needs. A recorder gets this and nothing else (no store, no snapshot lookups).
struct ScheduleData {
    u32 node{};
    Pass pass;
    std::vector<Use> uses; ///< sorted by (resource, stage, offset), merged
    std::vector<u32> waits;
    std::vector<Span> spans; ///< at least one (the clear of an empty view)
};
using Schedule = std::shared_ptr<const ScheduleData>;
Result<Schedule> Compile(Pass pass, const ResourceTable& table, const CompileOptions& opt);
} // namespace shadow
