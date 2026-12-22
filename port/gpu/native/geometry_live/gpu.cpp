// SPDX-License-Identifier: GPL-2.0-or-later
#include "render_core/empty_gpu.h"
#include "geometry_live/gpu.h"
#include <algorithm>

namespace geometry::live {
namespace {
/// The recompiler's push constants (shadps4/shader_recompiler/resource.h PushData): where the viewport is; the rest stays zero for these programs
struct Push { std::array<float, 4> transform{}; std::array<u32, 28> rest{}; };
static_assert(sizeof(Push) == 128);
constexpr auto Stages = vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment;
} // namespace
Gpu::~Gpu() {
    for (auto& [n, p] : programs_) device_.destroyPipeline(p.pipeline), device_.destroyPipelineLayout(p.layout), device_.destroyDescriptorSetLayout(p.set);
}
const char* Gpu::Make(vk::Device device, bool subgroup64) {
    device_ = device, subgroup64_ = subgroup64;
    return nullptr;
}
const char* Gpu::AddProgram(u32 number, const ProgramCode& c) {
    if (Has(number)) return nullptr;
    Made m{.buffers = c.buffers, .images = c.images, .samplers = c.samplers};
    std::vector<vk::DescriptorSetLayoutBinding> slots;
    for (const u32 stage : {1u, 0u}) {
        const auto flag = stage == 0 ? vk::ShaderStageFlagBits::eVertex : vk::ShaderStageFlagBits::eFragment;
        const auto add = [&](u32 n, vk::DescriptorType type) { for (u32 i = 0; i < n; ++i) slots.push_back({static_cast<u32>(slots.size()), type, 1, flag}); };
        add(c.buffers[stage], vk::DescriptorType::eStorageBuffer), add(c.images[stage], vk::DescriptorType::eSampledImage), add(c.samplers[stage], vk::DescriptorType::eSampler);
    }
    const auto set = device_.createDescriptorSetLayout({.flags = (c.sorted_colour || c.leading_colour) ? vk::DescriptorSetLayoutCreateFlags{} : vk::DescriptorSetLayoutCreateFlags{vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR}, .bindingCount = static_cast<u32>(slots.size()), .pBindings = slots.data()});
    if (set.result != vk::Result::eSuccess) return "a descriptor set layout";
    m.set = set.value;
    const vk::PushConstantRange push{.stageFlags = Stages, .size = sizeof(Push)};
    const auto layout = device_.createPipelineLayout({.setLayoutCount = 1, .pSetLayouts = &m.set, .pushConstantRangeCount = 1, .pPushConstantRanges = &push});
    if (layout.result != vk::Result::eSuccess) return device_.destroyDescriptorSetLayout(m.set), "a pipeline layout";
    m.layout = layout.value;
    const vk::PipelineShaderStageRequiredSubgroupSizeCreateInfo wide{.requiredSubgroupSize = 64};
    std::array<vk::ShaderModuleCreateInfo, 2> modules{vk::ShaderModuleCreateInfo{.codeSize = c.vertex.size() * 4, .pCode = c.vertex.data()}, vk::ShaderModuleCreateInfo{.codeSize = c.pixel.size() * 4, .pCode = c.pixel.data()}};
    std::array<vk::PipelineShaderStageCreateInfo, 2> stages;
    std::array<vk::ShaderModule, 2> made;
    const u32 count = c.pixel.empty() ? 1 : 2;
    for (u32 i = 0; i < count; ++i) {
        made[i] = device_.createShaderModule(modules[i]).value;
        stages[i] = {.pNext = subgroup64_ ? &wide : nullptr, .stage = i == 0 ? vk::ShaderStageFlagBits::eVertex : vk::ShaderStageFlagBits::eFragment, .module = made[i], .pName = "main"};
    }
    // 69e47a1d uses one interleaved model stream. All other supported
    // forward programs pull their attributes through storage buffers.
    const vk::VertexInputBindingDescription binding{0,32,vk::VertexInputRate::eVertex};
    const vk::VertexInputAttributeDescription attrs[]{
        {0,0,vk::Format(106),0},{1,0,vk::Format(38),12},
        {2,0,vk::Format(38),20},{3,0,vk::Format(103),24}};
    vk::PipelineVertexInputStateCreateInfo vertex{};
    if(c.packed_vertices) {
        vertex.vertexBindingDescriptionCount=1;
        vertex.pVertexBindingDescriptions=&binding;
        vertex.vertexAttributeDescriptionCount=4;
        vertex.pVertexAttributeDescriptions=attrs;
    }
    const vk::PipelineInputAssemblyStateCreateInfo assembly{.topology = vk::PrimitiveTopology::eTriangleList};
    const vk::PipelineViewportDepthClipControlCreateInfoEXT control{.negativeOneToOne = c.negative_one_to_one};
    const vk::PipelineViewportStateCreateInfo viewport{.pNext = &control};
    const vk::PipelineRasterizationDepthClipStateCreateInfoEXT clip{.depthClipEnable = c.depth_clip};
    const vk::PipelineRasterizationProvokingVertexStateCreateInfoEXT provoking{.pNext = &clip, .provokingVertexMode = c.provoking_first ? vk::ProvokingVertexModeEXT::eFirstVertex : vk::ProvokingVertexModeEXT::eLastVertex};
    const vk::PipelineRasterizationStateCreateInfo raster{.pNext = &provoking, .depthClampEnable = c.depth_clamp, .lineWidth = 1.f};
    const vk::PipelineMultisampleStateCreateInfo samples{.rasterizationSamples = vk::SampleCountFlagBits::e1};
    const vk::PipelineDepthStencilStateCreateInfo depth{};
    using W = vk::ColorComponentFlagBits;
    std::vector<vk::PipelineColorBlendAttachmentState> blend(c.colour_formats.size(), {.colorWriteMask = W::eR | W::eG | W::eB | W::eA});
    if (c.sorted_colour && blend.size()==6) {
        blend[0].blendEnable=true;
        blend[0].srcColorBlendFactor=vk::BlendFactor::eSrcAlpha;
        blend[0].dstColorBlendFactor=vk::BlendFactor::eOneMinusSrcAlpha;
        blend[0].srcAlphaBlendFactor=vk::BlendFactor::eOne;
    }
    const vk::PipelineColorBlendStateCreateInfo colour{.attachmentCount = static_cast<u32>(blend.size()), .pAttachments = blend.data()};
    using D = vk::DynamicState;
    const std::array dynamic{D::eViewportWithCount, D::eScissorWithCount, D::eDepthTestEnable, D::eDepthWriteEnable, D::eDepthCompareOp, D::eStencilTestEnable, D::eStencilReference, D::eStencilCompareMask, D::eStencilWriteMask, D::eStencilOp, D::eCullMode, D::eFrontFace};
    const vk::PipelineDynamicStateCreateInfo dyn{.dynamicStateCount = dynamic.size(), .pDynamicStates = dynamic.data()};
    std::vector<vk::Format> formats;
    for (const u32 f : c.colour_formats) formats.push_back(static_cast<vk::Format>(f));
    const vk::PipelineRenderingCreateInfo rendering{.colorAttachmentCount = static_cast<u32>(formats.size()), .pColorAttachmentFormats = formats.data(), .depthAttachmentFormat = static_cast<vk::Format>(c.depth_format), .stencilAttachmentFormat = static_cast<vk::Format>(c.depth_format)};
    const auto pipeline = device_.createGraphicsPipeline({}, {.pNext = &rendering, .stageCount = count, .pStages = stages.data(), .pVertexInputState = &vertex, .pInputAssemblyState = &assembly, .pViewportState = &viewport, .pRasterizationState = &raster,
                                                              .pMultisampleState = &samples, .pDepthStencilState = &depth, .pColorBlendState = &colour, .pDynamicState = &dyn, .layout = m.layout});
    for (u32 i = 0; i < count; ++i) device_.destroyShaderModule(made[i]);
    if (pipeline.result != vk::Result::eSuccess) return device_.destroyPipelineLayout(m.layout), device_.destroyDescriptorSetLayout(m.set), "a pipeline";
    m.pipeline = pipeline.value;
    const std::scoped_lock lock{m_};
    programs_.emplace(number, m);
    return nullptr;
}
bool Gpu::Resolves(const ScheduleData& s, const Bindings& b, std::string& why) const {
    const std::shared_lock lock{m_};
    const auto refuse = [&](const char* w) { return why = w, false; };
    for (const Use& u : s.uses) {
        const bool image = u.stage == Stage::Pixel || u.stage == Stage::DepthTarget || u.stage == Stage::ColorTarget;
        if (image ? !b.image(u.resource) : !b.buffer(u.resource)) return refuse(image ? "an image is not there" : "a buffer is not there");
    }
    for (const Packet& p : s.pass.packets) {
        const auto it = programs_.find(p.program);
        if (it == programs_.end()) return refuse("a program is not there");
        const Made& m = it->second;
        if (p.buffer_count != m.buffers[0] + m.buffers[1] || p.image_count != m.images[0] + m.images[1] || p.sampler_count != m.samplers[0] + m.samplers[1]) return refuse("a packet that does not fit its program");
        for (u32 i = 0; i < p.sampler_count; ++i) if (!b.sampler(s.pass.samplers[p.samplers_at + i])) return refuse("a sampler is not there");
    }
    return true;
}
u32 Gpu::Encode(vk::CommandBuffer cb, std::span<const Command> unit, const Bindings& b) const {
    const std::shared_lock lock{m_};
    u32 left_out = 0, draw = 0;
    const render::runs::Visible* visible = b.visible;
    if (visible != nullptr) {
        const auto draws = std::count_if(unit.begin(), unit.end(), [](const Command& c) { return std::holds_alternative<cmd::Draw>(c) || std::holds_alternative<cmd::DrawIndirect>(c); });
        if (static_cast<std::size_t>(draws) != visible->Draws() || visible->at.size() != visible->Draws() + 1) visible = nullptr;
    }
    const Made* program = nullptr;
    u32 number = 0;
    const cmd::Buffers* buffers = nullptr;
    const cmd::Images* images = nullptr;
    Push push{};
    bool dirty = true, whole = true, indexed = false;
    std::vector<vk::DescriptorBufferInfo> buffer_info;
    std::vector<vk::DescriptorImageInfo> image_info;
    std::vector<vk::WriteDescriptorSet> writes;
    const auto flush = [&] {
        if (program == nullptr || buffers == nullptr || images == nullptr) return false;
        if (!dirty) return whole;
        dirty = false, whole = true;
        buffer_info.clear(), image_info.clear(), writes.clear();
        buffer_info.reserve(buffers->bound.size()), image_info.reserve(images->views.size() + images->samplers.size());
        u32 binding = 0;
        const auto write = [&](vk::DescriptorType type) -> vk::WriteDescriptorSet& { return writes.emplace_back(vk::WriteDescriptorSet{.dstBinding = binding++, .descriptorCount = 1, .descriptorType = type}); };
        for (const u32 stage : {1u, 0u}) { // (the packet's tables: vertex first; the set: pixel first)
            const auto at = [&](const std::array<u32, 2>& n) { return stage == 0 ? 0u : n[0]; };
            for (u32 i = 0; i < program->buffers[stage]; ++i) {
                const Bound& x = buffers->bound[at(program->buffers) + i];
                vk::DescriptorBufferInfo info{.buffer = nullptr, .offset = 0, .range = VK_WHOLE_SIZE}; // (reads nothing but zeros)
                if (x.from != Bound::From::Nothing) {
                    const auto r = x.from == Bound::From::Block ? std::optional{b.block(x.block)} : b.buffer(x.resource);
                    if (r && r->buffer) info = {r->buffer, r->offset, r->bytes};
                    else whole = false;
                }
                buffer_info.push_back(info), write(vk::DescriptorType::eStorageBuffer).pBufferInfo = &buffer_info.back();
            }
            for (u32 i = 0; i < program->images[stage]; ++i) {
                const auto r = b.image(images->views[at(program->images) + i]);
                whole = whole && r && r->view;
                image_info.push_back({.imageView = r ? r->view : vk::ImageView{}, .imageLayout = r ? r->layout : vk::ImageLayout::eGeneral}), write(vk::DescriptorType::eSampledImage).pImageInfo = &image_info.back();
            }
            for (u32 i = 0; i < program->samplers[stage]; ++i) {
                const vk::Sampler r = b.sampler(images->samplers[at(program->samplers) + i]);
                whole = whole && r;
                image_info.push_back({.sampler = r}), write(vk::DescriptorType::eSampler).pImageInfo = &image_info.back();
            }
        }
        if (whole) cb.pushDescriptorSetKHR(vk::PipelineBindPoint::eGraphics, program->layout, 0, writes), cb.pushConstants(program->layout, Stages, 0, sizeof push, &push);
        return whole;
    };
    for (const Command& c : unit) {
        if (const auto* x = std::get_if<cmd::Begin>(&c)) {
            const auto depth = b.image(x->depth);
            if (!depth) return ~0u;
            std::vector<vk::RenderingAttachmentInfo> colour;
            if (x->colour[0].valid()) for (const Key& k : x->colour) {
                const auto i = b.image(k);
                if (!i) return ~0u;
                colour.push_back({.imageView = i->view, .imageLayout = i->layout, .loadOp = vk::AttachmentLoadOp::eLoad, .storeOp = vk::AttachmentStoreOp::eStore});
            }
            const vk::RenderingAttachmentInfo d{.imageView = depth->view, .imageLayout = depth->layout, .loadOp = vk::AttachmentLoadOp::eLoad, .storeOp = vk::AttachmentStoreOp::eStore};
            const float w = static_cast<float>(x->width), h = static_cast<float>(x->height);
            const vk::Rect2D area{{0, 0}, {x->width, x->height}};
            cb.beginRendering({.renderArea = area, .layerCount = 1, .colorAttachmentCount = static_cast<u32>(colour.size()), .pColorAttachments = colour.data(), .pDepthAttachment = &d, .pStencilAttachment = &d});
            cb.setViewportWithCount(vk::Viewport{b.shift[0], h + b.shift[1], w, -h, 0.f, 1.f}), cb.setScissorWithCount(area); // (the engine's clip space is y up)
            push.transform = {w / 2, h / 2, w / 2, -h / 2};
            cb.setDepthTestEnable(true), cb.setDepthWriteEnable(true), cb.setDepthCompareOp(vk::CompareOp::eLessOrEqual), cb.setStencilTestEnable(true), cb.setFrontFace(vk::FrontFace::eClockwise);
            cb.setStencilOp(vk::StencilFaceFlagBits::eFrontAndBack, vk::StencilOp::eKeep, vk::StencilOp::eReplace, vk::StencilOp::eKeep, vk::CompareOp::eAlways);
            cb.setStencilCompareMask(vk::StencilFaceFlagBits::eFrontAndBack, 0xff);
        } else if (const auto* x = std::get_if<cmd::Program>(&c)) {
            const auto it = programs_.find(x->program);
            program = it != programs_.end() ? &it->second : nullptr, number = x->program;
            if (program != nullptr) cb.bindPipeline(vk::PipelineBindPoint::eGraphics, program->pipeline);
            buffers = nullptr, images = nullptr, dirty = true;
        } else if (const auto* x = std::get_if<cmd::Raster>(&c)) {
            cb.setCullMode(x->state.cull == Cull::Back ? vk::CullModeFlagBits::eBack : vk::CullModeFlagBits::eNone);
            cb.setStencilReference(vk::StencilFaceFlagBits::eFrontAndBack, x->state.stencil_reference), cb.setStencilWriteMask(vk::StencilFaceFlagBits::eFrontAndBack, x->state.stencil_write);
        } else if (const auto* x = std::get_if<cmd::Buffers>(&c)) buffers = x, dirty = true;
        else if (const auto* x = std::get_if<cmd::Images>(&c)) images = x, dirty = true;
        else if (const auto* x = std::get_if<cmd::Indices>(&c)) {
            const auto i = b.buffer(x->buffer);
            indexed = i && i->buffer;
            if (indexed) cb.bindIndexBuffer(i->buffer, i->offset, vk::IndexType::eUint16);
        } else if (const auto* x = std::get_if<cmd::Draw>(&c)) {
            const u32 n = draw++;
            if (visible != nullptr && visible->whole[n] == 0 && visible->at[n] == visible->at[n + 1]) continue; // (nothing of it is in the view)
            if (flush() && indexed) {
                if (render::NoDraws()) {}
                else if (visible == nullptr || visible->whole[n] != 0) cb.drawIndexed(x->count, 1, x->first, 0, 0);
                else for (u32 i = visible->at[n]; i < visible->at[n + 1]; ++i) cb.drawIndexed(visible->ranges[i].count, 1, visible->ranges[i].first, 0, 0);
            } else ++left_out;
            if (b.behind_draw) b.behind_draw(cb, number, x->count);
        } else if (const auto* x = std::get_if<cmd::DrawIndirect>(&c)) {
            ++draw;
            const auto a = b.buffer(x->args);
            if (a && a->buffer && flush() && indexed) { if (!render::NoDraws() && !render::NoGroups(false)) cb.drawIndexedIndirect(a->buffer, a->offset + x->offset, 1, IndirectBytes); }
            else ++left_out;
            if (b.behind_draw) b.behind_draw(cb, number, 0);
        } else if (std::holds_alternative<cmd::End>(c)) cb.endRendering();
    }
    return left_out;
}
} // namespace geometry::live
