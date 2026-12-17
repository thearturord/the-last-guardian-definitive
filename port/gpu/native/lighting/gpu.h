// SPDX-License-Identifier: GPL-2.0-or-later
// gpu: the deferred lighting's commands as Vulkan, with the game's own recompiled programs. It decides nothing: which programs, with what and how many groups is in the plan
// (deferred.h), the barriers in front of each are the frame plan's. Pipelines are made ahead; what is missing is said before anything is recorded.
#pragma once
#include <map>
#include "lighting/deferred.h"
#include "render_gpu/bindings.h"

namespace lighting {
struct Bindings {
    std::array<vk::ImageView, Images> images{};
    std::array<gpu::BufferBinding, Buffers> buffers{};
    std::array<vk::Sampler, 16> samplers{};
    std::map<u32, gpu::BufferBinding> words{}; ///< by program: DescriptorWords, uploaded
};
class Gpu {
public:
    ~Gpu();
    void Make(vk::Device device, bool subgroup64) { device_ = device, subgroup64_ = subgroup64; }
    /// Empty, or why not. `module`: the recompiled program, SPIR-V
    const char* AddProgram(u32 hash, std::span<const u32> module);
    /// Everything the plan names is there
    [[nodiscard]] bool Resolves(const Deferred& plan, const Bindings& b, std::string& why) const;
    /// One pass of a plan that resolves; its barriers are recorded already
    void Encode(vk::CommandBuffer cb, const Pass& pass, const Bindings& b) const;

private:
    struct Made { vk::DescriptorSetLayout set; vk::PipelineLayout layout; vk::Pipeline pipeline; };
    vk::Device device_;
    bool subgroup64_{};
    std::map<u32, Made> programs_;
};
} // namespace lighting
