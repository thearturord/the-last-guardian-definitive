// SPDX-License-Identifier: GPL-2.0-or-later
// The live path without the game and without the GPU: hand-made facts -> Import -> Select -> AuditView -> Compile -> RecordSpan -> Commit -> Gpu::Record, on a
// software Vulkan device (a CPU device or nothing), with the validation layer. Every variant is drawn beside the same geometry placed here on the CPU and
// drawn by the rigid or cutout variant: the two images must hold the same bits. The rigid one is checked against numbers.
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <random>
#include "shadow_scene/hidden.h"
#include "shadow_scene/still.h"
#include "shadow_live/depth_diff.h"
#include "shadow_live/facts.h"
#include "shadow_live/gpu.h"

using namespace shadow;
using namespace shadow::live;
namespace {
int g_checks = 0, g_failed = 0, g_validation = 0;
#define CHECK(c) do { ++g_checks; if (!(c)) { ++g_failed; std::printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)
template <typename T>
T Vk(vk::ResultValue<T> r) {
    if (r.result != vk::Result::eSuccess) { std::printf("vulkan: %s\n", vk::to_string(r.result).c_str()); std::exit(1); }
    return std::move(r.value);
}
VKAPI_ATTR vk::Bool32 VKAPI_CALL OnMessage(vk::DebugUtilsMessageSeverityFlagBitsEXT, vk::DebugUtilsMessageTypeFlagsEXT, const vk::DebugUtilsMessengerCallbackDataEXT* d, void*) {
    if (++g_validation <= 5) std::printf("validation: %.700s\n", d->pMessage);
    return VK_FALSE;
}
constexpr u32 N = Gpu::Size;
constexpr u64 Base = 0x100000, MemoryBytes = 32u << 20;

struct Machine {
    vk::Instance instance;
    vk::PhysicalDevice gpu;
    vk::Device device;
    vk::Queue queue;
    vk::CommandPool pool;
    VmaAllocator vma{};
    VkBuffer memory{};
    u8* bytes{};
    u64 used{};
    vk::Image slot, texture;
    vk::ImageView texture_view;
    vk::Sampler sampler;
    Gpu ours;
    void Run(const std::function<void(vk::CommandBuffer)>& record) {
        const auto cb = Vk(device.allocateCommandBuffers({.commandPool = pool, .level = vk::CommandBufferLevel::ePrimary, .commandBufferCount = 1}))[0];
        CHECK(cb.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit}) == vk::Result::eSuccess);
        record(cb);
        CHECK(cb.end() == vk::Result::eSuccess);
        const vk::CommandBufferSubmitInfo one{.commandBuffer = cb};
        CHECK(queue.submit2(vk::SubmitInfo2{.commandBufferInfoCount = 1, .pCommandBufferInfos = &one}) == vk::Result::eSuccess && queue.waitIdle() == vk::Result::eSuccess);
        device.freeCommandBuffers(pool, cb);
    }
    /// Data into the test's "game memory"; its place is named by an address, as in the game
    template <typename T>
    BufferFact Put(const std::vector<T>& v, u32 stride) {
        used = (used + 255) & ~u64{255};
        const u64 at = used, n = v.size() * sizeof(T);
        if (at + n > MemoryBytes) { std::puts("test memory is full"); std::exit(1); }
        std::memcpy(bytes + at, v.data(), n);
        used += n;
        return {Base + at, n, stride};
    }
};
vk::Image MakeImage(Machine& m, vk::Format f, u32 size, u32 layers, vk::ImageUsageFlags usage) {
    const VkImageCreateInfo ci = vk::ImageCreateInfo{.imageType = vk::ImageType::e2D, .format = f, .extent = {size, size, 1}, .mipLevels = 1, .arrayLayers = layers,
                                                     .samples = vk::SampleCountFlagBits::e1, .tiling = vk::ImageTiling::eOptimal, .usage = usage};
    VmaAllocationCreateInfo a{};
    a.usage = VMA_MEMORY_USAGE_AUTO;
    VkImage i{};
    VmaAllocation kept{};
    if (vmaCreateImage(m.vma, &ci, &a, &i, &kept, nullptr) != VK_SUCCESS) std::exit(1);
    return i;
}
void Setup(Machine& m) {
    static vk::detail::DynamicLoader loader;
    const auto get = loader.getProcAddress<PFN_vkGetInstanceProcAddr>("vkGetInstanceProcAddr");
    VULKAN_HPP_DEFAULT_DISPATCHER.init(get);
    const vk::ApplicationInfo app{.apiVersion = VK_API_VERSION_1_3};
    const char* layer = "VK_LAYER_KHRONOS_validation";
    const char* debug = "VK_EXT_debug_utils";
    const std::array<vk::ValidationFeatureEnableEXT, 1> sync{vk::ValidationFeatureEnableEXT::eSynchronizationValidation};
    const vk::ValidationFeaturesEXT more{.enabledValidationFeatureCount = 1, .pEnabledValidationFeatures = sync.data()};
    m.instance = Vk(vk::createInstance({.pNext = &more, .pApplicationInfo = &app, .enabledLayerCount = 1, .ppEnabledLayerNames = &layer, .enabledExtensionCount = 1, .ppEnabledExtensionNames = &debug}));
    VULKAN_HPP_DEFAULT_DISPATCHER.init(m.instance);
    (void)Vk(m.instance.createDebugUtilsMessengerEXT({.messageSeverity = vk::DebugUtilsMessageSeverityFlagBitsEXT::eError | vk::DebugUtilsMessageSeverityFlagBitsEXT::eWarning,
                                                      .messageType = vk::DebugUtilsMessageTypeFlagBitsEXT::eValidation, .pfnUserCallback = OnMessage}));
    for (const auto& g : Vk(m.instance.enumeratePhysicalDevices())) {
        if (g.getProperties().deviceType == vk::PhysicalDeviceType::eCpu) m.gpu = g;
    }
    if (!m.gpu) { std::puts("no software device: nothing was run"); std::exit(2); }
    std::printf("device: %s\n", m.gpu.getProperties().deviceName.data());
    const float one = 1.f;
    const vk::DeviceQueueCreateInfo q{.queueFamilyIndex = 0, .queueCount = 1, .pQueuePriorities = &one};
    const std::array<const char*, 2> ext{VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME, VK_EXT_DEPTH_CLIP_ENABLE_EXTENSION_NAME};
    vk::PhysicalDeviceDepthClipEnableFeaturesEXT clip{.depthClipEnable = true};
    vk::PhysicalDeviceVulkan13Features v13{.pNext = &clip, .shaderDemoteToHelperInvocation = true, .synchronization2 = true, .dynamicRendering = true};
    vk::PhysicalDeviceVulkan11Features v11{.pNext = &v13, .shaderDrawParameters = true};
    const vk::PhysicalDeviceFeatures2 features{.pNext = &v11, .features = {.sampleRateShading = true, .depthClamp = true}};
    m.device = Vk(m.gpu.createDevice({.pNext = &features, .queueCreateInfoCount = 1, .pQueueCreateInfos = &q, .enabledExtensionCount = ext.size(), .ppEnabledExtensionNames = ext.data()}));
    VULKAN_HPP_DEFAULT_DISPATCHER.init(m.device);
    m.queue = m.device.getQueue(0, 0), m.pool = Vk(m.device.createCommandPool({.queueFamilyIndex = 0}));
    VmaVulkanFunctions fn{};
    fn.vkGetInstanceProcAddr = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetInstanceProcAddr, fn.vkGetDeviceProcAddr = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceProcAddr;
    VmaAllocatorCreateInfo ai{};
    ai.physicalDevice = m.gpu, ai.device = m.device, ai.instance = m.instance, ai.vulkanApiVersion = VK_API_VERSION_1_3, ai.pVulkanFunctions = &fn;
    if (vmaCreateAllocator(&ai, &m.vma) != VK_SUCCESS) std::exit(1);
    const VkBufferCreateInfo bci = vk::BufferCreateInfo{.size = MemoryBytes, .usage = vk::BufferUsageFlagBits::eStorageBuffer | vk::BufferUsageFlagBits::eIndexBuffer | vk::BufferUsageFlagBits::eIndirectBuffer | vk::BufferUsageFlagBits::eTransferSrc};
    VmaAllocationCreateInfo a{};
    a.usage = VMA_MEMORY_USAGE_AUTO, a.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT, a.requiredFlags = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    VmaAllocation kept{};
    VmaAllocationInfo info{};
    if (vmaCreateBuffer(m.vma, &bci, &a, &m.memory, &kept, &info) != VK_SUCCESS) std::exit(1);
    m.bytes = static_cast<u8*>(info.pMappedData);
    // the game's slot: layer 2 of a depth and stencil image; the alpha texture: 64 x 64, alpha rising with x + y
    m.slot = MakeImage(m, vk::Format::eD32SfloatS8Uint, N, 3, vk::ImageUsageFlagBits::eDepthStencilAttachment | vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eTransferDst);
    m.texture = MakeImage(m, vk::Format::eR8G8B8A8Unorm, 64, 1, vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst);
    std::vector<u8> texels(64 * 64 * 4);
    for (u32 y = 0; y < 64; ++y) for (u32 x = 0; x < 64; ++x) texels[4 * (64 * y + x) + 3] = static_cast<u8>(((x * 5 + y * 3) % 64) * 4);
    const BufferFact t = m.Put(texels, 4);
    m.Run([&](vk::CommandBuffer cb) {
        const vk::ImageSubresourceRange all{vk::ImageAspectFlagBits::eDepth | vk::ImageAspectFlagBits::eStencil, 0, 1, 0, 3}, color{vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
        const auto full = vk::PipelineStageFlagBits2::eAllCommands;
        const auto rw = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite;
        const std::array<vk::ImageMemoryBarrier2, 2> b{{{.srcStageMask = full, .dstStageMask = full, .dstAccessMask = rw, .newLayout = vk::ImageLayout::eGeneral, .image = m.slot, .subresourceRange = all},
                                                        {.srcStageMask = full, .dstStageMask = full, .dstAccessMask = rw, .newLayout = vk::ImageLayout::eGeneral, .image = m.texture, .subresourceRange = color}}};
        cb.pipelineBarrier2({.imageMemoryBarrierCount = 2, .pImageMemoryBarriers = b.data()});
        for (u32 layer = 0; layer < 3; ++layer) cb.clearDepthStencilImage(m.slot, vk::ImageLayout::eGeneral, vk::ClearDepthStencilValue{0.25f * float(layer + 1), 7}, vk::ImageSubresourceRange{all.aspectMask, 0, 1, layer, 1});
        cb.copyBufferToImage(vk::Buffer{m.memory}, m.texture, vk::ImageLayout::eGeneral, vk::BufferImageCopy{.bufferOffset = t.address - Base, .imageSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1}, .imageExtent = {64, 64, 1}});
        const vk::MemoryBarrier2 done{.srcStageMask = full, .srcAccessMask = rw, .dstStageMask = full, .dstAccessMask = rw};
        cb.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &done});
    });
    m.texture_view = Vk(m.device.createImageView({.image = m.texture, .viewType = vk::ImageViewType::e2D, .format = vk::Format::eR8G8B8A8Unorm, .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}}));
    m.sampler = Vk(m.device.createSampler({.magFilter = vk::Filter::eLinear, .minFilter = vk::Filter::eLinear, .addressModeU = vk::SamplerAddressMode::eRepeat, .addressModeV = vk::SamplerAddressMode::eRepeat}));
    const char* why = m.ours.Make({m.device, m.vma, true});
    if (why != nullptr) { std::printf("Gpu::Make: %s\n", why); std::exit(1); }
    CHECK(m.ours.Make({}) == nullptr); // (once)
}

// ----- scenes
struct Vertex { float x, y, z, other[3], u, v; };
static_assert(sizeof(Vertex) == 32);
constexpr float Near = 1, Far = 50;
ViewFacts Empty() {
    ViewFacts v;
    v.clip_from_world = {1.7f, 0, 0, 0, 0, 1.6f, 0, 0, 0, 0, Far / (Far - Near), 1, 0, 0, -Near * Far / (Far - Near), 0}; // (row vectors, as the engine keeps it)
    v.list_owner = 1, v.view_bits = 4, v.second_reference = 0.f, v.sampler = 1;
    v.materials[1] = {};
    MaterialFact cut;
    cut.flags = 1, cut.texture = 77, cut.constants.emplace();
    (*cut.constants)[4] = 1, (*cut.constants)[5] = 1, (*cut.constants)[13] = 0.5f;
    v.materials[2] = cut;
    return v;
}
/// One object of one section over the whole index buffer
ObjectFact& Add(ViewFacts& v, u64 model, u64 material, u32 indices) {
    ObjectFact o;
    o.id = 100 + v.objects.size(), o.state_low = 1, o.component = o.component_active = o.component_bypass = true;
    o.world = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1}, o.model = model;
    o.sections = {{1, material, 0, indices / 3}};
    v.objects.push_back(o);
    return v.objects.back();
}
ModelFact Model(Machine& m, const std::vector<Vertex>& v, const std::vector<u16>& i) {
    ModelFact f;
    f.render_data = f.streams_known = true, f.vertices = m.Put(v, 4), f.indices = m.Put(i, 2);
    return f;
}
std::vector<u16> Count(std::size_t n) {
    std::vector<u16> i(n);
    for (std::size_t k = 0; k < n; ++k) i[k] = static_cast<u16>(k);
    return i;
}
/// Triangles of every size and winding inside and across the frustum
std::vector<Vertex> Soup(u32 triangles, u32 seed) {
    std::mt19937 r{seed};
    std::uniform_real_distribution<float> c{-4, 4}, d{-1.5f, 1.5f}, z{2, 12}, t{-1, 2};
    std::vector<Vertex> v;
    for (u32 i = 0; i < triangles; ++i) {
        const float x = c(r), y = c(r), w = z(r);
        for (u32 k = 0; k < 3; ++k) v.push_back({x + d(r), y + d(r), w + d(r) * 0.9f, {}, t(r), t(r)});
    }
    return v;
}
struct Collect final : CommandSink {
    std::vector<Command> c;
    bool Submit(std::vector<Command>&& unit) override { return c = std::move(unit), true; }
};
struct Made {
    Scene scene;
    Schedule schedule;
    std::vector<Command> commands;
};
void Build(const ViewFacts& v, Made& out) {
    const auto stop = [](const Refusal& r) { std::printf("refused: %s %s\n", CodeName(r.code), r.detail.c_str()), std::exit(1); };
    if (const auto bad = Import(v, out.scene)) stop(*bad);
    const auto sel = Select(out.scene.snap, RequestOf(v, out.scene));
    if (!ok(sel)) stop(std::get<Refusal>(sel));
    auto audit = AuditView(out.scene.snap, std::get<Selection>(sel), out.scene.target);
    if (!ok(audit)) stop(std::get<Refusal>(audit));
    for (const Refusal& r : std::get<Audit>(audit).blockers) stop(r);
    Pass p;
    p.stamp = out.scene.snap.Stamp(), p.light = out.scene.light, p.target = out.scene.target, p.viewport = {0, 0, float(N), float(N)}, p.packets = std::get<Audit>(audit).planned;
    CHECK(!p.packets.empty());
    auto s = Compile(std::move(p), out.scene.table, {});
    if (!ok(s)) stop(std::get<Refusal>(s));
    out.schedule = std::get<Schedule>(s);
    Unit unit{out.schedule};
    for (u32 i = 0; i < out.schedule->spans.size(); ++i) CHECK(!unit.Deliver(std::get<Chunk>(RecordSpan(out.schedule, i))));
    Collect sink;
    CHECK(!unit.Commit(sink, Live{1, out.scene.atlas}));
    out.commands = std::move(sink.c);
}
DepthVariant VariantOf(const Made& m) { return m.schedule->pass.packets[0].variant; }
Bindings Bind(Machine& m, const Made& x) {
    return {.buffer = [&](const Key& k) {
                const auto it = x.scene.buffers.find(k);
                return it != x.scene.buffers.end() ? std::optional{BufferBinding{vk::Buffer{m.memory}, it->second.address - Base, it->second.bytes}} : std::nullopt;
            },
            .image = [&](const Key& k) -> std::optional<ImageBinding> {
                if (k == x.scene.atlas) return m.ours.Target();
                return x.scene.textures.contains(k) ? std::optional{ImageBinding{m.texture, m.texture_view, vk::ImageLayout::eGeneral}} : std::nullopt;
            },
            .sampler = [&](u32) { return m.sampler; },
            .pipeline = [&](const PipelineKey& k) { return m.ours.Find(k); },
            .layout = m.ours.Layout(),
            .storage_alignment = m.gpu.getProperties().limits.minStorageBufferOffsetAlignment};
}
/// One view drawn; its image
std::vector<float> Draw(Machine& m, const ViewFacts& v, DepthVariant expected) {
    Made x;
    Build(v, x);
    CHECK(VariantOf(x) == expected);
    for (const Packet& p : x.schedule->pass.packets) m.ours.MakePipeline(KeyOf(PipelineOf(x.schedule->pass, p)));
    const Bindings b = Bind(m, x);
    std::string why;
    if (!Resolves(*x.schedule, b, why)) std::printf("does not resolve: %s\n", why.c_str()), std::exit(1);
    const std::array<std::span<const Command>, 2> twice{x.commands, x.commands};
    m.Run([&](vk::CommandBuffer cb) { m.ours.Record(cb, {m.slot, 0, 2}, twice, b); });
    const auto slot = m.ours.Read(0), one = m.ours.Read(1), two = m.ours.Read(2);
    CHECK(std::all_of(slot.begin(), slot.end(), [](float f) { return f == 0.75f; })); // (the third layer)
    CHECK(CompareDepth(two, one, N, 1.f).differing == 0);                              // (the second unit starts from a cleared image)
    return {one.begin(), one.end()};
}
void Same(const char* name, const std::vector<float>& got, const std::vector<float>& want) {
    const DepthDiff d = CompareDepth(got, want, N, 1.f);
    std::printf("%-22s %8llu texels drawn, %llu differ (largest %g, %u steps)\n", name, static_cast<unsigned long long>(d.drawn_ours), static_cast<unsigned long long>(d.differing), double(d.max_abs), d.max_steps);
    CHECK(d.drawn_theirs > 100000 && d.differing == 0);
}
u64 Covered(const std::vector<float>& v) { return static_cast<u64>(std::count_if(v.begin(), v.end(), [](float f) { return f != 1.f; })); }

void Numbers(Machine& m) {
    // a quad at z = 5 over x 0 .. 1, y 0 .. 2, wound clockwise as seen from the light: the upper right part, one depth, and the other winding is culled
    const std::vector<Vertex> q{{0, 0, 5, {}, 0, 0}, {0, 2, 5, {}, 0, 1}, {1, 2, 5, {}, 1, 1}, {1, 0, 5, {}, 1, 0}};
    const auto draw = [&](std::vector<u16> i, u32 flags) {
        ViewFacts v = Empty();
        v.materials[1].flags = flags, v.models[1] = Model(m, q, i);
        Add(v, 1, 1, 6);
        return Draw(m, v, DepthVariant::RigidOpaque);
    };
    const auto front = draw({0, 1, 2, 0, 2, 3}, 0), back = draw({0, 2, 1, 0, 3, 2}, 0), both = draw({0, 2, 1, 0, 3, 2}, 2);
    const float want = static_cast<float>((Far / double(Far - Near) * 5 - Near * Far / double(Far - Near)) / 5);
    u64 right = 0, wrong = 0;
    for (u32 y = 0; y < N; ++y) {
        for (u32 x = 0; x < N; ++x) {
            const double px = (x + 0.5) / N * 2 - 1, py = 1 - (y + 0.5) / N * 2; // clip: 1.7 x / 5, 1.6 y / 5
            const bool in = px > 0 && px < 0.34 && py > 0 && py < 0.64;
            const float f = front[u64{N} * y + x];
            (in ? std::fabs(f - want) < 3e-7f : f == 1.f) ? ++right : ++wrong;
        }
    }
    CHECK(wrong == 0 && right == u64{N} * N);
    CHECK(Covered(back) == 0 && CompareDepth(both, front, N, 1.f).differing == 0);
    // nearer than the near plane is clipped, not clamped into view; the nearest of two wins whatever the order
    ViewFacts v = Empty();
    v.models[1] = Model(m, {{0, 0, 0.5f, {}, 0, 0}, {0, 2, 0.5f, {}, 0, 1}, {1, 2, 0.5f, {}, 1, 1}}, {0, 1, 2});
    Add(v, 1, 1, 3);
    CHECK(Covered(Draw(m, v, DepthVariant::RigidOpaque)) == 0);
    v = Empty(), v.models[1] = Model(m, q, {0, 1, 2, 0, 2, 3});
    Add(v, 1, 1, 6), Add(v, 1, 1, 6).world[14] = 3, Add(v, 1, 1, 6).world[14] = -1;
    const auto three = Draw(m, v, DepthVariant::RigidOpaque);
    CHECK(three[u64{N} * 900 + 1100] < want && three[u64{N} * 900 + 1100] < 1.f);
}
std::vector<float> Plain(Machine& m, const std::vector<Vertex>& placed, u64 material, const std::function<void(MaterialFact&)>& edit = {}) {
    ViewFacts v = Empty();
    v.materials[1].flags = 2, v.materials[2].flags |= 2;
    if (edit) edit(v.materials[material]);
    v.models[1] = Model(m, placed, Count(placed.size()));
    Add(v, 1, material, static_cast<u32>(placed.size()));
    return Draw(m, v, material == 1 ? DepthVariant::RigidOpaque : DepthVariant::Cutout);
}
void Cutouts(Machine& m) {
    const auto s = Soup(400, 1);
    const auto solid = Plain(m, s, 1), cut = Plain(m, s, 2);
    const DepthDiff d = CompareDepth(cut, solid, N, 1.f);
    std::printf("%-22s %llu of %llu texels changed by the alpha test\n", "cutout", static_cast<unsigned long long>(d.differing), static_cast<unsigned long long>(d.drawn_theirs));
    CHECK(d.farther == d.differing && d.differing > d.drawn_theirs / 4 && d.differing < d.drawn_theirs);
    CHECK(CompareDepth(Plain(m, s, 2, [](MaterialFact& x) { (*x.constants)[13] = 0; }), solid, N, 1.f).differing == 0); // (nothing is below 0)
    CHECK(Covered(Plain(m, s, 2, [](MaterialFact& x) { (*x.constants)[13] = 1.01f; })) == 0);
    // the material's transform, the second uv set and the cells, against uvs computed here
    auto moved = s;
    for (Vertex& v : moved) v.u = v.u * 1.5f + 0.125f, v.v = v.v * 0.75f + 0.3f;
    Same("cutout, uv transform", Plain(m, s, 2, [](MaterialFact& x) { (*x.constants)[4] = 1.5f, (*x.constants)[5] = 0.75f, (*x.constants)[6] = 0.125f, (*x.constants)[7] = 0.3f; }), Plain(m, moved, 2));
    {
        ViewFacts v = Empty();
        v.materials[2].flags |= 2, v.materials[2].word_d0 = 1;
        std::vector<float> uv;
        auto other = s;
        for (std::size_t i = 0; i < s.size(); ++i) other[i].u = s[i].v * 0.5f, other[i].v = s[i].u, uv.push_back(other[i].u), uv.push_back(other[i].v);
        v.models[1] = Model(m, s, Count(s.size())), v.models[1].At(Stream::SecondUv) = m.Put(uv, 8);
        Add(v, 1, 2, static_cast<u32>(s.size()));
        Same("cutout, second uv", Draw(m, v, DepthVariant::Cutout), Plain(m, other, 2));
    }
    {
        ViewFacts v = Empty();
        MaterialFact& x = v.materials[2];
        x.flags |= 2, x.own_word = 1, x.own_vertex_program = program::OwnCells, x.columns = 4;
        const std::vector<float> table{0.1f, 0.3f, 0.6f, 0.9f};
        std::vector<std::array<float, 4>> ids;
        auto by_hand = s;
        for (std::size_t i = 0; i < s.size(); ++i) {
            ids.push_back({float(i / 3 % 4), 9, 9, 9});
            by_hand[i].u = (1.f / 4.f) * (float(static_cast<u32>(4.f * table[i / 3 % 4])) + s[i].u);
        }
        v.models[1] = Model(m, s, Count(s.size())), v.models[1].At(Stream::CellIds) = m.Put(ids, 16), v.models[1].At(Stream::CellTable) = m.Put(table, 4);
        Add(v, 1, 2, static_cast<u32>(s.size()));
        Same("cutout, cells", Draw(m, v, DepthVariant::CutoutCells), Plain(m, by_hand, 2));
    }
    // an own program, and the dither: a pattern between nothing and the undithered test
    const auto own = [](bool dither) { return [=](MaterialFact& x) { x.own_word = 1, x.own_vertex_program = program::OwnC, x.flags |= dither ? 0x10 : 0, (*x.constants)[13] = 0.5f; }; };
    const auto dithered = Plain(m, s, 2, own(true));
    const DepthDiff more = CompareDepth(dithered, cut, N, 1.f);
    CHECK(CompareDepth(Plain(m, s, 2, own(false)), cut, N, 1.f).differing == 0 && more.differing > 10000 && more.closer == more.differing);
}
void PackedMesh(Machine& m) {
    const auto s = Soup(300, 2);
    const std::vector<std::array<float, 16>> at{{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1}, {0.6f, 0.8f, 0, 0, -0.8f, 0.6f, 0, 0, 0, 0, 1.1f, 0, 0.3f, -0.7f, 0.9f, 1}, {1.3f, 0, 0.1f, 0, 0, 0.7f, 0, 0, 0.2f, 0, 1, 0, -1, 1, 2, 1}};
    std::vector<u32> ids;
    auto placed = s;
    for (std::size_t i = 0; i < s.size(); ++i) {
        const std::size_t from = s.size() - 1 - i, c = i / 3 % 3; // (the order is the ids')
        ids.push_back(static_cast<u32>(c << 22 | from));
        const auto& q = at[c];
        const Vertex& v = s[from];
        const auto p = [&](std::size_t r) { return ((q[8 + r] * v.z) + ((q[4 + r] * v.y) + (q[r] * v.x))) + q[12 + r]; };
        placed[i] = {p(0), p(1), p(2), {}, 0, 0};
    }
    ViewFacts v = Empty();
    v.materials[1].flags = 2, v.models[1] = Model(m, s, Count(s.size()));
    v.models[1].At(Stream::PackedMatrices) = m.Put(at, 64), v.models[1].At(Stream::PackedIds) = m.Put(ids, 4);
    Add(v, 1, 1, static_cast<u32>(s.size()));
    Same("packed", Draw(m, v, DepthVariant::PackedOpaque), Plain(m, placed, 1));
}
void Groups(Machine& m) {
    const auto s = Soup(60, 3);
    const std::vector<u32> kept{5, 2, 7};
    std::vector<std::array<float, 32>> records(8);
    for (u32 i = 0; i < 8; ++i) {
        auto& q = records[i];
        const float a = 0.4f * float(i);
        q[0] = std::cos(a), q[1] = -std::sin(a), q[4] = std::sin(a), q[5] = std::cos(a), q[10] = 1, q[3] = 0.5f * float(i) - 2, q[7] = 0.3f * float(i) - 1, q[11] = 0.2f * float(i);
        q[16] = 0.5f + 0.1f * float(i), q[17] = 1.1f;                   // rigid: scale
            }
    const auto group = [&](const std::vector<std::array<float, 32>>& r, bool blend, const std::vector<u32>& list) {
        GroupFact g;
        g.instances = 8, g.cull = blend ? 0 : 53, g.records = m.Put(r, 128), g.list = m.Put([&] { auto l = list; l.resize(8, 0xffffffff); return l; }(), 4); // (room for every instance)
        std::vector<u32> args(9 * 6, 0xdead); // one section, nine passes of 0x18 bytes
        args[1 * 6] = static_cast<u32>(s.size()), args[1 * 6 + 1] = static_cast<u32>(list.size()), args[1 * 6 + 2] = 0, args[1 * 6 + 3] = 0, args[1 * 6 + 4] = 0;
        g.args = m.Put(args, 0);
        return g;
    };
    const auto draw = [&](const GroupFact& g, u64 material, DepthVariant want, const std::vector<float>& weights) {
        ViewFacts v = Empty();
        v.materials[1].flags = 2, v.materials[2].flags |= 2, v.groups[9] = g, v.pass = 1;
        v.models[1] = Model(m, s, Count(s.size()));
        if (!weights.empty()) v.models[1].At(Stream::BlendWeights) = m.Put([&] { std::vector<std::array<float, 4>> w; for (const float f : weights) w.push_back({f, 5, 5, 5}); return w; }(), 16);
        Add(v, 1, material, static_cast<u32>(s.size())).group = 9;
        v.objects.back().world = {0, 2, 0, 0, -2, 0, 0, 0, 0, 0, 2, 0, 3, -4, 5, 1}; // (not applied: the records are in the world)
        return Draw(m, v, want);
    };
    const auto fract = [](float f) { return f - std::floor(f); };
    std::vector<Vertex> placed;
    for (const u32 i : kept) {
        const auto& q = records[i];
        for (const Vertex& v : s) {
            const auto p = [&](std::size_t r) { return (((q[4 * r + 2] * q[17]) * v.z) + (((q[4 * r + 1] * q[16]) * v.y) + ((q[4 * r] * q[16]) * v.x))) + q[4 * r + 3]; };
            const float column = std::floor(8.f * fract(52.9829178f * fract(std::fma(0.0671105608f, float(i), 0.00583714992f)))) * 0.125f;
            placed.push_back({p(0), p(1), p(2), {}, column + v.u, v.v});
        }
    }
    Same("group", draw(group(records, false, kept), 1, DepthVariant::GroupOpaque, {}), Plain(m, placed, 1));
    Same("group, cutout", draw(group(records, false, kept), 2, DepthVariant::GroupCutout, {}), Plain(m, placed, 2));
    // blended: all eight records, two matrices by the vertex's weight, the u offset cut to 32nds
    std::vector<float> weights;
    for (std::size_t k = 0; k < s.size(); ++k) weights.push_back(float(k % 5) * 0.25f);
    placed.clear();
    for (u32 i = 0; i < 8; ++i) {
        auto& q = records[i];
        q[12] = 0.9f, q[13] = 0.1f, q[14] = 0, q[15] = q[3] + 0.5f, q[16] = -0.1f, q[17] = 1, q[18] = 0.05f, q[19] = q[7], q[20] = 0, q[21] = 0.1f, q[22] = 1.2f, q[23] = q[11] + 0.25f;
        q[27] = 0.26f * float(i) - 0.6f, q[31] = 0.8f;
        for (std::size_t k = 0; k < s.size(); ++k) {
            const Vertex& v = s[k];
            const float z = q[31], w = weights[k], a = q[27], part = 0.03125f * fract(std::fabs(32.f * a));
            const auto row = [&](std::size_t r) { return ((v.z * (q[4 * r + 2] * z)) + ((v.y * (q[4 * r + 1] * z)) + ((q[4 * r] * z) * v.x))) + q[4 * r + 3]; };
            // (10494634: the second matrix turns only; both halves take the first one's position, row r w. The records' own rows 3-5 w differ on purpose)
            const auto turned = [&](std::size_t r) { return ((v.z * (q[4 * r + 14] * z)) + ((v.y * (q[4 * r + 13] * z)) + ((q[4 * r + 12] * z) * v.x))) + q[4 * r + 3]; };
            const auto p = [&](std::size_t r) { return ((1.f - w) * turned(r)) + (row(r) * w); };
            placed.push_back({p(0), p(1), p(2), {}, (v.u * 1.f + (0.f + a)) - (0.f > a ? -part : part), v.v});
        }
    }
    Same("group, blended cutout", draw(group(records, true, kept), 2, DepthVariant::GroupBlendCutout, weights), Plain(m, placed, 2));
}
/// Hidden sections with the device's own queries: the whole view, the measuring one and the reduced one are the same image
void Hidden(Machine& m) {
    ViewFacts v = Empty();
    v.materials[1].flags = 2, v.materials[2].flags |= 2;
    const auto wall = [](float z) { return std::vector<Vertex>{{-3, -3, z, {}, 0, 0}, {3, -3, z, {}, 1, 0}, {3, 3, z, {}, 1, 1}, {-3, -3, z, {}, 0, 0}, {3, 3, z, {}, 1, 1}, {-3, 3, z, {}, 0, 1}}; };
    v.models[1] = Model(m, wall(3), Count(6));
    Add(v, 1, 1, 6);
    for (u64 i = 0; i < 24; ++i) { // small soups: in front of the wall, behind it, beside it, opaque and cut out
        auto s = Soup(12, 100 + static_cast<u32>(i));
        const float x = float(i % 6) - 2.5f, y = float(i / 6) - 1.5f, z = i % 3 == 0 ? 2.f : 6.f;
        for (Vertex& p : s) p.x = p.x * 0.1f + x, p.y = p.y * 0.1f + y, p.z = p.z * 0.1f + z;
        v.models[10 + i] = Model(m, s, Count(s.size()));
        Add(v, 10 + i, 1 + i % 2, static_cast<u32>(s.size()));
    }
    v.models[2] = Model(m, wall(3), Count(6)); // (the same depth as the wall: never hidden)
    Add(v, 2, 1, 6);
    Made x;
    Build(v, x);
    const Pass whole = x.schedule->pass;
    for (const Packet& p : whole.packets) m.ours.MakePipeline(KeyOf(PipelineOf(whole, p)));
    const vk::QueryPool pool = Vk(m.device.createQueryPool({.queryType = vk::QueryType::eOcclusion, .queryCount = 64}));
    const auto draw = [&](Pass p) {
        CompileOptions one;
        one.packets_per_span = 4096;
        x.schedule = std::get<Schedule>(Compile(std::move(p), x.scene.table, one));
        Unit unit{x.schedule};
        CHECK(!unit.Deliver(std::get<Chunk>(RecordSpan(x.schedule, 0))));
        Collect sink;
        CHECK(!unit.Commit(sink, Live{1, x.scene.atlas}));
        Bindings b = Bind(m, x);
        std::string why;
        const bool probes = std::any_of(x.schedule->pass.packets.begin(), x.schedule->pass.packets.end(), [](const Packet& q) { return q.probe != 0; });
        CHECK(Resolves(*x.schedule, b, why) != probes); // (probes need a pool)
        b.probes = pool;
        CHECK(Resolves(*x.schedule, b, why));
        const std::array<std::span<const Command>, 1> units{sink.c};
        m.Run([&](vk::CommandBuffer cb) { cb.resetQueryPool(pool, 0, 64), m.ours.Record(cb, {m.slot, 0, 2}, units, b); });
        const auto image = m.ours.Read(1);
        return std::vector<float>{image.begin(), image.end()};
    };
    const auto full = draw(whole);
    HiddenSections h{{.still = 2, .again = 1000, .growth = 8}};
    u32 left_out = 0, measured = 0;
    for (u32 frame = 0; frame < 8; ++frame) {
        Pass p = whole;
        const auto o = h.Apply(p, true);
        const auto image = draw(p);
        CHECK(std::memcmp(image.data(), full.data(), image.size() * 4) == 0);
        left_out = o.left_out;
        if (o.measure != 0) {
            std::vector<u32> samples(o.probes);
            CHECK(m.device.getQueryPoolResults(pool, 0, o.probes, samples.size() * 4, samples.data(), 4, vk::QueryResultFlagBits::eWait) == vk::Result::eSuccess);
            h.Deliver(o.measure, samples), ++measured;
        }
    }
    std::printf("hidden sections: %u of %zu left out after %u measurement(s)\n", left_out, whole.packets.size(), measured);
    CHECK(measured == 1 && left_out == 20 && h.Now().witnesses >= 2); // (the 16 behind the wall and 4 in front of it but outside the view; not the twin)
}
/// The still layer on the device: made once, then copied under what moves; a buffer rewritten in place; a buffer that is gone; the pass timer
void Still(Machine& m) {
    ViewFacts v = Empty();
    v.materials[1].flags = 2, v.materials[2].flags |= 2;
    for (u64 i = 0; i < 16; ++i) {
        auto s = Soup(12, 300 + static_cast<u32>(i));
        for (Vertex& p : s) p.x = p.x * 0.3f + float(i % 4) - 1.5f, p.y = p.y * 0.3f + float(i / 4) - 1.5f;
        v.models[10 + i] = Model(m, s, Count(s.size()));
        Add(v, 10 + i, 1 + i % 2, static_cast<u32>(s.size()));
    }
    Made x;
    Build(v, x);
    const Pass whole = x.schedule->pass;
    for (const Packet& p : whole.packets) m.ours.MakePipeline(KeyOf(PipelineOf(whole, p)));
    const auto record = [&](Pass p) {
        CompileOptions one;
        one.packets_per_span = 4096;
        x.schedule = std::get<Schedule>(Compile(std::move(p), x.scene.table, one));
        Unit unit{x.schedule};
        for (u32 i = 0; i < x.schedule->spans.size(); ++i) CHECK(!unit.Deliver(std::get<Chunk>(RecordSpan(x.schedule, i))));
        Collect sink;
        CHECK(!unit.Commit(sink, Live{1, x.scene.atlas}));
        return std::move(sink.c);
    };
    const Bindings b = Bind(m, x);
    const SlotImage target{m.ours.Target().image, 0, 0};
    const auto full = [](vk::CommandBuffer cb) {
        const vk::MemoryBarrier2 all{.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands, .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite, .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                                     .dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite};
        cb.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &all});
    };
    const auto read = [&] {
        m.Run([&](vk::CommandBuffer cb) { m.ours.Record(cb, target, {}, b); });
        const auto i = m.ours.Read(0);
        return std::vector<float>{i.begin(), i.end()};
    };
    const auto whole_image = [&] {
        const auto c = record(whole);
        m.Run([&](vk::CommandBuffer cb) { full(cb); CHECK(Encode(cb, c, b) == 0); });
        return read();
    };
    const auto same = [](const std::vector<float>& p, const std::vector<float>& q) { return std::memcmp(p.data(), q.data(), p.size() * 4) == 0; };
    LayerImage layer;
    CHECK(layer.Make(m.device, m.vma, vk::Format::eD32Sfloat) == nullptr && layer.Make(m.device, m.vma, vk::Format::eD32SfloatS8Uint) != nullptr);
    PassTimer timer;
    CHECK(timer.Make(m.device, m.vma, m.gpu.getProperties().limits.timestampPeriod) == nullptr);
    const auto first = whole_image();
    CHECK(Covered(first) > 100000);
    StillLayer still{{.still = 2, .pause = 1, .growth = 10, .least = 10}};
    LayerBook book;
    const PassFacts facts{.camera = {}, .clip_from_world = v.clip_from_world, .second_reference = 0, .sampler = 1, .depth = whole.target.depth, .atlas = whole.target.atlas, .size = whole.target.size};
    std::vector<Command> layer_commands;
    u32 copied = 0, made = 0, timed = 0;
    u64 clock = 0, written = 0;
    for (u32 frame = 1; frame <= 12; ++frame) {
        if (frame == 8) { // a member's vertices are written over in place: no record changes
            const BufferFact at = v.models[13].vertices;
            auto* p = reinterpret_cast<Vertex*>(m.bytes + (at.address - Base));
            for (u64 i = 0; i < at.bytes / sizeof(Vertex); ++i) p[i].x += 0.4f;
            written = ++clock;
        }
        Pass p = whole;
        for (Packet& q : p.packets) if (q.instance == whole.packets[5].instance) q.clip_from_object[3] += 0.01f * float(frame); // (one moves)
        const Pass asked = p;
        const auto o = still.Apply(p, facts, {}, [](const Packet&) { return true; });
        if (o.made) layer_commands = record(o.still);
        const auto rest = record(p);
        const auto ticket = timer.Take(7);
        if (o.layer != 0) {
            const auto use = book.Decide(frame, o.layer, clock, [&](u64 label) { return written <= label; }, [] { return true; });
            CHECK(use != LayerBook::Use::Draw);
            copied += use == LayerBook::Use::Copy, made += use == LayerBook::Use::Make;
            m.Run([&](vk::CommandBuffer cb) {
                timer.Start(cb, ticket);
                full(cb);
                if (use == LayerBook::Use::Copy) {
                    layer.Give(cb, target);
                } else {
                    CHECK(Encode(cb, layer_commands, b) == 0);
                    full(cb), layer.Take(cb, target);
                }
                timer.Mark(cb, ticket, 1);
                full(cb); CHECK(Encode(cb, rest, b) == 0);
                timer.Mark(cb, ticket, 2), timer.Finish(cb, ticket, 3);
            });
        } else {
            m.Run([&](vk::CommandBuffer cb) { timer.Start(cb, ticket), full(cb); CHECK(Encode(cb, rest, b) == 0); timer.Mark(cb, ticket, 1), timer.Finish(cb, ticket, 2); });
        }
        timer.Poll([&](u32 kind, std::span<const u64> ns) { CHECK(kind == 7 && ns.size() == (o.layer != 0 ? 2u : 1u) && ns[0] + ns.back() > 0); ++timed; });
        const auto ours = read();
        const auto c = record(asked);
        m.Run([&](vk::CommandBuffer cb) { full(cb); CHECK(Encode(cb, c, b) == 0); });
        const auto want = read();
        CHECK(same(ours, want) && (frame < 8 || !same(want, first)));
    }
    std::printf("still layer: copied %u, made %u, %u timed\n", copied, made, timed);
    CHECK(copied >= 7 && made == 2 && book.Rewritten() == 1 && timed == 12);
    // places: no more than there are, and one that was given back is there again
    std::vector<PassTimer::Ticket> all;
    for (u32 i = 0; i < PassTimer::Places; ++i) {
        all.push_back(timer.Take(1));
        CHECK(all.back());
    }
    CHECK(!timer.Take(1));
    timer.Give(all[3]); CHECK(timer.Take(1).place == 3);
    // the slot's own format: the depth goes over, its stencil and the other layers stay
    LayerImage both;
    CHECK(both.Make(m.device, m.vma, vk::Format::eD32SfloatS8Uint) == nullptr);
    m.Run([&](vk::CommandBuffer cb) { full(cb), both.Take(cb, {m.slot, 0, 0}), full(cb), both.Give(cb, {m.slot, 0, 1}), full(cb); });
    const std::array<float, 3> depth{0.25f, 0.25f, 0.75f};
    for (u32 i = 0; i < 3; ++i) {
        m.Run([&](vk::CommandBuffer cb) { m.ours.Record(cb, {m.slot, 0, i}, {}, b); });
        const auto got = m.ours.Read(0);
        CHECK(std::all_of(got.begin(), got.end(), [&](float f) { return f == depth[i]; }));
    }
    m.Run([&](vk::CommandBuffer cb) { // (as it was, for who comes after)
        const vk::ImageSubresourceRange second{vk::ImageAspectFlagBits::eDepth, 0, 1, 1, 1};
        full(cb), cb.clearDepthStencilImage(m.slot, vk::ImageLayout::eGeneral, vk::ClearDepthStencilValue{0.5f, 7}, second), full(cb);
    });
    // something a draw reads is gone: that draw is left out, the others are the same
    for (const Key gone : {whole.packets[2].vertex_buffer, whole.packets[2].index_buffer, whole.packets[1].alpha_texture}) {
        Bindings less = b;
        less.buffer = [&](const Key& k) { return k == gone ? std::nullopt : b.buffer(k); }, less.image = [&](const Key& k) { return k == gone ? std::nullopt : b.image(k); };
        Pass others = whole;
        std::erase_if(others.packets, [&](const Packet& q) { return q.vertex_buffer == gone || q.index_buffer == gone || (gone.valid() && q.alpha_texture == gone); });
        const u32 out = static_cast<u32>(whole.packets.size() - others.packets.size());
        const auto c = record(whole);
        m.Run([&](vk::CommandBuffer cb) { full(cb); CHECK(out != 0 && Encode(cb, c, less) == out); });
        const auto got = read();
        const auto d = record(others);
        m.Run([&](vk::CommandBuffer cb) { full(cb); CHECK(Encode(cb, d, b) == 0); });
        CHECK(same(got, read()));
    }
}
} // namespace
int main() {
    Machine m;
    Setup(m);
    Numbers(m), Cutouts(m), PackedMesh(m), Groups(m), Hidden(m), Still(m);
    CHECK(g_validation == 0);
    std::printf("%s shadow scene on a software device: %d checks, %d failed, %d validation messages\n", g_failed == 0 ? "PASS" : "FAIL", g_checks, g_failed, g_validation);
    std::fflush(stdout);
    std::_Exit(g_failed == 0 ? 0 : 1); // (the process ends here: nothing is torn down)
}
