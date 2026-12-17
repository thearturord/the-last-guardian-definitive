// SPDX-License-Identifier: GPL-2.0-or-later
// The plans recorded as real commands on two queues of a real device, under Khronos' synchronization validation: every use is done by a command of its own stage (a dispatch, a draw, an
// index or indirect read, a target). No message may come; with one barrier or one wait taken out, one has to. Offline, nothing of the game.
#include "render_gpu/plan_barriers.h"
#include <cstring>
#include <functional>
#include "../plan_cases.h"
#include "programs.h" // (made by khronos.sh)
namespace {
using namespace cases;
template <class T> T Vk(vk::ResultValue<T> r) { if (r.result != vk::Result::eSuccess) std::printf("FAIL vulkan: %s\n", vk::to_string(r.result).c_str()), std::exit(1); return std::move(r.value); }
void Vk(vk::Result r) { if (r != vk::Result::eSuccess) std::printf("FAIL vulkan: %s\n", vk::to_string(r).c_str()), std::exit(1); }
constexpr vk::Format Color = vk::Format::eR16G16B16A16Sfloat, Depth = vk::Format::eD32Sfloat;
struct Gpu {
    vk::Instance instance;
    vk::PhysicalDevice gpu;
    vk::Device device;
    std::array<u32, 2> family{};
    std::array<vk::Queue, 2> queue;
    std::array<vk::CommandPool, 2> pool;
    vk::DescriptorSetLayout set;
    vk::PipelineLayout layout;
    vk::Sampler sampler;
    std::map<std::string, vk::Pipeline> pipelines;
    u32 hazards{}, others{};
    bool show{true};
    static VKAPI_ATTR vk::Bool32 VKAPI_CALL Message(vk::DebugUtilsMessageSeverityFlagBitsEXT, vk::DebugUtilsMessageTypeFlagsEXT, const vk::DebugUtilsMessengerCallbackDataEXT* d, void* self) {
        auto& g = *static_cast<Gpu*>(self);
        const bool hazard = d->pMessageIdName != nullptr && std::strstr(d->pMessageIdName, "SYNC-HAZARD") != nullptr;
        if ((hazard ? ++g.hazards : ++g.others) <= 3 && g.show) std::printf("%s\n", std::string(d->pMessage).substr(0, 600).c_str());
        return VK_FALSE;
    }
    vk::ShaderModule Module(std::span<const u32> code) { return Vk(device.createShaderModule({.codeSize = code.size_bytes(), .pCode = code.data()})); }
    void Open() {
        static vk::detail::DynamicLoader loader;
        VULKAN_HPP_DEFAULT_DISPATCHER.init(loader.getProcAddress<PFN_vkGetInstanceProcAddr>("vkGetInstanceProcAddr"));
        const vk::ApplicationInfo app{.apiVersion = VK_API_VERSION_1_3};
        const char* layer = "VK_LAYER_KHRONOS_validation";
        const std::array<const char*, 2> ext{"VK_EXT_debug_utils", "VK_EXT_layer_settings"};
        const VkBool32 yes = VK_TRUE, no = VK_FALSE;
        const std::array<vk::LayerSettingEXT, 4> settings{{{layer, "validate_sync", vk::LayerSettingTypeEXT::eBool32, 1, &yes}, {layer, "syncval_shader_accesses_heuristic", vk::LayerSettingTypeEXT::eBool32, 1, &yes},
                                                            {layer, "syncval_full_validation", vk::LayerSettingTypeEXT::eBool32, 1, &yes}, {layer, "enable_message_limit", vk::LayerSettingTypeEXT::eBool32, 1, &no}}};
        const vk::LayerSettingsCreateInfoEXT more{.settingCount = static_cast<u32>(settings.size()), .pSettings = settings.data()};
        instance = Vk(vk::createInstance({.pNext = &more, .pApplicationInfo = &app, .enabledLayerCount = 1, .ppEnabledLayerNames = &layer, .enabledExtensionCount = 2, .ppEnabledExtensionNames = ext.data()}));
        VULKAN_HPP_DEFAULT_DISPATCHER.init(instance);
        using Sev = vk::DebugUtilsMessageSeverityFlagBitsEXT;
        (void)Vk(instance.createDebugUtilsMessengerEXT({.messageSeverity = Sev::eError | Sev::eWarning, .messageType = vk::DebugUtilsMessageTypeFlagBitsEXT::eValidation, .pfnUserCallback = Message, .pUserData = this}));
        for (const auto& g : Vk(instance.enumeratePhysicalDevices())) {
            const auto families = g.getQueueFamilyProperties();
            for (u32 i = 0; i < families.size() && !gpu; ++i) if ((families[i].queueFlags & vk::QueueFlagBits::eCompute) && !(families[i].queueFlags & vk::QueueFlagBits::eGraphics)) gpu = g, family = {0, i};
        }
        if (!gpu) std::puts("no device with a second compute queue here: not run"), std::exit(2);
        std::printf("device: %s, queue families %u and %u\n", gpu.getProperties().deviceName.data(), family[0], family[1]);
        const float one = 1;
        std::array<vk::DeviceQueueCreateInfo, 2> q;
        for (u32 i = 0; i < 2; ++i) q[i] = {.queueFamilyIndex = family[i], .queueCount = 1, .pQueuePriorities = &one};
        const char* push = VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME;
        vk::PhysicalDeviceVulkan13Features v13{.shaderDemoteToHelperInvocation = true, .synchronization2 = true, .dynamicRendering = true, .maintenance4 = true};
        vk::PhysicalDeviceFeatures2 f{.pNext = &v13, .features = {.multiDrawIndirect = true, .vertexPipelineStoresAndAtomics = true, .fragmentStoresAndAtomics = true}};
        device = Vk(gpu.createDevice({.pNext = &f, .queueCreateInfoCount = 2, .pQueueCreateInfos = q.data(), .enabledExtensionCount = 1, .ppEnabledExtensionNames = &push}));
        VULKAN_HPP_DEFAULT_DISPATCHER.init(device);
        for (u32 i = 0; i < 2; ++i) queue[i] = device.getQueue(family[i], 0), pool[i] = Vk(device.createCommandPool({.queueFamilyIndex = family[i]}));
        sampler = Vk(device.createSampler({.maxLod = 16.f}));
        const auto every = vk::ShaderStageFlagBits::eCompute | vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment;
        const std::array<vk::DescriptorSetLayoutBinding, 3> b{{{0, vk::DescriptorType::eStorageBuffer, 1, every}, {1, vk::DescriptorType::eCombinedImageSampler, 1, every}, {2, vk::DescriptorType::eStorageImage, 1, every}}};
        set = Vk(device.createDescriptorSetLayout({.flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR, .bindingCount = 3, .pBindings = b.data()}));
        layout = Vk(device.createPipelineLayout({.setLayoutCount = 1, .pSetLayouts = &set}));
        const auto compute = [&](const char* name, std::span<const u32> code) {
            pipelines[name] = Vk(device.createComputePipeline({}, vk::ComputePipelineCreateInfo{.stage = {.stage = vk::ShaderStageFlagBits::eCompute, .module = Module(code), .pName = "main"}, .layout = layout}));
        };
        compute("none", none_comp), compute("buffer read", bufr_comp), compute("buffer write", bufw_comp), compute("buffer onto", bufo_comp), compute("image read", imgr_comp), compute("image write", imgw_comp), compute("image onto", imgo_comp);
        const auto draw = [&](const char* name, std::span<const u32> v, std::span<const u32> p, vk::Format color, vk::Format depth, bool depth_write, bool blend) {
            const std::array<vk::PipelineShaderStageCreateInfo, 2> stages{{{.stage = vk::ShaderStageFlagBits::eVertex, .module = Module(v), .pName = "main"}, {.stage = vk::ShaderStageFlagBits::eFragment, .module = Module(p), .pName = "main"}}};
            const vk::PipelineVertexInputStateCreateInfo in;
            const vk::PipelineInputAssemblyStateCreateInfo ia{.topology = vk::PrimitiveTopology::eTriangleList};
            const vk::PipelineViewportStateCreateInfo vp{.viewportCount = 1, .scissorCount = 1};
            const vk::PipelineRasterizationStateCreateInfo rs{.lineWidth = 1.f};
            const vk::PipelineMultisampleStateCreateInfo ms;
            const vk::PipelineDepthStencilStateCreateInfo ds{.depthTestEnable = depth != vk::Format::eUndefined, .depthWriteEnable = depth_write, .depthCompareOp = vk::CompareOp::eAlways};
            const vk::PipelineColorBlendAttachmentState at{.blendEnable = blend, .srcColorBlendFactor = vk::BlendFactor::eOne, .dstColorBlendFactor = vk::BlendFactor::eOne, .srcAlphaBlendFactor = vk::BlendFactor::eOne, .dstAlphaBlendFactor = vk::BlendFactor::eOne,
                                                           .colorWriteMask = vk::FlagTraits<vk::ColorComponentFlagBits>::allFlags};
            const u32 colors = color != vk::Format::eUndefined ? 1 : 0;
            const vk::PipelineColorBlendStateCreateInfo cb{.attachmentCount = colors, .pAttachments = &at};
            const std::array<vk::DynamicState, 2> dyn{vk::DynamicState::eViewport, vk::DynamicState::eScissor};
            const vk::PipelineDynamicStateCreateInfo dy{.dynamicStateCount = 2, .pDynamicStates = dyn.data()};
            const vk::PipelineRenderingCreateInfo r{.colorAttachmentCount = colors, .pColorAttachmentFormats = &color, .depthAttachmentFormat = depth};
            pipelines[name] = Vk(device.createGraphicsPipeline({}, vk::GraphicsPipelineCreateInfo{.pNext = &r, .stageCount = 2, .pStages = stages.data(), .pVertexInputState = &in, .pInputAssemblyState = &ia, .pViewportState = &vp, .pRasterizationState = &rs,
                                                                                                  .pMultisampleState = &ms, .pDepthStencilState = &ds, .pColorBlendState = &cb, .pDynamicState = &dy, .layout = layout}));
        };
        constexpr auto No = vk::Format::eUndefined;
        draw("draw", plain_vert, none_frag, No, No, false, false), draw("vertex buffer", bufr_vert, none_frag, No, No, false, false), draw("pixel buffer", plain_vert, bufr_frag, No, No, false, false), draw("pixel image", plain_vert, imgr_frag, No, No, false, false);
        draw("color", plain_vert, color_frag, Color, No, false, false), draw("blend", plain_vert, color_frag, Color, No, false, true), draw("depth write", plain_vert, none_frag, No, Depth, true, false), draw("depth read", plain_vert, none_frag, No, Depth, false, false);
    }
    u32 Memory(u32 bits) {
        const auto m = gpu.getMemoryProperties();
        for (u32 i = 0; i < m.memoryTypeCount; ++i) if ((bits >> i & 1) != 0 && (m.memoryTypes[i].propertyFlags & vk::MemoryPropertyFlagBits::eDeviceLocal)) return i;
        return 0;
    }
};
struct World {
    Gpu& g;
    const Case& f;
    std::vector<render::gpu::Home> homes;
    std::map<u64, vk::DeviceMemory> memory;
    std::vector<vk::ImageView> views;
    std::vector<vk::Semaphore> semaphores;
    std::vector<std::pair<std::size_t, vk::CommandBuffer>> commands;
    World(Gpu& gpu, const Case& c) : g(gpu), f(c) {
        const auto share = [&](auto& ci) { ci.sharingMode = vk::SharingMode::eConcurrent, ci.queueFamilyIndexCount = 2, ci.pQueueFamilyIndices = g.family.data(); };
        for (const Thing& t : f.things) {
            render::gpu::Home h;
            if (t.image) {
                const auto use = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst | (t.depth ? vk::ImageUsageFlags{vk::ImageUsageFlagBits::eDepthStencilAttachment} : vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eStorage);
                vk::ImageCreateInfo ci{.imageType = vk::ImageType::e2D, .format = t.depth ? Depth : Color, .extent = {16, 16, 1}, .mipLevels = t.mips, .arrayLayers = t.layers, .samples = vk::SampleCountFlagBits::e1, .usage = use};
                share(ci), h.image = Vk(g.device.createImage(ci)), h.aspect = t.depth ? vk::ImageAspectFlagBits::eDepth : vk::ImageAspectFlagBits::eColor;
                const auto r = g.device.getImageMemoryRequirements(h.image);
                const auto m = memory[t.allocation] = Vk(g.device.allocateMemory({.allocationSize = r.size, .memoryTypeIndex = g.Memory(r.memoryTypeBits)}));
                Vk(g.device.bindImageMemory(h.image, m, 0));
            } else {
                using U = vk::BufferUsageFlagBits;
                vk::BufferCreateInfo ci{.size = t.units * Unit, .usage = U::eStorageBuffer | U::eIndexBuffer | U::eIndirectBuffer | U::eTransferDst};
                share(ci), h.buffer = Vk(g.device.createBuffer(ci));
                const auto r = g.device.getBufferMemoryRequirements(h.buffer);
                auto& m = memory[t.allocation]; // (windows over one piece of memory)
                if (!m) m = Vk(g.device.allocateMemory({.allocationSize = 64 * Unit, .memoryTypeIndex = g.Memory(r.memoryTypeBits)}));
                Vk(g.device.bindBufferMemory(h.buffer, m, t.base * Unit));
            }
            homes.push_back(h);
        }
        const auto cb = Begin(0); // everything zero: an indirect read asks for nothing
        for (std::size_t i = 0; i < homes.size(); ++i) {
            if (homes[i].buffer) { cb.fillBuffer(homes[i].buffer, 0, VK_WHOLE_SIZE, 0), Everything(cb); continue; }
            const vk::ImageSubresourceRange all{homes[i].aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
            const vk::ImageMemoryBarrier2 b{.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands, .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands, .dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite, .newLayout = vk::ImageLayout::eGeneral, .image = homes[i].image, .subresourceRange = all};
            cb.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &b});
            if (f.things[i].depth) cb.clearDepthStencilImage(homes[i].image, vk::ImageLayout::eGeneral, vk::ClearDepthStencilValue{}, all);
            else cb.clearColorImage(homes[i].image, vk::ImageLayout::eGeneral, vk::ClearColorValue{}, all);
        }
        Everything(cb), Submit(0, cb, {}, {});
        Vk(g.device.waitIdle());
    }
    ~World() {
        Vk(g.device.waitIdle());
        for (const auto v : views) g.device.destroyImageView(v);
        for (const auto s : semaphores) g.device.destroySemaphore(s);
        for (const auto& h : homes) { if (h.image) g.device.destroyImage(h.image); if (h.buffer) g.device.destroyBuffer(h.buffer); }
        for (const auto& [a, m] : memory) g.device.freeMemory(m);
        for (const auto& [l, c] : commands) g.device.freeCommandBuffers(g.pool[l], c);
    }
    static void Everything(vk::CommandBuffer cb) {
        const auto rw = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite;
        const vk::MemoryBarrier2 b{.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands, .srcAccessMask = rw, .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands, .dstAccessMask = rw};
        cb.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &b});
    }
    vk::CommandBuffer Begin(std::size_t lane) {
        const auto cb = Vk(g.device.allocateCommandBuffers({.commandPool = g.pool[lane], .level = vk::CommandBufferLevel::ePrimary, .commandBufferCount = 1}))[0];
        commands.emplace_back(lane, cb);
        Vk(cb.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit}));
        return cb;
    }
    void Submit(std::size_t lane, vk::CommandBuffer cb, vk::Semaphore wait, vk::Semaphore signal) {
        Vk(cb.end());
        const vk::CommandBufferSubmitInfo c{.commandBuffer = cb};
        const vk::SemaphoreSubmitInfo w{.semaphore = wait, .stageMask = vk::PipelineStageFlagBits2::eAllCommands}, s{.semaphore = signal, .stageMask = vk::PipelineStageFlagBits2::eAllCommands};
        Vk(g.queue[lane].submit2(vk::SubmitInfo2{.waitSemaphoreInfoCount = wait ? 1u : 0u, .pWaitSemaphoreInfos = &w, .commandBufferInfoCount = 1, .pCommandBufferInfos = &c, .signalSemaphoreInfoCount = signal ? 1u : 0u, .pSignalSemaphoreInfos = &s}));
    }
    vk::ImageView View(const Thing& t, const Part& p, bool one) {
        views.push_back(Vk(g.device.createImageView({.image = homes[t.key.index - 1].image, .viewType = one ? vk::ImageViewType::e2D : vk::ImageViewType::e2DArray, .format = t.depth ? Depth : Color,
                                                     .subresourceRange = {homes[t.key.index - 1].aspect, p.mip, p.mip_end - p.mip, p.layer, p.layer_end - p.layer}})));
        return views.back();
    }
    void Bind(vk::CommandBuffer cb, bool compute, const char* pipeline) { cb.bindPipeline(compute ? vk::PipelineBindPoint::eCompute : vk::PipelineBindPoint::eGraphics, g.pipelines.at(pipeline)); }
    void Give(vk::CommandBuffer cb, bool compute, const Thing& t, const Part& p, bool storage) {
        const vk::DescriptorBufferInfo b{homes[t.key.index - 1].buffer, p.begin, t.image ? 1 : p.end - p.begin};
        const vk::DescriptorImageInfo i{.sampler = storage ? vk::Sampler{} : g.sampler, .imageView = t.image ? View(t, p, false) : vk::ImageView{}, .imageLayout = vk::ImageLayout::eGeneral};
        const vk::WriteDescriptorSet w{.dstBinding = t.image ? (storage ? 2u : 1u) : 0u, .descriptorCount = 1, .descriptorType = t.image ? (storage ? vk::DescriptorType::eStorageImage : vk::DescriptorType::eCombinedImageSampler) : vk::DescriptorType::eStorageBuffer, .pImageInfo = &i, .pBufferInfo = &b};
        cb.pushDescriptorSetKHR(compute ? vk::PipelineBindPoint::eCompute : vk::PipelineBindPoint::eGraphics, g.layout, 0, w);
    }
    void Draw(vk::CommandBuffer cb, const char* pipeline, const std::function<void()>& what, const vk::RenderingAttachmentInfo* color = nullptr, const vk::RenderingAttachmentInfo* depth = nullptr, u32 size = 16) {
        cb.beginRendering({.renderArea = {{0, 0}, {size, size}}, .layerCount = 1, .colorAttachmentCount = color != nullptr ? 1u : 0u, .pColorAttachments = color, .pDepthAttachment = depth});
        Bind(cb, false, pipeline);
        cb.setViewport(0, vk::Viewport{0, 0, static_cast<float>(size), static_cast<float>(size), 0, 1}), cb.setScissor(0, vk::Rect2D{{0, 0}, {size, size}});
        what(), cb.endRendering();
    }
    void Do(vk::CommandBuffer cb, const PassUse& u, bool compute_pass) {
        const Thing& t = f.Of(u.resource);
        const Part p = Both(f, u.resource, u.part, {});
        const vk::Buffer buffer = homes[u.resource.index - 1].buffer;
        const auto triangle = [&] { cb.draw(3, 1, 0, 0); };
        switch (u.stage) {
        case Stage::Compute:
            if (!t.image) { Bind(cb, true, !u.write ? "buffer read" : u.keeps ? "buffer onto" : "buffer write"), Give(cb, true, t, p, false), cb.dispatch(1, 1, 1); break; }
            if (!u.write) { Bind(cb, true, "image read"), Give(cb, true, t, p, false), cb.dispatch(1, 1, 1); break; }
            for (u32 m = p.mip; m < p.mip_end; ++m) { Part one = p; one.mip = m, one.mip_end = m + 1; Bind(cb, true, u.keeps ? "image onto" : "image write"), Give(cb, true, t, one, true), cb.dispatch(1, 1, 1); }
            break;
        case Stage::Indirect:
            if (compute_pass) { Bind(cb, true, "none"); for (u64 at = p.begin; at < p.end; at += 64) cb.dispatchIndirect(buffer, at); }
            else Draw(cb, "draw", [&] { cb.drawIndirect(buffer, p.begin, static_cast<u32>((p.end - p.begin) / 16), 16); });
            break;
        case Stage::Index: Draw(cb, "draw", [&] { cb.bindIndexBuffer(buffer, 0, vk::IndexType::eUint32), cb.drawIndexed(static_cast<u32>((p.end - p.begin) / 4), 1, static_cast<u32>(p.begin / 4), 0, 0); }); break;
        case Stage::Vertex: Draw(cb, "vertex buffer", [&] { Give(cb, false, t, p, false), triangle(); }); break;
        case Stage::Pixel: Draw(cb, t.image ? "pixel image" : "pixel buffer", [&] { Give(cb, false, t, p, false), triangle(); }); break;
        case Stage::ColorTarget: case Stage::DepthTarget:
            for (u32 m = p.mip; m < p.mip_end; ++m) for (u32 l = p.layer; l < p.layer_end; ++l) {
                const vk::RenderingAttachmentInfo a{.imageView = View(t, {.mip = m, .mip_end = m + 1, .layer = l, .layer_end = l + 1}, true), .imageLayout = vk::ImageLayout::eGeneral, .loadOp = u.write && !u.keeps ? vk::AttachmentLoadOp::eClear : vk::AttachmentLoadOp::eLoad,
                                                    .storeOp = u.write ? vk::AttachmentStoreOp::eStore : vk::AttachmentStoreOp::eNone};
                if (t.depth) Draw(cb, u.write ? "depth write" : "depth read", triangle, nullptr, &a, 16 >> m);
                else Draw(cb, u.keeps ? "blend" : "color", triangle, &a, nullptr, 16 >> m);
            }
            break;
        default: break;
        }
    }
    void Run(const FramePlan& plan) {
        std::array<vk::CommandBuffer, 2> open{};
        std::array<vk::Semaphore, 2> wait{};
        std::map<u32, vk::Semaphore> signals;
        for (u32 s = 0; s < plan.steps.size(); ++s) {
            const PlanStep& step = plan.steps[s];
            const std::size_t l = static_cast<std::size_t>(step.lane);
            for (const u32 w : step.waits) {
                if (open[l]) Submit(l, open[l], std::exchange(wait[l], nullptr), {}), open[l] = nullptr;
                wait[l] = signals.at(w);
            }
            if (!open[l]) open[l] = Begin(l);
            render::gpu::BarrierBatch b;
            for (const PlannedBarrier& x : step.before) b.Add(x, [&](const Key& k) { return homes[k.index - 1]; });
            b.Record(open[l]);
            const PassDecl& p = f.passes[step.pass];
            const bool compute = std::all_of(p.uses.begin(), p.uses.end(), [](const PassUse& u) { return u.stage == Stage::Compute || u.stage == Stage::Indirect; });
            if (p.unknown) { std::set<u64> done; for (const Thing& t : f.things) if (done.insert(t.allocation).second) Do(open[l], {t.key, t.depth ? Stage::DepthTarget : Stage::Compute, true, {}}, true); }
            for (const PassUse& u : p.uses) Do(open[l], u, compute);
            if (!step.signals) continue;
            semaphores.push_back(Vk(g.device.createSemaphore({})));
            signals[s] = semaphores.back(), Submit(l, open[l], std::exchange(wait[l], nullptr), semaphores.back()), open[l] = nullptr;
        }
        for (std::size_t l = 0; l < 2; ++l) if (open[l]) Submit(l, open[l], wait[l], {});
    }
};
} // namespace
int main(int argc, char** argv) {
    const u32 n = argc > 1 ? static_cast<u32>(std::atoi(argv[1])) : 1000, spoil = argc > 2 ? static_cast<u32>(std::atoi(argv[2])) : 15;
    Gpu g;
    g.Open();
    u64 plans = 0, bad = 0, barriers = 0, waits = 0, tried = 0, caught = 0, across = 0, across_caught = 0, spoiled = 0;
    for (u32 seed = 0; seed <= n; ++seed) {
        const Case f = seed == 0 ? Cave() : Random(seed);
        for (const PlanRules rules : {PlanRules{true, false}, PlanRules{false, true}}) {
            const auto made = PlanFrame(f.passes, f.table, rules);
            if (!ok(made)) { ++bad; continue; }
            const FramePlan& p = std::get<FramePlan>(made);
            const u32 before = g.hazards + g.others;
            { World w{g, f}; w.Run(p); }
            ++plans, barriers += p.barriers, waits += p.cuts;
            if (g.hazards + g.others != before && ++bad <= 5) std::printf("^ seed %u, %s\n", seed, rules.second_queue ? "two queues" : "one queue");
            // (an undeclared pass is played by a few commands only: what it would really touch is not there to be missed)
            if (spoiled >= 2 * spoil || std::any_of(f.passes.begin(), f.passes.end(), [](const PassDecl& d) { return d.unknown; })) continue;
            ++spoiled;
            g.show = false;
            const u32 keep_h = g.hazards, keep_o = g.others;
            for (std::size_t s = 0; s < p.steps.size(); ++s) {
                for (std::size_t b = 0; b < p.steps[s].before.size(); ++b) {
                    FramePlan less = p;
                    less.steps[s].before.erase(less.steps[s].before.begin() + static_cast<std::ptrdiff_t>(b));
                    const u32 h = g.hazards;
                    { World w{g, f}; w.Run(less); }
                    ++tried, caught += g.hazards != h;
                }
                if (p.steps[s].waits.empty()) continue;
                FramePlan less = p;
                for (const u32 w : less.steps[s].waits) less.steps[w].signals = false;
                less.steps[s].waits.clear();
                const u32 h = g.hazards;
                { World w{g, f}; w.Run(less); }
                ++across, across_caught += g.hazards != h;
            }
            g.hazards = keep_h, g.others = keep_o, g.show = true;
        }
    }
    const bool good = bad == 0 && g.hazards == 0 && g.others == 0 && plans == 2ull * (n + 1) && caught * 100 >= tried * 70 && across_caught == across;
    // (not all: a second reader at another stage is not reported once the write was shown to a first one. plan.cpp's judge sees those)
    std::printf("%llu plans recorded and run, %llu barriers, %llu waits across queues: %u hazards, %u other messages. One barrier out: seen %llu of %llu times; one wait out: %llu of %llu\n", static_cast<unsigned long long>(plans), static_cast<unsigned long long>(barriers),
                static_cast<unsigned long long>(waits), g.hazards, g.others, static_cast<unsigned long long>(caught), static_cast<unsigned long long>(tried), static_cast<unsigned long long>(across_caught), static_cast<unsigned long long>(across));
    std::printf("%s Khronos as referee\n", good ? "PASS" : "FAIL");
    return good ? 0 : 1;
}
