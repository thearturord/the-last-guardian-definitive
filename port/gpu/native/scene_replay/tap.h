// SPDX-License-Identifier: GPL-2.0-or-later
// tap: compute dispatches for the dataset (recorder.h): what one read and wrote, copied inside its own job right behind it. The native files include this header
// without native/ in their path, so it names nothing of the folder.
#pragma once
#include <atomic>
#include <functional>
#include <span>
#include "common/types.h"
#include "native/shadps4/video_core/renderer_vulkan/vk_common.h"

namespace Core::SceneCapture {
struct TapBinding {
    u64 address{}; ///< in the game's memory (0: ours, made for the dispatch)
    u64 offset{};  ///< of its first byte inside the descriptor's range
    bool written{};
};
struct TapCopy {
    std::function<void(vk::CommandBuffer, std::span<const vk::DescriptorBufferInfo>)> copy; ///< behind the dispatch, in its job, which must not be recorded ahead
    std::function<void()> queued; ///< once the dispatch's job is in the stream: a mark behind it takes its number in stream order (before it, it would take over the
                                  ///< pins of the dispatch's constants). Recording gives no order: it runs on several threads
    explicit operator bool() const { return static_cast<bool>(copy); }
};
extern std::atomic<bool> g_tapping; ///< false unless a capture is in a burst
/// Empty: this dispatch is not wanted
TapCopy TapDispatch(u64 hash, u32 x, u32 y, u32 z, bool async, std::span<const TapBinding> bindings, std::span<const vk::DescriptorBufferInfo> infos);
} // namespace Core::SceneCapture
