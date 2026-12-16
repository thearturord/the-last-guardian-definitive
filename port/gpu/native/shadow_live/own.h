// SPDX-License-Identifier: GPL-2.0-or-later
// own: the shadow scene draws atlas slot 0 itself, instead of the game's spot pass (exp-shadow-scene S7). Default off.
//   TLG_SHADOW_OWN=1      ours replaces the pass: the game's scan, its draw descriptions and its draws do not run for the view
//   TLG_SHADOW_OWN=check  the same, and on the frames the downstream check asks for (TLG_C8_VERIFY=downstream) the game's pass runs first, then ours over it
// /test_delay?shadow_own=0|1 switches it while the game runs. /shadow_own reports it.
// Every check that can fail is made before anything is submitted. A refusal leaves the whole view to the game's own path, in the same place of the frame.
#pragma once
#include <nlohmann/json_fwd.hpp>
#include "common/types.h"

namespace Core::ShadowOwn {
[[nodiscard]] bool On();
[[nodiscard]] bool CheckOn();
[[nodiscard]] bool Live(); ///< On and not switched off
void SetLive(bool on);
/// The scene thread, scene lock held, after AddBatches of light view `view` into `frame_view`: what the frame shows, copied out. Only the first light view.
void Publish(u64 scene, u64 view, u64 frame_view);
struct PassIn {
    u64 frame_view{}, context{}; ///< the frame view; the device context as the pass was handed over (a copy)
    u64 pass_block{};            ///< the pass's constants
    u64 dsv_view{};              ///< the slot's depth view id
    u32 view_type{};
    bool leave_one_out{}; ///< the downstream check's control: our largest section is not drawn (it must show)
};
struct Drawn {
    u32 draws{};
    s64 triangles{};
};
/// The spot worker, inside the pass's place in the stream. True: the slot is cleared and drawn by one job. False: nothing was submitted.
[[nodiscard]] bool Draw(const PassIn& in, Drawn& out);
/// The game's own worker time for the same view (for the report)
void NoteOriginal(u64 ns);
[[nodiscard]] nlohmann::json Report();
} // namespace Core::ShadowOwn
