// SPDX-License-Identifier: GPL-2.0-or-later
// COMPILE-ONLY (S3): how a shadow scene unit would enter the existing C8 graph and Vulkan stream. Nothing calls this; it is built by check.sh to prove the
// interfaces fit. It names no engine object: what it needs from the running port is the Bindings below.
#pragma once
#include <functional>
#include <optional>
#include "native/shadps4/video_core/renderer_vulkan/vk_common.h" // (the port's Vulkan configuration: before any other Vulkan header)
#include "native/native_c8_graph.h"
#include "shadow_scene/record.h"

namespace shadow::adapter {
struct BufferBinding {
    vk::Buffer buffer{};
    vk::DeviceSize offset{};
};
struct ImageBinding {
    vk::Image image{};
    vk::ImageView view{};     ///< the slot's own depth view (one layer)
    vk::ImageLayout layout{}; ///< as the stream keeps it
};
/// What the live side must supply (none of it exists yet)
struct Bindings {
    std::function<std::optional<BufferBinding>(const Key&)> buffer;
    std::function<std::optional<ImageBinding>(const Key&)> image;
    std::function<vk::Pipeline(const cmd::Pipeline&)> pipeline; ///< the port's own pipelines (depth_rigid.vert), made ahead of use
    vk::PipelineLayout layout{};                                ///< one 64-byte vertex push constant
    /// the graph's identity of a resource: backend id and the pointer generation its tracker checks
    std::function<std::optional<std::pair<u64, u64>>(const Key&)> graph_id;
    std::function<Live()> live; ///< at commit: the current world and atlas
};
/// Every binding the unit names resolves (no side effect: the graph's preflight)
bool Resolves(const ScheduleData& s, const Bindings& b, std::string& why);
void Encode(vk::CommandBuffer cb, const std::vector<Command>& unit, const Bindings& b);
/// The whole shadow pass as one non-draw step of a C8 unit: the graph's stage commits or discards it as one
std::optional<Core::C8::Graph::Unit> ToGraphUnit(const Schedule& s, std::shared_ptr<Unit> unit, const Bindings& b, std::string& why);
} // namespace shadow::adapter
