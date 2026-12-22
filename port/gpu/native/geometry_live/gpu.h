// SPDX-License-Identifier: GPL-2.0-or-later
// gpu: the geometry passes' commands as Vulkan, with the game's own recompiled material programs. It decides nothing: what to draw, with which bindings and in
// which state is in the commands. Pipelines are made ahead; a program that could not be made leaves the pass undrawn, never a draw out of it.
#pragma once
#include <functional>
#include <map>
#include <memory>
#include <shared_mutex>
#include <span>
#include <vector>
#include "render_core/triangle_runs.h"
#include "render_gpu/bindings.h"
#include "geometry_scene/pass.h"

namespace geometry::live {
using render::gpu::BufferBinding;
using render::gpu::ImageBinding;

/// A recompiled program as the backend needs it: the two modules and how their bindings are laid out (geometry_scene/pass.h says which slots they are)
struct ProgramCode {
    std::vector<u32> vertex, pixel; ///< SPIR-V (pixel empty: depth only)
    std::array<u32, 2> buffers{}, images{}, samplers{}; ///< vertex, pixel; the pixel stage's bindings come first in the set
    std::vector<u32> colour_formats; ///< VkFormat
    u32 depth_format{};
    bool depth_clamp{}, depth_clip{true}, negative_one_to_one{}, provoking_first{true};
    bool sorted_colour{},leading_colour{},packed_vertices{};
};
struct Bindings {
    std::function<std::optional<BufferBinding>(const Key&)> buffer;
    std::function<BufferBinding(u32)> block; ///< the pass's constant block
    std::function<std::optional<ImageBinding>(const Key&)> image; ///< sampled views and targets
    std::function<vk::Sampler(u32)> sampler;
    std::function<void(vk::CommandBuffer, u64 program, u32 indices)> behind_draw{}; ///< measuring only
    std::array<float, 2> shift{}; ///< the anti-aliasing's offset of the frame, in texels
    const render::runs::Visible* visible{}; ///< by the unit's draws in their order: the index ranges the view can see. Null, or another number of draws: all of them
};
class Gpu {
public:
    ~Gpu();
    /// Empty, or why not
    const char* Make(vk::Device device, bool subgroup64);
    const char* AddProgram(u32 number, const ProgramCode& code); ///< any thread, also while another encodes
    [[nodiscard]] bool Has(u32 number) const { const std::shared_lock lock{m_}; return programs_.contains(number); }
    struct Handles { vk::DescriptorSetLayout set; vk::PipelineLayout layout; vk::Pipeline pipeline; };
    Handles Pipeline(u32 id) const {
        const std::shared_lock lock{m_};
        const auto& p=programs_.at(id);
        return {p.set,p.layout,p.pipeline};
    }
    /// Everything the schedule names is there
    [[nodiscard]] bool Resolves(const ScheduleData& s, const Bindings& b, std::string& why) const;
    /// Draws left out because something was missing (0 after Resolves)
    u32 Encode(vk::CommandBuffer cb, std::span<const Command> unit, const Bindings& b) const;

private:
    struct Made { vk::DescriptorSetLayout set; vk::PipelineLayout layout; vk::Pipeline pipeline; std::array<u32, 2> buffers{}, images{}, samplers{}; };
    vk::Device device_;
    bool subgroup64_{};
    mutable std::shared_mutex m_; ///< programs_
    std::map<u32, Made> programs_;
};
} // namespace geometry::live
