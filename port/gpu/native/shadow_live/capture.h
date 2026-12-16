// SPDX-License-Identifier: GPL-2.0-or-later
// capture: the spotlight view's client of the scene recorder (scene_replay/recorder.h; TLG_SCENE_CAPTURE=<folder>). It decides which frames are taken, reads the
// view at the three moments of the live path through a trace, and adds what a replay is held against: the facts and commands as the running game had them, the
// engine's selection and draws, and the game's own depth image of the slot. Needs TLG_C8_MODE=verify TLG_C8_PASSES=spot, where the game's path draws the slot.
//   TLG_SCENE_CAPTURE_AFTER (60) light views before the memory is read for the first time, _CASTERS (200) the first burst starts once the engine selects so many,
//   _FRAMES (6) consecutive frames in a burst, _BURSTS (3), _GAP (90) views between two
#pragma once
#include "live.h" // (beside this file: the native files include this one without native/ in their path)

namespace Core::ShadowCapture {
[[nodiscard]] bool On();
void NoteCull(u64 scene);
void NoteBatches(u64 view, u64 frame_view);
void NoteSpot(u64 frame_view, u32 view_type, u64 pass_block, u64 dsv_view, const std::array<u64, 16>& pass_samplers, const std::vector<Core::ShadowLive::EngineDraw>& draws, u32 not_issued, bool faulted);
/// Another client's pass of a taken frame is on its way: the capture does not end before it is released
void Hold();
void Release();
} // namespace Core::ShadowCapture
