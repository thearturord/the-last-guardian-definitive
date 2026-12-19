// SPDX-License-Identifier: GPL-2.0-or-later
// tap: compute dispatches for the dataset (recorder.h): what one read and wrote, copied inside its own job right behind it. The native files include this header
// without native/ in their path, so it names nothing of the folder.
#pragma once
#include <atomic>
#include <functional>
#include <span>
#include <string>
#include "common/types.h"
#include "native/shadps4/video_core/renderer_vulkan/vk_common.h"

namespace Core::SceneCapture {
struct TapBinding {
    u64 address{}; ///< in the game's memory (0: ours, made for the dispatch)
    u64 offset{};  ///< of its first byte inside the descriptor's range
    bool written{};
};
/// Further: a dispatch that is to be run again without the game, bit for bit (TapWhole programs)
struct TapImage {
    u64 view{}; ///< engine view id
    u32 as{};   ///< vk::ImageViewType the module declares
    bool written{};
    vk::ImageView bound{}; ///< actual descriptor view for the borrow audit
};
struct TapRest {
    std::span<const TapImage> images;
    std::span<const std::string> samplers; ///< JSON of what each was made with
    std::span<const u8> push;              ///< the push constants, but for the buffers' offsets: those are 0 in a replay (TapBinding::offset is already taken off)
    u32 push_offsets_at{}, push_offsets{}; ///< where in them those stand, and how many
    std::string module;                    ///< KeepModule's name of the very program
    u32 subgroup{};                        ///< required size (0: none)
    vk::Buffer args;                       ///< indirect: three counts
    u64 args_at{};
    u64 args_address{};
    std::string reference_module; // original when the recorded dispatch ran a replacement
    std::span<const u8> particle_constants{}; // optional CPU publication for comparison to binding 0
    bool particle_owned{};
    vk::DescriptorBufferInfo particle_source{}; // binding 0 before private rebinding and optional staging
};
struct TapCopy {
    std::function<void(vk::CommandBuffer, std::span<const vk::DescriptorBufferInfo>)> before; ///< empty but for such a one: right in front of the dispatch, in its job
    std::function<void(vk::CommandBuffer, std::span<const vk::DescriptorBufferInfo>)> copy; ///< behind the dispatch, in its job, which must not be recorded ahead
    std::function<void()> queued; ///< once the dispatch's job is in the stream: a mark behind it takes its number in stream order (before it, it would take over the
                                  ///< pins of the dispatch's constants). Recording gives no order: it runs on several threads
    explicit operator bool() const { return static_cast<bool>(copy); }
};
extern std::atomic<bool> g_tapping; ///< false unless a capture is in a burst
[[nodiscard]] bool EffectsOn();
/// Empty: this dispatch is not wanted
TapCopy TapDispatch(u64 hash, u32 x, u32 y, u32 z, bool async, std::span<const TapBinding> bindings, std::span<const vk::DescriptorBufferInfo> infos, const TapRest* rest = nullptr);
/// Is this program one of those? (asked at each of its dispatches while tapping)
bool WantsWhole(u64 hash, u32 groups_x);
/// At compile time; "" unless this session captures whole dispatches
std::string KeepModule(std::span<const u32> spv);
/// What one of the backend's samplers was made with (native_vkb_graphics.cpp); "null": not one of them
std::string SamplerJson(vk::Sampler s);
} // namespace Core::SceneCapture
