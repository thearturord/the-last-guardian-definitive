// SPDX-License-Identifier: GPL-2.0-or-later
// capture: the camera's G-buffer in a cave dataset (the second client of scene_replay/recorder.h; TLG_SCENE_CAPTURE=<folder>). It takes the frames the shadow
// client takes, as a pass of its own ("pass": "gbuffer" in frames.jsonl): the whole memory behind the main view's batches and behind the pass, the targets before
// the depth passes, between them and the colour pass, and behind it, what every draw bound (the oracle), and everything the draws read on the device.
// On such a frame the two lists are drawn by this thread, in order and in plain form; no other frame is touched.
#pragma once
#include "common/types.h"

namespace Core::GeometryCapture {
[[nodiscard]] bool On();
[[nodiscard]] bool GroupsOn();
[[nodiscard]] bool EffectsOn();
[[nodiscard]] bool FogDraws();
// Armed only on the captured camera thread immediately after its UI.
[[nodiscard]] bool BeginHdr(u64 ctx);
void EndHdr();
/// The cull's end, scene locked; `frame`: the dataset's number of it
void NoteCull(u64 scene, u64 frame, u64 burst);
/// Behind the batches of a camera view, scene locked
void NoteBatches(u64 view, u64 frame_view);
/// The render thread, GBufferFirst: targets bound and velocity cleared; the depth passes done and the colour targets cleared; the main list drawn
void BeforeDepth(u64 rd, u64 frame_view);
void BeforeColour(u64 rd, u64 frame_view, u64 env_texture, bool velocity);
void MaskStep(u64 view,u64 target,u64 depth,u32 slot,bool shade);
void MaskBoundary(u64 view, u64 attachment, bool before);
enum class Tap { None, Start, Finish };
void Late(u64 view,const char* name,u64 object,u32 mode,Tap tap=Tap::None,bool list=false,bool planned=false);
void ForwardBoundary(u64 rd, u64 view, bool second, bool after);
void After(u64 rd, u64 frame_view);
} // namespace Core::GeometryCapture
