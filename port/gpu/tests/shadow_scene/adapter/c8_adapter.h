// SPDX-License-Identifier: GPL-2.0-or-later
// COMPILE-ONLY (S3): how a shadow scene unit would enter the existing C8 graph and Vulkan stream. Nothing calls this; it is built by check.sh to prove the
// interfaces fit. The encoder and the shaders are the live ones (shadow_live/encode.h); what it adds is the graph's side.
#pragma once
#include "shadow_live/encode.h"
#include "native/native_c8_graph.h"

namespace shadow::adapter {
struct GraphBindings {
    live::Bindings vulkan;
    /// the graph's identity of a resource: backend id and the pointer generation its tracker checks
    std::function<std::optional<std::pair<u64, u64>>(const Key&)> graph_id;
    std::function<Live()> live; ///< at commit: the current world and atlas
};
/// The whole shadow pass as one non-draw step of a C8 unit: the graph's stage commits or discards it as one
std::optional<Core::C8::Graph::Unit> ToGraphUnit(const Schedule& s, std::shared_ptr<Unit> unit, const GraphBindings& b, std::string& why);
} // namespace shadow::adapter
