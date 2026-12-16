// SPDX-License-Identifier: GPL-2.0-or-later
// headless: a Vulkan device without a window for the offline tools and tests, with what the native passes need, and the validation layer when it is asked for.
#pragma once
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <utility>
#include "render_gpu/bindings.h"
#include <vk_mem_alloc.h>

namespace headless {
template <typename T>
T Vk(vk::ResultValue<T> r) {
    if (r.result != vk::Result::eSuccess) { std::printf("vulkan: %s\n", vk::to_string(r.result).c_str()); std::exit(1); }
    return std::move(r.value);
}
inline void Vk(vk::Result r) {
    if (r != vk::Result::eSuccess) { std::printf("vulkan: %s\n", vk::to_string(r).c_str()); std::exit(1); }
}
enum class Pick { Cpu, Gpu }; ///< Cpu: Mesa's software driver or nothing
struct Device {
    vk::Instance instance;
    vk::PhysicalDevice gpu;
    vk::Device device;
    vk::Queue queue;
    vk::CommandPool pool;
    VmaAllocator vma{};
    int validation{}; ///< messages so far

    void Open(Pick pick, bool validate) {
        static vk::detail::DynamicLoader loader;
        VULKAN_HPP_DEFAULT_DISPATCHER.init(loader.getProcAddress<PFN_vkGetInstanceProcAddr>("vkGetInstanceProcAddr"));
        const vk::ApplicationInfo app{.apiVersion = VK_API_VERSION_1_3};
        const char* layer = "VK_LAYER_KHRONOS_validation";
        const char* debug = "VK_EXT_debug_utils";
        const std::array<vk::ValidationFeatureEnableEXT, 1> sync{vk::ValidationFeatureEnableEXT::eSynchronizationValidation};
        const vk::ValidationFeaturesEXT more{.enabledValidationFeatureCount = 1, .pEnabledValidationFeatures = sync.data()};
        const std::uint32_t n = validate ? 1 : 0;
        instance = Vk(vk::createInstance({.pNext = validate ? &more : nullptr, .pApplicationInfo = &app, .enabledLayerCount = n, .ppEnabledLayerNames = &layer, .enabledExtensionCount = n, .ppEnabledExtensionNames = &debug}));
        VULKAN_HPP_DEFAULT_DISPATCHER.init(instance);
        if (validate) {
            (void)Vk(instance.createDebugUtilsMessengerEXT({.messageSeverity = vk::DebugUtilsMessageSeverityFlagBitsEXT::eError | vk::DebugUtilsMessageSeverityFlagBitsEXT::eWarning,
                                                            .messageType = vk::DebugUtilsMessageTypeFlagBitsEXT::eValidation, .pfnUserCallback = OnMessage, .pUserData = this}));
        }
        for (const auto& g : Vk(instance.enumeratePhysicalDevices())) {
            if ((g.getProperties().deviceType == vk::PhysicalDeviceType::eCpu) == (pick == Pick::Cpu) && !gpu) gpu = g;
        }
        if (!gpu) { std::puts(pick == Pick::Cpu ? "no software device: nothing was run" : "no GPU here: nothing was run"); std::exit(2); }
        std::printf("device: %s\n", gpu.getProperties().deviceName.data());
        const float one = 1.f;
        const vk::DeviceQueueCreateInfo q{.queueFamilyIndex = 0, .queueCount = 1, .pQueuePriorities = &one};
        const std::array<const char*, 2> ext{VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME, VK_EXT_DEPTH_CLIP_ENABLE_EXTENSION_NAME};
        const vk::PhysicalDeviceFeatures has = gpu.getFeatures();
        vk::PhysicalDeviceDepthClipEnableFeaturesEXT clip{.depthClipEnable = true};
        vk::PhysicalDeviceVulkan13Features v13{.pNext = &clip, .shaderDemoteToHelperInvocation = true, .synchronization2 = true, .dynamicRendering = true};
        vk::PhysicalDeviceVulkan11Features v11{.pNext = &v13, .shaderDrawParameters = true};
        const vk::PhysicalDeviceFeatures2 features{.pNext = &v11, .features = {.sampleRateShading = true, .depthClamp = true, .samplerAnisotropy = has.samplerAnisotropy, .textureCompressionBC = has.textureCompressionBC}};
        device = Vk(gpu.createDevice({.pNext = &features, .queueCreateInfoCount = 1, .pQueueCreateInfos = &q, .enabledExtensionCount = ext.size(), .ppEnabledExtensionNames = ext.data()}));
        VULKAN_HPP_DEFAULT_DISPATCHER.init(device);
        queue = device.getQueue(0, 0), pool = Vk(device.createCommandPool({.queueFamilyIndex = 0}));
        VmaVulkanFunctions fn{};
        fn.vkGetInstanceProcAddr = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetInstanceProcAddr, fn.vkGetDeviceProcAddr = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceProcAddr;
        VmaAllocatorCreateInfo ai{};
        ai.physicalDevice = gpu, ai.device = device, ai.instance = instance, ai.vulkanApiVersion = VK_API_VERSION_1_3, ai.pVulkanFunctions = &fn;
        if (vmaCreateAllocator(&ai, &vma) != VK_SUCCESS) std::exit(1);
    }
    /// Records, submits and waits
    void Run(const std::function<void(vk::CommandBuffer)>& record) {
        const auto cb = Vk(device.allocateCommandBuffers({.commandPool = pool, .level = vk::CommandBufferLevel::ePrimary, .commandBufferCount = 1}))[0];
        Vk(cb.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit}));
        record(cb);
        Vk(cb.end());
        const vk::CommandBufferSubmitInfo one{.commandBuffer = cb};
        Vk(queue.submit2(vk::SubmitInfo2{.commandBufferInfoCount = 1, .pCommandBufferInfos = &one}));
        Vk(queue.waitIdle());
        device.freeCommandBuffers(pool, cb);
    }
    vk::Image MakeImage(const vk::ImageCreateInfo& info) {
        const VkImageCreateInfo ci = info;
        VmaAllocationCreateInfo a{};
        a.usage = VMA_MEMORY_USAGE_AUTO;
        VkImage i{};
        VmaAllocation kept{};
        if (vmaCreateImage(vma, &ci, &a, &i, &kept, nullptr) != VK_SUCCESS) { std::puts("no memory for an image"); std::exit(1); }
        return i;
    }
    /// Out of nothing into the general layout, where everything here stays
    static void ToGeneral(vk::CommandBuffer cb, vk::Image image, const vk::ImageSubresourceRange& range) {
        const vk::ImageMemoryBarrier2 b{.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands, .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                                        .dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite, .newLayout = vk::ImageLayout::eGeneral, .image = image, .subresourceRange = range};
        cb.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &b});
    }
    static void Everything(vk::CommandBuffer cb) { ///< what is recorded before is visible to all that comes after
        const auto rw = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite;
        const vk::MemoryBarrier2 b{.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands, .srcAccessMask = rw, .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands, .dstAccessMask = rw};
        cb.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &b});
    }

private:
    static VKAPI_ATTR vk::Bool32 VKAPI_CALL OnMessage(vk::DebugUtilsMessageSeverityFlagBitsEXT, vk::DebugUtilsMessageTypeFlagsEXT, const vk::DebugUtilsMessengerCallbackDataEXT* d, void* self) {
        if (++static_cast<Device*>(self)->validation <= 5) std::printf("validation: %.700s\n", d->pMessage);
        return VK_FALSE;
    }
};
} // namespace headless
