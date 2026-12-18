// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <memory>
#include <span>
#include "native/native_vkb_objects.h"

namespace Core::Vkb {
// Validate the entire batch under the deletion lock. The exact binding and
// version must still belong to the planned object. No mapped guest ranges.
// Keeps the handles alive only. Ordering of device writes remains mandatory.
struct DeviceBorrow {
    ContentAsk ask;
    ContentFacts expected;
    vk::ImageView view{}; // actual bound view for an image
};
[[nodiscard]] std::shared_ptr<const void> PinDeviceObjects(std::span<const DeviceBorrow> batch);
} // namespace Core::Vkb
