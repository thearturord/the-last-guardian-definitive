// SPDX-License-Identifier: GPL-2.0-or-later
// own: the geometry scene in the running game, default off.
//   TLG_GBUFFER_OWN=check   the game draws its G-buffer; on every TLG_GBUFFER_EVERY-th frame (default 8) ours is drawn behind it into images of its own, from the
//                           same cleared targets, and both are compared bit for bit: one line each in TLG_GBUFFER_LOG (a file; default: none, /gbuffer_own only)
//   TLG_GBUFFER_OWN=1       ours replaces the game's depth lists and main list of the camera. A frame that is not planned, for whatever reason, is the game's
// /test_delay?gbuffer_own=0|1|check switches while the game runs, gbuffer_fault=<bits> makes it wrong (geometry_live/plan.h) or refuse (16). /gbuffer_own reports.
// A frame:
//   scene thread, scene locked     Publish: the frame's facts copied (reader.h ReadFrame)
//   planner thread                 persistent scene, selection, plan, finished commands
//   render thread, at the pass     Begin: plan there, rings, targets, everything findable? Then Draw (ours) or After (compared)
//   resolver and recording thread  buffers as they are in the stream then; the draws
// The game prepares its batches all the same: later passes read them.
#pragma once
#include <array>
#include <string_view>
#include <vector>
#include "common/types.h"

namespace Core::GeometryOwn {
/// The module was asked for at the start (programs are kept as they are made). One relaxed look
[[nodiscard]] bool On();
void SetMode(std::string_view mode);
void SetFaults(u32 bits);
/// A recompiled material program as the backend made it. (The native files include this header without native/ in their path, so it names nothing of the folder)
struct Program {
    enum class Reads : u32 { Constants, Stream, Nothing };
    struct Stage {
        u64 hash{};
        std::vector<u32> spirv;
        std::vector<std::pair<Reads, u32>> buffers; ///< and the engine's slot
        std::vector<u32> images, samplers;          ///< slots
    };
    Stage vertex, pixel; ///< pixel without code: depth only
    bool instanced{};
    std::vector<u32> colour_formats; ///< VkFormat
    u32 depth_format{};
    bool depth_clamp{}, depth_clip{}, negative_one_to_one{}, provoking_first{};
};
void KeepProgram(Program&& program);
void RefuseProgram(const char* why);
void Publish(u64 scene, u64 cull_view, u64 frame_view);
/// The render thread, GBufferFirst: targets bound, velocity cleared. True: ours draws this frame, the game's depth lists and main list are not to be drawn
[[nodiscard]] bool Begin(u64 render_device, u64 frame_view);
/// The colour targets are cleared. `triangles`, `draws`: for the device's counters
struct Counted { u32 draws{}; u64 triangles{}; };
Counted Draw(); ///< after Begin said true
void BeforeColour();
void After();
/// Behind the pass, whoever drew it: the device context as it was left, every 16th frame into TLG_GBUFFER_STATE (a file; tests: the two paths must leave it alike)
void NoteState(u64 render_device, bool ours);
} // namespace Core::GeometryOwn
