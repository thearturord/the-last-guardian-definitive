// SPDX-License-Identifier: GPL-2.0-or-later
// Shadow scene census (exp-shadow-scene S4a, read-only, default off: TLG_SHADOW_CENSUS_DIR=<folder>). Observes the uncached spotlight shadow at three points
// and writes JSON lines for offline replay: the light views' cull inputs and output (end of CullViews), the frame view's list split (SceneSnapshot after
// AddBatches) and the described spot draws (C8c build, verify mode: the game's own path draws). It writes nothing to game memory and changes no decision;
// every read runs under NativeDraw::GuardedCall (a fault drops the record and is counted).
#pragma once
#include <string>
#include <vector>
#include "common/types.h"

namespace Core::ShadowCensus {
[[nodiscard]] bool On();
/// The translation cache's name of a shader object's program (reads the game's memory: under the guard); 0: not found
[[nodiscard]] u64 ShaderHash(u64 object);
/// End of CullViews (scene lock held, jobs done, lists sorted): every uncached light view of the scene's light chain (scene + 0x1bb38)
void NoteCull(u64 scene);
/// SceneSnapshot, after AddBatches of light view `view` into the frame view record `frame_view` (fd + 0x31e20)
void NoteBatches(u64 view, u64 frame_view);
/// One described spot draw (C8c), as plain values
struct Draw {
    u32 kind{}, count{}, first{}, instances{}, args_offset{};
    u64 args{}, index_view{};
    u32 index_format{}, index_type{};
    u64 vs{}, ps{};
    const void* fixed{}; ///< VkbVulkan::FixedState (interned: the pointer identifies the state)
    u64 record{}, batch{}, material{};
    s32 triangles{};
    std::vector<std::pair<u8, u64>> srv0; ///< stage 0 shader resource views (slot, object)
    u32 ps_srv{}, ps_samplers{};
    std::vector<u8> group_data; ///< the group's owned constant bytes (sampled: the first draws of each group object only)
};
void NoteSpot(u32 view, u32 slot, u32 coverage_kind, u32 view_type, u64 desc, const std::vector<Draw>& draws);
/// A spot instance the C8c candidate was not built for (cached light view, border scale, live switch, family off) or whose build failed
void NoteSpotSkipped(const char* why, u32 view, u32 coverage_kind);
} // namespace Core::ShadowCensus
