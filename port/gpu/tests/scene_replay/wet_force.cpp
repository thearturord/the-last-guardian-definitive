// SPDX-License-Identifier: GPL-2.0-or-later
// Does the wetness pass's force step change anything when no force can act? The game's own shaders (files of the user's shader cache, not part of the repository) on this machine's
// device, over force lists a dataset kept (wet DATASET --forces FILE) and every wetness a half float can hold. And what the step costs at the cave's sizes.
//   wet_force FORCES VERTICES FORCE.spv FORCE2.spv [OTHER.spv ...]
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>
#include <vulkan/vulkan.h>
#include "native/wetness/rule.h"
namespace {
using u8 = std::uint8_t; using u16 = std::uint16_t; using u32 = std::uint32_t; using u64 = std::uint64_t;
#define VK(x) do { if (const VkResult r_ = (x); r_ != VK_SUCCESS) std::printf("FAIL %s: %d\n", #x, r_), std::exit(1); } while (0)
struct List { u64 frame{}, count{}; std::array<u8, 128 * 64> records{}; };
struct Buffer { VkBuffer handle{}; u8* at{}; u64 bytes{}; };
struct Gpu {
    VkInstance instance{}; VkPhysicalDevice physical{}; VkDevice device{}; VkQueue queue{}; VkCommandPool pool{}; VkCommandBuffer cb{}; VkQueryPool times{}; VkFence fence{}; VkDescriptorPool sets{};
    VkPhysicalDeviceMemoryProperties memory{}; double period{};
    Gpu() {
        VkApplicationInfo app{.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_3};
        VkInstanceCreateInfo ic{.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
        VK(vkCreateInstance(&ic, nullptr, &instance));
        u32 n = 1; vkEnumeratePhysicalDevices(instance, &n, &physical);
        VkPhysicalDeviceProperties p; vkGetPhysicalDeviceProperties(physical, &p), vkGetPhysicalDeviceMemoryProperties(physical, &memory);
        period = p.limits.timestampPeriod; std::printf("device %s\n", p.deviceName);
        const float one = 1; VkDeviceQueueCreateInfo q{.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = 0, .queueCount = 1, .pQueuePriorities = &one};
        VkPhysicalDeviceVulkan12Features f12{.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES}; f12.storageBuffer8BitAccess = f12.shaderInt8 = f12.shaderFloat16 = VK_TRUE;
        VkPhysicalDeviceVulkan11Features f11{.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, .pNext = &f12}; f11.storageBuffer16BitAccess = VK_TRUE;
        VkPhysicalDeviceFeatures f{}; f.shaderInt16 = f.shaderInt64 = VK_TRUE;
        VkDeviceCreateInfo dc{.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &f11, .queueCreateInfoCount = 1, .pQueueCreateInfos = &q, .pEnabledFeatures = &f};
        VK(vkCreateDevice(physical, &dc, nullptr, &device)); vkGetDeviceQueue(device, 0, 0, &queue);
        VkCommandPoolCreateInfo pc{.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT}; VK(vkCreateCommandPool(device, &pc, nullptr, &pool));
        VkCommandBufferAllocateInfo ca{.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool, .commandBufferCount = 1}; VK(vkAllocateCommandBuffers(device, &ca, &cb));
        VkQueryPoolCreateInfo qc{.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = 2}; VK(vkCreateQueryPool(device, &qc, nullptr, &times));
        VkFenceCreateInfo fc{.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO}; VK(vkCreateFence(device, &fc, nullptr, &fence));
        const VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 64};
        VkDescriptorPoolCreateInfo dp{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 8, .poolSizeCount = 1, .pPoolSizes = &size}; VK(vkCreateDescriptorPool(device, &dp, nullptr, &sets));
    }
    Buffer Make(u64 bytes) {
        Buffer b{.bytes = bytes};
        VkBufferCreateInfo bc{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = bytes, .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT}; VK(vkCreateBuffer(device, &bc, nullptr, &b.handle));
        VkMemoryRequirements need; vkGetBufferMemoryRequirements(device, b.handle, &need);
        constexpr u32 want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
        u32 type = 0; while (type < memory.memoryTypeCount && ((need.memoryTypeBits >> type & 1) == 0 || (memory.memoryTypes[type].propertyFlags & want) != want)) ++type;
        VkMemoryAllocateInfo ma{.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = need.size, .memoryTypeIndex = type};
        VkDeviceMemory m; void* at; VK(vkAllocateMemory(device, &ma, nullptr, &m)); VK(vkBindBufferMemory(device, b.handle, m, 0)); VK(vkMapMemory(device, m, 0, VK_WHOLE_SIZE, 0, &at));
        b.at = static_cast<u8*>(at), std::memset(at, 0, bytes); return b;
    }
};
struct Program {
    VkPipelineLayout layout{}; VkPipeline pipeline{}; VkDescriptorSet set{}; std::string name;
    Program(Gpu& g, const char* path, const std::vector<Buffer>& buffers) : name{path} {
        name = name.substr(name.find_last_of('/') + 1);
        std::ifstream in{path, std::ios::binary}; const std::vector<char> code{std::istreambuf_iterator<char>{in}, {}};
        if (code.size() < 20) std::printf("FAIL no shader %s\n", path), std::exit(1);
        std::vector<VkDescriptorSetLayoutBinding> all; for (u32 i = 0; i < buffers.size(); ++i) all.push_back({i, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr});
        VkDescriptorSetLayoutCreateInfo lc{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = static_cast<u32>(all.size()), .pBindings = all.data()}; VkDescriptorSetLayout l; VK(vkCreateDescriptorSetLayout(g.device, &lc, nullptr, &l));
        const VkPushConstantRange push{VK_SHADER_STAGE_COMPUTE_BIT, 0, 128};
        VkPipelineLayoutCreateInfo pl{.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &l, .pushConstantRangeCount = 1, .pPushConstantRanges = &push}; VK(vkCreatePipelineLayout(g.device, &pl, nullptr, &layout));
        VkShaderModuleCreateInfo mc{.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = code.size(), .pCode = reinterpret_cast<const u32*>(code.data())}; VkShaderModule m; VK(vkCreateShaderModule(g.device, &mc, nullptr, &m));
        VkComputePipelineCreateInfo cc{.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = m, .pName = "main"}, .layout = layout};
        VK(vkCreateComputePipelines(g.device, nullptr, 1, &cc, nullptr, &pipeline));
        VkDescriptorSetAllocateInfo sa{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = g.sets, .descriptorSetCount = 1, .pSetLayouts = &l}; VK(vkAllocateDescriptorSets(g.device, &sa, &set));
        for (u32 i = 0; i < buffers.size(); ++i) { const VkDescriptorBufferInfo bi{buffers[i].handle, 0, VK_WHOLE_SIZE}; const VkWriteDescriptorSet w{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = i, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &bi}; vkUpdateDescriptorSets(g.device, 1, &w, 0, nullptr); }
    }
    /// `times` dispatches over `vertices`, one after another. Milliseconds for all
    double Run(Gpu& g, u32 vertices, u32 repeats = 1) const {
        VkCommandBufferBeginInfo bi{.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT}; VK(vkBeginCommandBuffer(g.cb, &bi));
        vkCmdResetQueryPool(g.cb, g.times, 0, 2); vkCmdBindPipeline(g.cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline); vkCmdBindDescriptorSets(g.cb, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, nullptr);
        std::array<u32, 32> push{}; for (u32 i = 4; i < 20; ++i) push[i] = vertices; // the user data words the shader compares the vertex number with
        vkCmdPushConstants(g.cb, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, 128, push.data());
        const VkMemoryBarrier b{.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT, .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_HOST_READ_BIT};
        vkCmdWriteTimestamp(g.cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, g.times, 0);
        for (u32 i = 0; i < repeats; ++i) vkCmdDispatch(g.cb, (vertices + 255) / 256, 1, 1), vkCmdPipelineBarrier(g.cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &b, 0, nullptr, 0, nullptr);
        vkCmdWriteTimestamp(g.cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, g.times, 1); VK(vkEndCommandBuffer(g.cb));
        const VkSubmitInfo si{.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &g.cb}; VK(vkQueueSubmit(g.queue, 1, &si, g.fence)); VK(vkWaitForFences(g.device, 1, &g.fence, VK_TRUE, ~0ull)); vkResetFences(g.device, 1, &g.fence);
        u64 t[2]; vkGetQueryPoolResults(g.device, g.times, 0, 2, sizeof t, t, 8, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT); return static_cast<double>(t[1] - t[0]) * g.period * 1e-6;
    }
};
} // namespace
int main(int argc, char** argv) {
    if (argc < 5) return std::puts("wet_force FORCES VERTICES FORCE.spv FORCE2.spv [OTHER.spv ...]"), 2;
    std::vector<List> lists; { std::ifstream in{argv[1], std::ios::binary}; List l; while (in.read(reinterpret_cast<char*>(&l), sizeof l)) lists.push_back(l); }
    if (lists.empty()) return std::puts("FAIL no force lists"), 1;
    const u32 total = static_cast<u32>(std::atoi(argv[2])), all = std::max(total, 65536u);
    Gpu g;
    Buffer positions = g.Make(32ull * all), constants = g.Make(4096), forces = g.Make(128 * 64), first = g.Make(4ull * all), second = g.Make(4ull * all), words = g.Make(65536);
    const float identity[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1}; std::memcpy(constants.at, identity, 64);
    const float colour[4] = {0.25f, 0.5f, 0.75f, 1.f}; std::memcpy(constants.at + 64, colour, 16);
    for (u32 i = 0; i < 16384; ++i) reinterpret_cast<u32*>(words.at)[i] = all; // (the second program's sizes)
    const std::vector<Buffer> bound{positions, constants, forces, first, second, words};
    const Program force{g, argv[3], bound}, force2{g, argv[4], {positions, constants, forces, second, first, words}}; // (the second program writes the wetness at its other view)
    int bad = 0; u64 checked = 0; u32 acting = 0, seen = 0;
    const auto check = [&](const List& l, const Program& p, const char* what, bool expect_same) {
        // vertices lie where the list's own forces are: a force that acts reaches some of them
        for (u32 i = 0; i < 65536; ++i) {
            float at[8]{}; std::memcpy(at, l.records.data() + 64 * (i % l.count), 12); for (int k = 0; k < 3; ++k) at[k] += 0.1f * static_cast<float>(static_cast<int>(i / l.count * (k + 3)) % 7 - 3);
            std::memcpy(positions.at + 32ull * i, at, 32); reinterpret_cast<u16*>(first.at)[i] = static_cast<u16>(i);
        }
        std::memcpy(forces.at, l.records.data(), 128 * 64); const u32 n = static_cast<u32>(l.count); std::memcpy(constants.at + 80, &n, 4); std::memset(second.at, 0xab, 4 * 65536);
        (void)p.Run(g, 65536);
        u32 changed = 0, painted = 0, strange = 0;
        for (u32 i = 0; i < 65536; ++i) { const u16 v = reinterpret_cast<const u16*>(first.at)[i]; if (v != i) ++(i <= 0x3c00 ? changed : strange); painted += reinterpret_cast<const u32*>(second.at)[i] != 0xabababab; }
        checked += 65536;
        const bool same = changed == 0 && painted == 0;
        if (same != expect_same) { if (++bad <= 10) std::printf("FAIL %s, frame %llu: %u of 15,361 wetnesses 0..1 changed, %u painted; expected %s\n", what, static_cast<unsigned long long>(l.frame), changed, painted, expect_same ? "none" : "some"); }
        return std::array<u32, 3>{changed, painted, strange};
    };
    std::array<u32, 3> last{};
    for (const List& l : lists) {
        const bool idle = Core::WetRule::NoForceActs(l.records.data(), static_cast<u32>(l.count));
        ++seen, acting += !idle;
        if (idle) last = check(l, force, "force", true), (void)check(l, force2, "force and paint", true);
        List loud = l; // control: the same list where one force may act, with a strength: the rule must say so and the shaders must change something
        for (const u32 flag : {0x81u, 0x101u, 0x90u}) {
            const float strength = -1.f, radius[2] = {5.f, 0.f}; const u32 at = 64 * static_cast<u32>(l.frame % l.count);
            std::memcpy(loud.records.data() + at + 56, &strength, 4), std::memcpy(loud.records.data() + at + 60, &flag, 4), std::memcpy(loud.records.data() + at + 12, radius, 4), std::memcpy(loud.records.data() + at + 28, radius + 1, 4);
            const float paint = 1.f; std::memcpy(loud.records.data() + at + 48, &paint, 4), std::memcpy(loud.records.data() + at + 32, &paint, 4); // (what the second program paints with)
            if (Core::WetRule::NoForceActs(loud.records.data(), static_cast<u32>(l.count))) ++bad, std::puts("FAIL the rule overlooked a force");
            if ((flag & 0x10) == 0) (void)check(loud, force, "control", false); else (void)check(loud, force2, "control, paint", false);
        }
    }
    std::printf("%u lists, %u with a force that may act; %llu results compared; wetnesses outside 0..1 the idle step rewrites: %u of 50,175 (none of the pass's programs writes such a value)\n", seen, acting, static_cast<unsigned long long>(checked), last[2]);
    // the cost: the cave's vertices in one dispatch, the list of the last frame
    const List& l = lists.back(); std::memcpy(forces.at, l.records.data(), 128 * 64); const u32 n = static_cast<u32>(l.count); std::memcpy(constants.at + 80, &n, 4); std::memset(first.at, 0, 4ull * all);
    const auto time = [&](const Program& p, const char* what) { (void)p.Run(g, total, 40); std::vector<double> t; for (int i = 0; i < 9; ++i) t.push_back(p.Run(g, total, 8) / 8); std::ranges::sort(t); std::printf("%-28s %s: %.3f ms (%.3f .. %.3f) for %u vertices\n", what, p.name.c_str(), t[4], t[0], t[8], total); };
    time(force, "force, the game's list");
    const u32 none = 0; std::memcpy(constants.at + 80, &none, 4); time(force, "force, an empty list");
    for (int i = 5; i < argc; ++i) time(Program{g, argv[i], bound}, "other");
    std::puts(bad == 0 ? "OK" : "FAIL"); return bad != 0;
}
