// SPDX-License-Identifier: GPL-2.0-or-later
// The ambient occlusion of the main view as our own stage (M4). Default off.
//   TLG_M4_AO=1       the stage's seven commands are ours: described from the frame's facts, planned by the frame planner
//                     (frame_passes/occlusion.h) and issued through the typed entries, in the game's order and on the game's
//                     queue. Work still goes to the GPU only at the game's submit (issue 74). Whatever is refused is issued
//                     by the game's code in the same frame: nothing is lost and nothing is issued twice.
//                     Live: /test_delay?m4_ao=0|1 hands the stage to the game or to us (one launch, both arms).
//   TLG_M4_AO_EXERCISE=1   In own mode only, discard a staged command every eighth stage, rotating through
//                           all seven sites. The game must resume at that command in the same frame.
//   TLG_M4_AO=check   the game issues the stage. Every TLG_M4_AO_EVERY-th stage (default 4) ours is described beside it, each
//                     description is compared with the game's command (canonical records), then ours is run a second time
//                     from the same contents and the six targets are compared texel by texel (the stream's output check).
//                     TLG_M4_AO_CONTROL=1|2 changes ours on purpose in every second check (1: no second blur, 2: the last
//                     draw reads the half-blurred picture): the check must report it.
// What is ours: which commands, their order, group counts, bindings, targets and the private copy of the constants.
// What is still the game's: the storage of every picture and buffer, the constants' contents (built by the translated
// S17a), the shaders (content), the samplers and blocks left in the device context by earlier stages, and the submit.
#pragma once
#include <nlohmann/json_fwd.hpp>
#include "common/types.h"

namespace Core::OcclusionOwn {
/// 0 off, 1 ours, 2 check (TLG_M4_AO, read once)
[[nodiscard]] int Mode();
/// Test input for the five-command branch. Only in private check mode on
/// checked frames. The original and the candidate see the same zero count.
s32 ReferenceSamples(s32 actual);
/// S17a, around its depth downsample (the transparent pass's downsample is not this stage's)
void Arm(u64 rd, u64 env_texture);
void HalfDepthDone();
/// In the downsample, the context holding the draw's state, in place of the draw. True: ours was issued (not to be issued again).
[[nodiscard]] bool HalfDepth(u64 rd, u64 ctx, u64 target, u64 source, u32 w, u32 h);
/// S17b, once its resources exist and its constants were sent, before the first of its six commands
void Begin(u64 rd, u64 fog, u64 env_texture, s32 samples, u32 shadowed);
enum class Step : u32 { TileCull, Capsules, Screen, BlurX, BlurY, Lighting };
/// At the site of one of the six, the context holding what the game's command would read. True: ours was issued.
[[nodiscard]] bool Issue(Step step);
/// S17b's end (the check runs here)
void End();
/// The stage is left to code that does not come back here
void Abandon();
[[nodiscard]] nlohmann::json Report();
} // namespace Core::OcclusionOwn
