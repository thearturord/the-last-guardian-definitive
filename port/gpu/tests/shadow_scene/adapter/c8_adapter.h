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
    std::function<vk::Pipeline(const cmd::Pipeline&)> pipeline; ///< the port's own pipelines (depth.vert, depth_cutout.frag), made ahead of use
    vk::PipelineLayout layout{};                                ///< PushConstants (vertex | fragment); set 0: instance records and kept list, set 1: alpha texture, set 2: streams
    std::function<vk::DescriptorSet(const cmd::Instances&)> instance_set; ///< null: not made
    std::function<vk::DescriptorSet(const cmd::Alpha&)> alpha_set;
    /// packed ids and matrices with the vertex buffer they index, blend weights, cell ids and table (the second uv set is a vertex binding)
    std::function<vk::DescriptorSet(const cmd::Streams&, const Key& vertices)> stream_set;
    /// the graph's identity of a resource: backend id and the pointer generation its tracker checks
    std::function<std::optional<std::pair<u64, u64>>(const Key&)> graph_id;
    std::function<Live()> live; ///< at commit: the current world and atlas
};
/// depth.vert / depth_cutout.frag: Constants
struct PushConstants {
    std::array<float, 16> clip_from_object{};
    std::array<float, 4> uv_transform{};
    float alpha_reference{};
    u32 use_list{};
    float alpha_floor{};
    u32 alpha_dither{}, cells{}, vertex_words{};
};
static_assert(sizeof(PushConstants) == 104); // (128 is what every device has)
/// Every binding the unit names resolves (no side effect: the graph's preflight)
bool Resolves(const ScheduleData& s, const Bindings& b, std::string& why);
void Encode(vk::CommandBuffer cb, const std::vector<Command>& unit, const Bindings& b);
/// The whole shadow pass as one non-draw step of a C8 unit: the graph's stage commits or discards it as one
std::optional<Core::C8::Graph::Unit> ToGraphUnit(const Schedule& s, std::shared_ptr<Unit> unit, const Bindings& b, std::string& why);
} // namespace shadow::adapter
