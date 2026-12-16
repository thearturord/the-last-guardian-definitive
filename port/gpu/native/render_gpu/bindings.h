// SPDX-License-Identifier: GPL-2.0-or-later
// render_gpu: the Vulkan side every native pass shares. It knows no engine object, no frame stream and no pass: names become these bindings at the caller.
#pragma once
#include "native/shadps4/video_core/renderer_vulkan/vk_common.h" // (the port's Vulkan configuration: before any other Vulkan header)
#include "render_core/core.h"

namespace render::gpu {
struct BufferBinding {
    vk::Buffer buffer{};
    vk::DeviceSize offset{}, bytes{};
};
struct ImageBinding {
    vk::Image image{};
    vk::ImageView view{};
    vk::ImageLayout layout{vk::ImageLayout::eGeneral};
};
/// One mip and layer of an image kept in the general layout
struct SlotImage {
    vk::Image image{};
    u32 mip{}, layer{};
};
} // namespace render::gpu
