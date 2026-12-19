// SPDX-License-Identifier: GPL-2.0-or-later
// The display stage's commands on this device: full-screen draws of the game's recompiled programs (the recording's library) and Post 2 as a
// compute dispatch of the recorded module, both bound from display_stage::Command roles. The draw pipeline follows tests/m4/finish.h (Program)
// and the dispatch tests/scene_replay/dispatch.h (Make): those are private to their classes and tied to their own inputs, so the few lines are
// repeated here rather than changing shared files.
#pragma once
#include <map>
#include <string>
#include <vector>
#include "scene_replay/dispatch.h"

namespace display_gpu {
using dataset::json;
using dataset::u32;
using dataset::u64;
using dataset::u8;
constexpr unsigned W = 320, H = 180;
constexpr auto Stages = vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment;
struct Pipeline {
    vk::Pipeline pipe;
    vk::PipelineLayout layout;
    vk::DescriptorSetLayout desc;
};
/// The recorded library's programs (one json of pipeline specs, modules by stage and hash)
class Programs {
public:
    Programs(const dataset::Set& set, dataset::Content& c) : set_(set), c_(c) {
        library_ = json::parse(set.Bytes(dataset::Set::Of(set.about.at("library").at("piece"))));
        for (const auto& m : json::parse(set.Bytes(dataset::Set::Of(set.about.at("programs").at("piece"))))) modules_[{m.at(0), m.at(1)}].push_back(m.at(2));
        const auto p = c.d.gpu.getProperties2<vk::PhysicalDeviceProperties2, vk::PhysicalDeviceSubgroupSizeControlProperties>().get<vk::PhysicalDeviceSubgroupSizeControlProperties>();
        request_ = p.minSubgroupSize <= 64 && p.maxSubgroupSize >= 64 && (p.requiredSubgroupSizeStages & Stages) == Stages;
        wave64_ = request_ || (p.minSubgroupSize == 64 && p.maxSubgroupSize == 64);
    }
    [[nodiscard]] bool Wave64() const { return wave64_; }
    const json& Spec(unsigned id) const { return library_.at(id); }
    static u32 Hash(const json& stage) { return static_cast<u32>(std::stoull(stage.at("hash").get<std::string>(), nullptr, 16)); }
    /// The id of the one program with these two shaders, or ~0u
    unsigned Find(u32 vs, u32 ps) const {
        unsigned id = ~0u;
        for (unsigned i = 0; i < library_.size(); ++i) {
            const auto& s = library_[i];
            if (!s.contains("ps") || !s.at("ps").is_object() || !s.contains("vs") || !s.at("vs").is_object()) continue;
            if (Hash(s.at("vs")) != vs || Hash(s.at("ps")) != ps) continue;
            if (id != ~0u) return ~1u;
            id = i;
        }
        return id;
    }
    /// A full-screen pipeline of program `id` into one attachment of `format`, channels `mask`, scissor `rows` high
    const Pipeline* Draw(unsigned id, u32 format, u32 mask, u32 rows, std::string& why) {
        const auto key = std::to_string(id) + "/" + std::to_string(format) + "/" + std::to_string(mask) + "/" + std::to_string(rows);
        if (const auto it = draws_.find(key); it != draws_.end()) return &it->second;
        const auto& p = library_.at(id);
        if (p.at("topology") != 6 || p.at("samples") != 1 || p.at("depth_format") != 0 || !p.at("attributes").empty() || p.at("colors").size() != 1)
            return why = "unsupported draw pipeline", nullptr;
        auto dev = c_.d.device;
        std::vector<vk::DescriptorSetLayoutBinding> bindings;
        std::array<vk::PipelineShaderStageCreateInfo, 2> shaders;
        static const vk::PipelineShaderStageRequiredSubgroupSizeCreateInfo wide{.requiredSubgroupSize = 64};
        for (u32 i = 0; i < 2; ++i) {
            const auto& desc = p.at(i ? "vs" : "ps");
            const auto flag = i ? vk::ShaderStageFlagBits::eVertex : vk::ShaderStageFlagBits::eFragment;
            const auto found = modules_.find({i ? "vertex" : "pixel", desc.at("hash")});
            if (found == modules_.end()) return why = "module missing", nullptr;
            const auto bytes = set_.Bytes(dataset::Set::Of(found->second.at(desc.at("module").get<unsigned>())));
            if (bytes.empty() || bytes.size() % 4 || desc.at("first_binding") != bindings.size()) return why = "shader module", nullptr;
            const auto shader = headless::Vk(dev.createShaderModule({.codeSize = bytes.size(), .pCode = reinterpret_cast<const u32*>(bytes.data())}));
            shaders[i] = {.pNext = request_ ? &wide : nullptr, .stage = flag, .module = shader, .pName = "main"};
            const auto add = [&](const char* name, vk::DescriptorType type) {
                for (std::size_t n = 0; n < desc.at(name).size(); ++n) bindings.push_back({static_cast<u32>(bindings.size()), type, 1, flag});
            };
            add("buffers", vk::DescriptorType::eStorageBuffer);
            add("images", vk::DescriptorType::eSampledImage);
            add("samplers", vk::DescriptorType::eSampler);
        }
        Pipeline& out = draws_[key];
        out.desc = headless::Vk(dev.createDescriptorSetLayout({.bindingCount = static_cast<u32>(bindings.size()), .pBindings = bindings.data()}));
        const vk::PushConstantRange push{.stageFlags = Stages, .size = 128};
        out.layout = headless::Vk(dev.createPipelineLayout({.setLayoutCount = 1, .pSetLayouts = &out.desc, .pushConstantRangeCount = 1, .pPushConstantRanges = &push}));
        const auto fmt = vk::Format(format);
        const vk::PipelineRenderingCreateInfo info{.colorAttachmentCount = 1, .pColorAttachmentFormats = &fmt};
        const vk::PipelineColorBlendAttachmentState rgba{.colorWriteMask = vk::ColorComponentFlags(mask)};
        const vk::PipelineColorBlendStateCreateInfo blend{.attachmentCount = 1, .pAttachments = &rgba};
        const vk::PipelineVertexInputStateCreateInfo vertex{};
        const vk::PipelineInputAssemblyStateCreateInfo assembly{.topology = vk::PrimitiveTopology::eTriangleList};
        const vk::Viewport viewport{0, H, W, -float(H), 0, 1};
        const vk::Rect2D rect{{0, 0}, {W, rows}};
        const vk::PipelineViewportStateCreateInfo vp{.viewportCount = 1, .pViewports = &viewport, .scissorCount = 1, .pScissors = &rect};
        const vk::PipelineRasterizationStateCreateInfo raster{.depthClampEnable = true, .frontFace = vk::FrontFace::eClockwise, .lineWidth = 1};
        const vk::PipelineMultisampleStateCreateInfo ms{.rasterizationSamples = vk::SampleCountFlagBits::e1};
        out.pipe = headless::Vk(dev.createGraphicsPipeline({}, {.pNext = &info, .stageCount = 2, .pStages = shaders.data(), .pVertexInputState = &vertex,
                                                               .pInputAssemblyState = &assembly, .pViewportState = &vp, .pRasterizationState = &raster,
                                                               .pMultisampleState = &ms, .pColorBlendState = &blend, .layout = out.layout}));
        for (auto& s : shaders) dev.destroyShaderModule(s.module);
        return &out;
    }
    /// The recorded dispatch's own program (push descriptors: buffers, images, samplers in the recorded order)
    const Pipeline* Compute(const dataset::Dispatch& d, bool asks, std::string& why) {
        const json& w = d.whole;
        const std::string key = w.at("module");
        if (const auto it = computes_.find(key); it != computes_.end()) return &it->second;
        auto dev = c_.d.device;
        const auto code = set_.Bytes(dataset::Set::Of(w.at("module")));
        const auto module = headless::Vk(dev.createShaderModule({.codeSize = code.size(), .pCode = reinterpret_cast<const u32*>(code.data())}));
        std::vector<vk::DescriptorSetLayoutBinding> b;
        const auto add = [&](vk::DescriptorType t) { b.push_back({.binding = static_cast<u32>(b.size()), .descriptorType = t, .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute}); };
        for (std::size_t i = 0; i < d.bindings.size(); ++i) add(vk::DescriptorType::eStorageBuffer);
        for (const json& i : w.at("images")) add(i.at("written").get<bool>() ? vk::DescriptorType::eStorageImage : vk::DescriptorType::eSampledImage);
        for (std::size_t i = 0; i < w.at("samplers").size(); ++i) add(vk::DescriptorType::eSampler);
        Pipeline& p = computes_[key];
        p.desc = headless::Vk(dev.createDescriptorSetLayout({.flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR, .bindingCount = static_cast<u32>(b.size()), .pBindings = b.data()}));
        const vk::PushConstantRange push{.stageFlags = vk::ShaderStageFlagBits::eCompute, .size = static_cast<u32>(w.at("push").size())};
        p.layout = headless::Vk(dev.createPipelineLayout({.setLayoutCount = 1, .pSetLayouts = &p.desc, .pushConstantRangeCount = 1, .pPushConstantRanges = &push}));
        const vk::PipelineShaderStageRequiredSubgroupSizeCreateInfo size{.requiredSubgroupSize = w.at("subgroup")};
        const auto [result, pipeline] = dev.createComputePipeline({}, {.stage = {.pNext = size.requiredSubgroupSize != 0 && asks ? &size : nullptr, .stage = vk::ShaderStageFlagBits::eCompute, .module = module, .pName = "main"}, .layout = p.layout});
        dev.destroyShaderModule(module);
        if (result != vk::Result::eSuccess) return computes_.erase(key), why = "the program makes no pipeline here", nullptr;
        p.pipe = pipeline;
        return &p;
    }

private:
    const dataset::Set& set_;
    dataset::Content& c_;
    json library_;
    std::map<std::pair<std::string, std::string>, std::vector<std::string>> modules_;
    std::map<std::string, Pipeline> draws_, computes_;
    bool request_{}, wave64_{};
};
/// A private 320x180 image of one format (a mutable one viewed through `view`)
struct Target {
    vk::Image image;
    vk::ImageView view;
    u32 format{}, view_format{};
};
inline Target MakePicture(headless::Device& d, u32 format, u32 view_format, vk::ImageUsageFlags usage) {
    Target p{.format = format, .view_format = view_format};
    p.image = d.MakeImage({.flags = format != view_format ? vk::ImageCreateFlagBits::eMutableFormat : vk::ImageCreateFlags{}, .imageType = vk::ImageType::e2D,
                           .format = vk::Format(format), .extent = {W, H, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = vk::SampleCountFlagBits::e1,
                           .usage = usage | vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eTransferDst});
    p.view = headless::Vk(d.device.createImageView({.image = p.image, .viewType = vk::ImageViewType::e2D, .format = vk::Format(view_format),
                                                    .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}}));
    d.Run([&](vk::CommandBuffer cb) { headless::Device::ToGeneral(cb, p.image, {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}); });
    return p;
}
} // namespace display_gpu
