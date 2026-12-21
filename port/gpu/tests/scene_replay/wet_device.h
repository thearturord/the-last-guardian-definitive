// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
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
