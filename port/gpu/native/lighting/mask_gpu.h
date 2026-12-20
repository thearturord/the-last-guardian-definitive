// SPDX-License-Identifier: GPL-2.0-or-later
// mask_gpu: the light mask's commands as Vulkan, with the game's own recompiled programs. It decides nothing (mask.h does); what is missing is said before anything is recorded.
#pragma once
#include "lighting/mask.h"
#include "render_gpu/bindings.h"

namespace lighting {
struct MaskBindings {
    vk::ImageView target;  ///< all of the mask, to draw into
    vk::ImageView stencil; ///< both aspects of the depth target
    vk::ImageView depth;   ///< its depth, to look at
    std::vector<vk::ImageView> shadows; ///< by light, as in the plan
    gpu::BufferBinding camera, block;
    vk::Sampler sampler;
};
class MaskGpu {
public:
    ~MaskGpu();
    void Make(vk::Device device) { device_ = device; }
    /// Empty, or why not. The three programs' modules, as MaskPrograms names them; the formats of the mask and of the depth target
    const char* Load(const std::array<std::span<const u32>, 3>& modules, vk::Format target, vk::Format depth);
    [[nodiscard]] bool Resolves(const Mask& plan, const MaskBindings& b, std::string& why) const;
    /// The pass, whole; its barriers are recorded already. Outside a rendering
    void Encode(vk::CommandBuffer cb, const Mask& plan, const MaskBindings& b) const;
    // Replay a prefix from the clear. Zero draws leaves the cleared mask.
    void Prefix(vk::CommandBuffer cb,const Mask& plan,const MaskBindings& b,u32 draws) const;

private:
    vk::Device device_;
    vk::DescriptorSetLayout volume_set_, strip_set_;
    vk::PipelineLayout volume_layout_, strip_layout_;
    vk::Pipeline volume_;
    std::array<vk::Pipeline, MaskLights> strips_; ///< one for each component
};
} // namespace lighting
