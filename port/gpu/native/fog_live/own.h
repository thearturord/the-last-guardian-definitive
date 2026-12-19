// SPDX-License-Identifier: GPL-2.0-or-later
// The volumetric fog of the main view as our own stage (M4). Default off.
//   TLG_M4_FOG=1      the stage's three dispatches are ours: the light volume (S15, shadowed lights) and its two followers
//                     (S22, compute branch), described from the frame's facts, planned by the frame planner (frame_passes/fog.h)
//                     and issued through the typed entry as dispatches of the game's async compute context, in the game's
//                     order and in its queue's scope. Work still goes to the GPU only at that queue's submit (issue 74).
//                     Whatever is refused is issued by the game's code in the same frame: nothing is lost and nothing is
//                     issued twice. Live: /test_delay?m4_fog=0|1 hands the stage to the game or to us (one launch, both arms).
//   TLG_M4_FOG_EXERCISE=1   In own mode only, discard one privately staged dispatch every eighth frame,
//                            rotating through the three sites. The game must resume at that dispatch.
//   TLG_M4_FOG=check  the game issues the stage. Every TLG_M4_FOG_EVERY-th frame (default 4) ours is described beside it,
//                     each description is compared with the game's dispatch (canonical records), then ours is run a second
//                     time from the same contents and the volume (all 128 slices) and both pictures are compared texel by
//                     texel (the stream's output check, on the async queue). TLG_M4_FOG_CONTROL (bits, stage.h Fault:
//                     1 short volume, 2 swapped shadow maps, 4 the rasterize reads the previous volume) changes ours on
//                     purpose in every second check: the check must report it.
// What is ours: which dispatches, their order, group counts, every resource slot the programs read, and the private copy of
// the volume constants (16 bytes, CB 12).
// What is still the game's: the storage of every picture, volume and buffer; the contents of the view, light and post blocks
// (engine buffers, bound as the game binds them, in the same place in the stream) and of the two light tables; the shaders;
// the async context's layout words, samplers and the calls that set it; the history index flip; the submit.
#pragma once
#include <nlohmann/json_fwd.hpp>
#include "common/types.h"

namespace Core::FogOwn {
/// 0 off, 1 ours, 2 check (TLG_M4_FOG, read once)
[[nodiscard]] int Mode();
/// Before the S15 branch decision, including plain, disabled and legacy views.
void BeginView();
/// S15, shadowed branch, the async context `jcc` holding the volume's state as the game's code just set it, in place of its
/// dispatch. `env` the view's env set (its + 0x50: the history pair), `cs` the shader the game set, `views` the twelve SRVs as
/// the translated S15 built them (rsp + 0x860), `x`, `y` the game's groups. True: ours was issued (not to be issued again).
[[nodiscard]] bool Volume(u64 rd, u64 jcc, u64 env, u64 cs, const u64* views, u32 x, u32 y);
/// Right after the volume's site (the game's dispatch or ours): check mode compares here
void VolumeDone();
/// S22, compute branch, in place of its dispatch `step` (1 rasterize, 2 aberration). `env` the env set, `depth` the depth
/// view it reads. True: ours was issued.
[[nodiscard]] bool Follower(u32 step, u64 rd, u64 jcc, u64 env, u64 cs, u64 depth, u32 x, u32 y);
/// Right after the aberration's site: check mode compares here, the frame's stage is counted
void FollowersDone();
[[nodiscard]] nlohmann::json Report();
} // namespace Core::FogOwn
