// SPDX-License-Identifier: GPL-2.0-or-later
// live: feeds one running spotlight view into the shadow scene and compares our depth image of it with the game's (exp-shadow-scene S6).
// Default off: TLG_SHADOW_LIVE=<output folder> (needs TLG_C8_MODE=verify TLG_C8_PASSES=spot, where the game's own path draws every slot). It reads game
// memory under NativeDraw::GuardedCall, writes none of it, changes no decision and never touches an image of the game's: ours is drawn into its own.
// One JSON line per comparison in <folder>/comparisons.jsonl.
//   TLG_SHADOW_LIVE_AFTER (150) uncached light views seen before the first, _EVERY (30) sampled one in so many, _CAP (12) comparisons in all,
//   TLG_SHADOW_LIVE_DUMP (2): that many differing comparisons also leave their three images (float32, 2048 x 2048)
#pragma once
#include <array>
#include <limits>
#include <vector>
#include "common/types.h"

namespace Core::ShadowLive {
[[nodiscard]] bool On();
/// End of CullViews (scene lock held, lists sorted): the sampled light view's objects, occluders and the engine's own selection
void NoteCull(u64 scene);
/// After AddBatches of light view `view` into the frame view record: the light camera, the list split, the transforms the engine's constants were made of
void NoteBatches(u64 view, u64 frame_view);
/// One draw the engine's path issued into the slot, as its description names it (addresses are names, except where read again under the guard)
struct EngineDraw {
    u32 kind{}, count{}, first{}, args_offset{};
    u64 record{}, batch{}, material{}, vs{}, ps{};
    u64 texture{};          ///< the view in the first pixel slot its shader reads (its object)
    u32 texture_slot{~0u};
    u64 sampler{};          ///< and in the first sampler slot it reads
    u32 sampler_slot{~0u};
    const void* fixed{};    ///< VkbVulkan::FixedState
    // reported only, against ours: the constant slots its vertex shader reads, and vector 1 z of slot 12 as the game's path bound it (NaN: not bound)
    u32 constant_slots{};
    float slot12_z1{std::numeric_limits<float>::quiet_NaN()};
    u64 material_buffer{};                         ///< the constant buffer object bound to slot 2 at the draw (0: none)
    std::vector<std::pair<u32, u64>> vertex_views; ///< the shader resource slots its vertex shader reads, with the views the game bound
};
/// The spot worker, inside the slot's place in the frame stream, after every draw of the game's own path: `frame_view` names the view (NoteBatches),
/// `pass_samplers` the pixel samplers (16 slots) of the context the pass was handed over with, `pass_block` the pass's constants (the render device copy + 0x2910), `dsv_view` the slot's depth view id
void NoteSpot(u64 frame_view, u32 view_type, u64 pass_block, u64 dsv_view, const std::array<u64, 16>& pass_samplers, const std::vector<EngineDraw>& draws, u32 described, u32 not_issued, bool faulted);
} // namespace Core::ShadowLive
