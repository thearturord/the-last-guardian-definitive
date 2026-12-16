// SPDX-License-Identifier: GPL-2.0-or-later
// own: the shadow scene draws atlas slot 0 itself, instead of the game's spot pass (exp-shadow-scene S7). Default off.
//   TLG_SHADOW_OWN=1      ours replaces the pass: the game's scan, its draw descriptions and its draws do not run for the view
//   TLG_SHADOW_OWN=check  the same, and on the frames the downstream check asks for (TLG_C8_VERIFY=downstream) the game's pass runs first, then ours over it
// /test_delay?shadow_own=0|1 switches it while the game runs, shadow_parts=<bits> its two parts (below). /shadow_own reports it.
// Every check that can fail is made before anything is submitted. A refusal leaves the whole view to the game's own path, in the same place of the frame.
// Part 1, the game does not prepare the view: when every object it would prepare is one we drew last frame, in the same state, Take leaves it only the
//   objects whose preparation others read (instance groups), and the render thread hands over a few values instead of copies of the context, the device and
//   the list. The game's path cannot draw such a view any more. Should ours refuse it after all, the slot keeps the shadow of the frame before (counted:
//   lost_views) and the game prepares whole views again for a while.
// Part 2, still sections that add nothing to the slot are left out (shadow_scene/hidden.h).
#pragma once
#include <vector>
#include <nlohmann/json_fwd.hpp>
#include "common/types.h"

namespace Core::ShadowOwn {
[[nodiscard]] bool On();
[[nodiscard]] bool CheckOn();
[[nodiscard]] bool Live(); ///< On and not switched off
void SetLive(bool on);
inline constexpr u32 PartPreparation = 1, PartHidden = 2;
void SetParts(u32 bits);
/// The scene thread, scene lock held, before the game prepares light view `view` (its record `frame_view` is set up): true: ours takes the view, and only
/// the objects in `rest` are still to be prepared.
[[nodiscard]] bool Take(u64 scene, u64 view, u64 frame_view, std::vector<u64>& rest);
/// The same thread: what the frame shows, copied out. Only the first light view. `taken`: Take said so; false then: the frame is not ours, prepare it whole.
bool Publish(u64 scene, u64 view, u64 frame_view, bool taken);
/// The render thread: ours took this frame's view (the game's path must not draw it)
[[nodiscard]] bool Owns(u64 frame_view);
struct PassIn {
    u64 frame_view{};
    u64 sampler_object{};     ///< the cutout programs' sampler (context, pixel slot 5)
    float second_reference{}; ///< the pass's constants + 0x1a0
    u64 dsv_view{};           ///< the slot's depth view id
    u32 view_type{};
    u64 check{~u64{0}};   ///< check mode: this frame's number; the game's pass ran before ours
    bool leave_one_out{}; ///< the downstream check's control: our largest section is not drawn (it must show)
};
struct Drawn {
    u32 draws{};
    s64 triangles{};
};
/// The spot worker, inside the pass's place in the stream. True: the slot is cleared and drawn by one job. False: nothing was submitted.
[[nodiscard]] bool Draw(const PassIn& in, Drawn& out);
/// The times of the same view's other parts, for the report: the game's own worker; the preparation; the render thread's hand-over
void NoteOriginal(u64 ns);
void NotePreparation(u64 ns, bool taken);
/// Measuring only: processor time the game's cull of slot 0's view took (`views` 1 once a frame)
void AddGameCull(u64 ns, u64 views);
void NoteHandOver(u64 ns, bool taken);
[[nodiscard]] nlohmann::json Report();
} // namespace Core::ShadowOwn
