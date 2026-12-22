// SPDX-License-Identifier: GPL-2.0-or-later
// own: the geometry scene in the running game, default off.
//   TLG_GBUFFER_OWN=check   the game draws its G-buffer; on every TLG_GBUFFER_EVERY-th frame (default 8) ours is drawn behind it into images of its own, from the
//                           same cleared targets, and both are compared bit for bit: one line each in TLG_GBUFFER_LOG (a file; default: none, /gbuffer_own only)
//   TLG_GBUFFER_OWN=1       ours replaces the game's depth lists and main list of the camera. A frame that is not planned, for whatever reason, is the game's
//   TLG_GBUFFER_OWN=verify  as 1, but every TLG_GBUFFER_EVERY-th frame is compared: planned while the game's preparation is missing, as always, which is then completed
//                           (before the scene goes on), so that the game can draw the frame first
//   TLG_GBUFFER_PARTS       1 the game leaves out the preparation nobody but this pass reads, 2 the facts are read on the planner's thread (1 needs 2). Default 3.
//                           4 (tests) a frame read that early is read again when the scene thread is through with the view, and compared: /gbuffer_own read_twice
// /test_delay?gbuffer_own=0|1|check|verify switches while the game runs, gbuffer_parts=<bits>, gbuffer_fault=<bits> (geometry_live/plan.h). /gbuffer_own reports.
// A frame:
//   scene thread, scene locked     Look: which objects need no preparation; the planner starts to read. Take: the game's loop over the list leaves them out. Ready: the
//                                  camera's record is written. Settle: everything is read and the planner's word is final; if it is no, the preparation is completed now
//   planner thread                 persistent scene, selection, plan, finished commands
//   render thread, at the pass     Begin: plan there, rings, targets? Then Draw (ours) or After (compared). A frame the game did not prepare is always ours
//   resolver and recording thread  buffers as they are in the stream then; the draws
#pragma once
#include "pose_blend.h"
#include <array>
#include <functional>
#include "native/lighting/exit_state.h"
#include <string_view>
#include <vector>
#include "common/types.h"

namespace Core::GeometryOwn {
/// One optional value-only task behind camera work. Caller must have an inline fallback.
bool TryPlanValues(std::function<void()> work);
/// The module was asked for at the start (programs are kept as they are made). One relaxed look
[[nodiscard]] bool On();
// S6 after the early depth copy. Only a fully prepared real draw returns true.
// EndForwardDepth follows the original pass when doing a private comparison.
bool BeginForwardDepth(u64 rd, u64 camera, u64 dsv);
void EndForwardDepth();
bool ForwardColourOn();
bool LeadingOn();
void BeginLeading(u64 rd,u64 camera,u64 env);
void EndLeading();
[[nodiscard]] bool BeginForwardColour(u64 rd,u64 camera,u64 env);
void EndForwardColour();
// Render thread only. Bound to a single invocation of Begin and reset at
// the next camera, even if the game reuses the same address.
const lighting::GeometryExit* ExitFor(u64 frame_view);
void SetMode(std::string_view mode);
void SetFaults(u32 bits);
void SetParts(u32 bits);
/// A recompiled material program as the backend made it. (The native files include this header without native/ in their path, so it names nothing of the folder)
struct Program {
    enum class Reads : u32 { Constants, Stream, Nothing, Flat, Literal };
    struct Stage {
        u64 hash{};
        u64 literal{};
        std::vector<u32> spirv;
        std::vector<std::pair<Reads, u32>> buffers; ///< and the engine's slot
        std::vector<u32> image_types;
        std::vector<u32> images, samplers;          ///< slots
    };
    Stage vertex, pixel; ///< pixel without code: depth only
    bool instanced{},leading{},vertices{};
    std::vector<u32> colour_formats; ///< VkFormat
    u32 depth_format{};
    bool depth_clamp{}, depth_clip{}, negative_one_to_one{}, provoking_first{};
};
void KeepProgram(Program&& program);
void KeepForward(Program&& program);
void RefuseProgram(const char* why);
/// The scene thread, in this order, scene locked from the first to the last. `cull_view`: the camera's
void Look(u64 scene, u64 cull_view);
/// True: of the view's first list only the places in `prepare` are to be prepared, in this order
[[nodiscard]] bool Take(std::vector<u32>& prepare);
/// Behind all lists; `foreign`: one of the others left batches in the main list or the early one. Also what makes the record's older frame unfindable: call it whatever the mode
void Ready(u64 scene, u64 cull_view, u64 frame_view, bool foreign);
/// True: these places are to be prepared after all, and the main list put in the view's order again
[[nodiscard]] bool Settle(std::vector<u32>& complete);
void NoteCompletion(u64 nanoseconds);
/// The skinned models the step's camera showed, for its extra picture. `frame_view` not 0: of the step that is drawn next (its plan is waited for)
void SkinnedPairs(std::vector<PoseBlend::Pair>& out, u64 frame_view = 0);
/// The render thread, GBufferFirst: targets bound, velocity cleared. True: ours draws this frame, the game's depth lists and main list are not to be drawn
[[nodiscard]] bool Begin(u64 render_device, u64 frame_view);
/// The colour targets are cleared. `triangles`, `draws`: for the device's counters
struct Counted { u32 draws{}; u64 triangles{}; };
Counted Draw(); ///< after Begin said true
void BeforeColour();
void After();
/// The scene thread's own work on the camera's view, in parts (nanoseconds into /gbuffer_own; only while the module is there)
enum class Part : u32 { ViewAndLights, MainList, OtherLists, BehindLists, Tail, Before, Count };
void NotePart(Part part, u64 nanoseconds);
/// Behind the pass, whoever drew it: the device context as it was left, every 16th frame into TLG_GBUFFER_STATE (a file; tests: the two paths must leave it alike)
void NoteState(u64 render_device, bool ours);
} // namespace Core::GeometryOwn
