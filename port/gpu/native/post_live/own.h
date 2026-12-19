// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "common/types.h"
#include <nlohmann/json_fwd.hpp>
namespace frame_passes { struct FinishInputs; }

namespace Core::PostOwn {
int Mode();
bool WatchDisplay();
void WatchAa(u64 device, u64 view, u64 ctx, const frame_passes::FinishInputs& in,
             const u64* inputs, const u64* outputs, const u64* vertex, const u64* pixel);
void WatchDraw(u64 ctx, u64 smaa);
bool DisplayDraw(u64 ctx, u64 smaa, u64 global);
void DisplayReferenceDone();
void WatchOverlays(u64 device, u64 view);
void WatchHdr(u64 device, u64 view, u64 globalDevice, bool c8);
void WatchHdrEnd(u32 attachmentFormat);
// S23 publishes colour and depth for the next S5. S24 and S25
// consume that picture before the new async work reaches the stream.
void BeginScene(u64 device, u64 context, u64 view);
void Lit(u64 device, u64 colour, u64 depth);
void AntiAlias(u64 device, u64 source, u64 target, u32 mode);
struct Inputs {
    u64 device, context, view, post;
    u64 lit, depth, motion, fog, remap0, remap1;
    u32 mode, flags, second;
};
void Prepare(const Inputs& in);
void Pyramid(const u64* inputs, u32 wide);
// False leaves this dispatch with the existing context, including its side effects.
[[nodiscard]] bool Dispatch(u32 step, u64 shader, u32 x, u32 y);
void AfterGame();
nlohmann::json Report();
} // namespace Core::PostOwn
