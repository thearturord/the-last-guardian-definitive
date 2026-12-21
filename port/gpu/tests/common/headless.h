// SPDX-License-Identifier: GPL-2.0-or-later
// headless: a Vulkan device without a window for the offline tools and tests, with what the native passes need, and the validation layer when it is asked for.
#pragma once
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <utility>
#include <vector>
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
enum class Programs { Ours, Materials }; ///< Materials: also what the game's own recompiled programs ask for (as the port's device has it)
struct Device {
    vk::Instance instance;
    vk::PhysicalDevice gpu;
    vk::Device device;
    vk::Queue queue;
    vk::CommandPool pool;
    VmaAllocator vma{};
    int validation{}; ///< messages so far
    bool expectReadAfterWrite{}; ///< record-only negative control
    int readAfterWrite{};

    std::uint32_t computeFamily{};
    // Only the explicit dual-queue replay can opt in. Both indices must
    // outlive every call to the allocator.
    std::array<std::uint32_t, 2> sharedFamilies{};
    template<class Info> void Share(Info& ci) const {
        if (sharedFamilies[1]) {
            ci.sharingMode = VK_SHARING_MODE_CONCURRENT;
            ci.queueFamilyIndexCount = 2;
            ci.pQueueFamilyIndices = sharedFamilies.data();
        }
    }
    void Open(Pick pick, bool validate, Programs programs = Programs::Ours, bool shaderHazards = false, bool separateCompute = false) {
        static vk::detail::DynamicLoader loader;
        VULKAN_HPP_DEFAULT_DISPATCHER.init(loader.getProcAddress<PFN_vkGetInstanceProcAddr>("vkGetInstanceProcAddr"));
        const vk::ApplicationInfo app{.apiVersion = VK_API_VERSION_1_3};
        const char* layer = "VK_LAYER_KHRONOS_validation";
        const char* extensions[] = {"VK_EXT_debug_utils", "VK_EXT_layer_settings"};
        // Same opt-in shader access checks as tests/render_core/referee/khronos.cpp.
        const VkBool32 yes = VK_TRUE;
        const vk::LayerSettingEXT settings[] = {
            {layer, "validate_sync", vk::LayerSettingTypeEXT::eBool32, 1, &yes},
            {layer, "syncval_shader_accesses_heuristic", vk::LayerSettingTypeEXT::eBool32, 1, &yes},
            {layer, "syncval_full_validation", vk::LayerSettingTypeEXT::eBool32, 1, &yes}};
        const vk::LayerSettingsCreateInfoEXT full{.settingCount = 3, .pSettings = settings};
        const std::array<vk::ValidationFeatureEnableEXT, 1> sync{vk::ValidationFeatureEnableEXT::eSynchronizationValidation};
        const vk::ValidationFeaturesEXT more{.enabledValidationFeatureCount = 1, .pEnabledValidationFeatures = sync.data()};
        const std::uint32_t n = validate ? 1 : 0;
        const void* options = shaderHazards ? static_cast<const void*>(&full) : &more;
        instance = Vk(vk::createInstance({.pNext = validate ? options : nullptr, .pApplicationInfo = &app, .enabledLayerCount = n, .ppEnabledLayerNames = &layer, .enabledExtensionCount = shaderHazards ? 2*n : n, .ppEnabledExtensionNames = extensions}));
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
        std::array<vk::DeviceQueueCreateInfo, 2> queues{q, q};
        if (separateCompute) {
            const auto families = gpu.getQueueFamilyProperties();
            for (std::uint32_t i = 1; i < families.size(); ++i) {
                if (families[i].queueCount && (families[i].queueFlags & vk::QueueFlagBits::eCompute) &&
                    families[i].timestampValidBits == 64) { computeFamily = i; break; }
            }
            if (!computeFamily || families[0].timestampValidBits != 64) {
                std::puts("no separate compute family with compatible timestamps");
                std::exit(2);
            }
            queues[1].queueFamilyIndex = computeFamily;
        }
        const bool materials = programs == Programs::Materials;
        std::vector<const char*> ext{VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME, VK_EXT_DEPTH_CLIP_ENABLE_EXTENSION_NAME};
        if (materials) {
            for (const char* e : {VK_EXT_ROBUSTNESS_2_EXTENSION_NAME, VK_EXT_PROVOKING_VERTEX_EXTENSION_NAME, VK_EXT_DEPTH_CLIP_CONTROL_EXTENSION_NAME}) ext.push_back(e);
            for (const auto& x : Vk(gpu.enumerateDeviceExtensionProperties())) for (const char* e : {VK_AMD_SHADER_EXPLICIT_VERTEX_PARAMETER_EXTENSION_NAME, VK_AMD_SHADER_IMAGE_LOAD_STORE_LOD_EXTENSION_NAME, VK_KHR_WORKGROUP_MEMORY_EXPLICIT_LAYOUT_EXTENSION_NAME}) if (std::strcmp(x.extensionName, e) == 0) ext.push_back(e);
        }
        const vk::PhysicalDeviceFeatures has = gpu.getFeatures();
        vk::PhysicalDeviceRobustness2FeaturesEXT robust{.robustBufferAccess2 = true, .robustImageAccess2 = true, .nullDescriptor = true};
        vk::PhysicalDeviceProvokingVertexFeaturesEXT provoking{.pNext = &robust, .provokingVertexLast = true};
        vk::PhysicalDeviceDepthClipControlFeaturesEXT control{.pNext = &provoking, .depthClipControl = true};
        // (the game's programs that share memory within a group: tile cull, occlusion)
        const bool shared = std::any_of(ext.begin(), ext.end(), [](const char* e) { return std::strcmp(e, VK_KHR_WORKGROUP_MEMORY_EXPLICIT_LAYOUT_EXTENSION_NAME) == 0; });
        vk::PhysicalDeviceWorkgroupMemoryExplicitLayoutFeaturesKHR groups{.pNext = &control, .workgroupMemoryExplicitLayout = true, .workgroupMemoryExplicitLayoutScalarBlockLayout = true, .workgroupMemoryExplicitLayout8BitAccess = true, .workgroupMemoryExplicitLayout16BitAccess = true};
        vk::PhysicalDeviceVulkan12Features v12{.pNext = shared ? static_cast<void*>(&groups) : &control, .storageBuffer8BitAccess = true, .shaderInt8 = true};
        vk::PhysicalDeviceDepthClipEnableFeaturesEXT clip{.pNext = materials ? &v12 : nullptr, .depthClipEnable = true};
        vk::PhysicalDeviceVulkan13Features v13{.pNext = &clip, .shaderDemoteToHelperInvocation = true, .subgroupSizeControl = materials, .synchronization2 = true, .dynamicRendering = true, .maintenance4 = materials};
        vk::PhysicalDeviceVulkan11Features v11{.pNext = &v13, .storageBuffer16BitAccess = materials, .shaderDrawParameters = true};
        vk::PhysicalDeviceFeatures2 features{.pNext = &v11, .features = {.sampleRateShading = true, .depthClamp = true, .samplerAnisotropy = has.samplerAnisotropy, .textureCompressionBC = has.textureCompressionBC}};
        if (materials) features.features.robustBufferAccess = features.features.independentBlend = features.features.shaderInt64 = features.features.shaderInt16 = true;
        if (materials) features.features.shaderStorageImageReadWithoutFormat = has.shaderStorageImageReadWithoutFormat, features.features.shaderStorageImageWriteWithoutFormat = has.shaderStorageImageWriteWithoutFormat,
                       features.features.shaderStorageImageExtendedFormats = has.shaderStorageImageExtendedFormats, features.features.shaderImageGatherExtended = has.shaderImageGatherExtended;
        device = Vk(gpu.createDevice({.pNext = &features, .queueCreateInfoCount = separateCompute ? 2u : 1u, .pQueueCreateInfos = queues.data(), .enabledExtensionCount = static_cast<std::uint32_t>(ext.size()), .ppEnabledExtensionNames = ext.data()}));
        VULKAN_HPP_DEFAULT_DISPATCHER.init(device);
        queue = device.getQueue(0, 0), pool = Vk(device.createCommandPool({.queueFamilyIndex = 0}));
        VmaVulkanFunctions fn{};
        fn.vkGetInstanceProcAddr = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetInstanceProcAddr, fn.vkGetDeviceProcAddr = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceProcAddr;
        VmaAllocatorCreateInfo ai{};
        ai.physicalDevice = gpu, ai.device = device, ai.instance = instance, ai.vulkanApiVersion = VK_API_VERSION_1_3, ai.pVulkanFunctions = &fn;
        if (vmaCreateAllocator(&ai, &vma) != VK_SUCCESS) std::exit(1);
    }
    /// Records only. The validation layer judges what is in one command buffer while it is recorded: for commands that are wrong on purpose, which no device should be given
    void Rehearse(const std::function<void(vk::CommandBuffer)>& record) {
        const auto cb = Vk(device.allocateCommandBuffers({.commandPool = pool, .level = vk::CommandBufferLevel::ePrimary, .commandBufferCount = 1}))[0];
        Vk(cb.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit}));
        record(cb);
        Vk(cb.end());
        device.freeCommandBuffers(pool, cb);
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
        VkImageCreateInfo ci = info;
        Share(ci);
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
        auto& device = *static_cast<Device*>(self);
        if (device.expectReadAfterWrite && d->pMessageIdName && std::strstr(d->pMessageIdName, "SYNC-HAZARD-READ-AFTER-WRITE")) {
            ++device.readAfterWrite;
            return VK_FALSE;
        }
        if (++device.validation <= 5) std::printf("validation: %.700s\n", d->pMessage);
        return VK_FALSE;
    }
};
} // namespace headless
