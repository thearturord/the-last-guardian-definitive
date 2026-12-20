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
// Non-blocking sample at a graphics release. A single ticket covers the
// matching objects in the whole group. Unmatched entries are never pinned.
struct CutRead {
    DeviceBorrow binding{};
    u64 at_cut{};
    enum : u32 { Matched=1, Watched=2, Changed=4, Rebound=8, Busy=16, Unknown=32 };
    u32 flags{};
};
[[nodiscard]] std::shared_ptr<const void> TryPinCut(std::span<CutRead> reads);
} // namespace Core::Vkb
