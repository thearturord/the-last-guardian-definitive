// SPDX-License-Identifier: GPL-2.0-or-later
#include "render_core/empty_gpu.h"
#include "lighting/gpu.h"

namespace lighting {
namespace {
/// The recompiler's push constants (shadps4/shader_recompiler/resource.h PushData). All zero for these programs: the viewport is for draws, the user registers live in the words, and the
/// bindings start on their descriptors' own offsets
constexpr std::array<u8, 84> Push{};
constexpr auto Where = vk::ShaderStageFlagBits::eCompute;
constexpr auto At = [](auto e) { return static_cast<std::size_t>(e); };
} // namespace
Gpu::~Gpu() {
    for (auto& [n, p] : programs_) device_.destroyPipeline(p.pipeline), device_.destroyPipelineLayout(p.layout), device_.destroyDescriptorSetLayout(p.set);
}
const char* Gpu::AddProgram(u32 hash, std::span<const u32> code) {
    if (programs_.contains(hash)) return nullptr;
    const Program* p = Find(hash);
    if (p == nullptr) return "a program nobody has compared yet";
    std::vector<vk::DescriptorSetLayoutBinding> slots;
    const auto add = [&](vk::DescriptorType type) { slots.push_back({static_cast<u32>(slots.size()), type, 1, Where}); };
    for (std::size_t i = 0; i < p->buffers.size() + (p->descriptor_words != 0); ++i) add(vk::DescriptorType::eStorageBuffer);
    for (const Image i : p->images) add(i == Image::SceneColour ? vk::DescriptorType::eStorageImage : vk::DescriptorType::eSampledImage);
    for (std::size_t i = 0; i < p->samplers.size(); ++i) add(vk::DescriptorType::eSampler);
    Made m;
    const auto set = device_.createDescriptorSetLayout({.flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR, .bindingCount = static_cast<u32>(slots.size()), .pBindings = slots.data()});
    if (set.result != vk::Result::eSuccess) return "a descriptor set layout";
    m.set = set.value;
    const vk::PushConstantRange push{.stageFlags = Where, .size = sizeof Push};
    const auto layout = device_.createPipelineLayout({.setLayoutCount = 1, .pSetLayouts = &m.set, .pushConstantRangeCount = 1, .pPushConstantRanges = &push});
    if (layout.result != vk::Result::eSuccess) return device_.destroyDescriptorSetLayout(m.set), "a pipeline layout";
    m.layout = layout.value;
    const auto module = device_.createShaderModule({.codeSize = code.size_bytes(), .pCode = code.data()});
    if (module.result != vk::Result::eSuccess) return device_.destroyPipelineLayout(m.layout), device_.destroyDescriptorSetLayout(m.set), "a shader module";
    const vk::PipelineShaderStageRequiredSubgroupSizeCreateInfo wide{.requiredSubgroupSize = 64};
    const auto pipeline = device_.createComputePipeline({}, {.stage = {.pNext = subgroup64_ ? &wide : nullptr, .stage = Where, .module = module.value, .pName = "main"}, .layout = m.layout});
    device_.destroyShaderModule(module.value);
    if (pipeline.result != vk::Result::eSuccess) return device_.destroyPipelineLayout(m.layout), device_.destroyDescriptorSetLayout(m.set), "a pipeline";
    m.pipeline = pipeline.value;
    programs_.emplace(hash, m);
    return nullptr;
}
bool Gpu::Resolves(const Deferred& plan, const Bindings& b, std::string& why) const {
    for (const Pass& pass : plan.passes) {
        const Program& p = *pass.program;
        const auto no = [&](const std::string& what) { return why = std::string{p.name} + ": " + what + " is not there", false; };
        if (!programs_.contains(p.hash)) return no("its pipeline");
        for (const Image i : p.images) if (!b.images[At(i)]) return no(NameOf(i));
        for (const Buffer i : p.buffers) if (!b.buffers[At(i)].buffer || b.buffers[At(i)].bytes < plan.buffers[At(i)].bytes) return no(NameOf(i));
        for (const u8 s : p.samplers) if (!b.samplers[s]) return no("sampler " + std::to_string(s));
        if (p.descriptor_words != 0) if (const auto w = b.words.find(p.hash); w == b.words.end() || w->second.bytes < p.descriptor_words * 4ull) return no("its block of descriptor words");
        if (pass.indirect) if (const auto& a = b.buffers[At(Buffer::Arguments)]; !a.buffer || a.bytes < pass.arguments + 12) return no(NameOf(Buffer::Arguments));
    }
    return true;
}
void Gpu::Encode(vk::CommandBuffer cb, const Pass& pass, const Bindings& b) const {
    const Program& p = *pass.program;
    const Made& m = programs_.at(p.hash);
    std::array<vk::DescriptorBufferInfo, Buffers + 1> buffers;
    std::array<vk::DescriptorImageInfo, Images + 16> images;
    std::array<vk::WriteDescriptorSet, Buffers + 1 + Images + 16> writes;
    u32 n = 0, nb = 0, ni = 0;
    const auto buffer = [&](const gpu::BufferBinding& x) {
        buffers[nb] = {x.buffer, x.offset, x.bytes};
        writes[n] = {.dstBinding = n, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &buffers[nb]}, ++n, ++nb;
    };
    const auto image = [&](vk::DescriptorType type, const vk::DescriptorImageInfo& x) {
        images[ni] = x;
        writes[n] = {.dstBinding = n, .descriptorCount = 1, .descriptorType = type, .pImageInfo = &images[ni]}, ++n, ++ni;
    };
    for (const Buffer i : p.buffers) buffer(b.buffers[At(i)]);
    if (p.descriptor_words != 0) buffer(b.words.at(p.hash));
    for (const Image i : p.images) image(i == Image::SceneColour ? vk::DescriptorType::eStorageImage : vk::DescriptorType::eSampledImage, {{}, b.images[At(i)], vk::ImageLayout::eGeneral});
    for (const u8 s : p.samplers) image(vk::DescriptorType::eSampler, {b.samplers[s], {}, vk::ImageLayout::eUndefined});
    cb.bindPipeline(vk::PipelineBindPoint::eCompute, m.pipeline);
    cb.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, m.layout, 0, n, writes.data());
    cb.pushConstants(m.layout, Where, 0, sizeof Push, Push.data());
    if (render::NoDispatches()) return;
    if (const auto& a = b.buffers[At(Buffer::Arguments)]; pass.indirect) cb.dispatchIndirect(a.buffer, a.offset + pass.arguments);
    else cb.dispatch(pass.groups[0], pass.groups[1], pass.groups[2]);
}
} // namespace lighting
