// SPDX-License-Identifier: GPL-2.0-or-later
// encode: one committed shadow scene unit as Vulkan commands, with the port's own depth shaders. It names no engine object: what it needs is in Bindings.
#pragma once
#include <array>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include "render_core/triangle_runs.h"
#include "render_gpu/bindings.h"
#include "shadow_scene/record.h"

namespace shadow::live {
using namespace render::gpu;
/// depth.vert / depth_cutout.frag: Constants
struct PushConstants {
    std::array<float, 16> clip_from_object{};
    std::array<float, 4> uv_transform{};
    float alpha_reference{};
    u32 use_list{};
    float alpha_floor{};
    u32 alpha_dither{}, cells{}, vertex_words{}, position_word{}, uv_word{}, uv_words{};
};
static_assert(sizeof(PushConstants) == 116); // (128 is what every device has)
/// The one descriptor set (pushed): storage buffers 0 .. 8, the alpha texture 9; for the tile marks (gpu.h) their buffer 10 and a second texture 11
enum Binding : u32 { Records, Kept, Vertices, Uvs, PackedIds, PackedMatrices, BlendWeights, CellIds, CellTable, AlphaTexture, Marks, OtherTexture, BindingCount };
/// The bindings a variant's shaders read
u32 BindingMask(DepthVariant v);
/// What distinguishes two pipelines (the vertex layout is not part of it: the shaders fetch by word offsets)
struct PipelineKey {
    DepthVariant variant{};
    CompareOp compare{};
    CullMode cull{};
    FrontFace front{};
    float bias_constant{}, bias_slope{};
    bool operator==(const PipelineKey&) const = default;
};
PipelineKey KeyOf(const cmd::Pipeline& p);

struct Bindings {
    std::function<std::optional<BufferBinding>(const Key&)> buffer;
    std::function<std::optional<ImageBinding>(const Key&)> image; ///< the target and the alpha textures
    std::function<vk::Sampler(u32)> sampler;
    std::function<vk::Pipeline(const PipelineKey&)> pipeline; ///< made ahead of use (null: not made)
    vk::PipelineLayout layout{};
    vk::DeviceSize storage_alignment{1};
    vk::QueryPool probes{}; ///< reset by the caller; null: a unit with probes must not come here
    std::function<void(vk::CommandBuffer, u64 variant, u32 indices)> behind_draw{}; ///< measuring only
    const render::runs::Visible* visible{}; ///< by the unit's draws in their order: the index ranges the light can see. Null, or another number of draws: all of them
};
/// Everything the unit names resolves and can be bound (no side effect)
bool Resolves(const ScheduleData& s, const Bindings& b, std::string& why);
/// A draw that reads something which is not there any more is left out, as the game's own path leaves out a draw whose buffer cannot be found. Returns how many
u32 Encode(vk::CommandBuffer cb, std::span<const Command> unit, const Bindings& b);
} // namespace shadow::live
