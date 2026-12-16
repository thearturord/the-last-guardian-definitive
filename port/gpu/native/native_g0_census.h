// SPDX-License-Identifier: GPL-2.0-or-later
// G0 of the GPU-driven shadow plan (documents/native plan/gpu-driven-shadows.md), 2026-12-12, test only (TLG_G0_CENSUS=1, endpoint /g0_census, ?reset=1):
// per pass class (shadow / depth / G-buffer / other) the draws as recorded, how many indirect draws they would become when grouped by pipeline and dynamic
// state (and by index buffer), the state changes recorded today, the draws that cannot join (plain draws with their own descriptor push), and the CPU time of the
// capture (engine call -> record), the resolver and the recording threads per class.
#pragma once

#include "common/types.h"

namespace Core::Vkb::Stream {
struct Pass;
}

namespace Core::G0Census {

enum Class : u8 { Shadow = 0, Depth = 1, GBuffer = 2, Other = 3, Classes = 4, Untagged = 0xff };

bool On();
/// The class of the engine context's bound targets (capture side): a depth target of the shadow cascades or the spot atlas -> Shadow
u8 ClassOfCtx(u64 ctx);
/// The class of a recorded pass: depth only and square -> Shadow, depth only -> Depth, 3 or more colours -> GBuffer
u8 ClassOfPass(const Core::Vkb::Stream::Pass& pass);
/// The class of the draw being captured on this thread (DrawImpl); jobs enqueued meanwhile take it
void SetCurrent(u8 cls);
u8 Current();
void NoteCapture(u8 cls, u64 ns);
void NoteResolve(u8 cls, u64 ns);
void NoteRecord(u8 cls, u64 ns);
/// One draw as recorded (recording thread). `bucket` = pipeline + dynamic state; `batched` false: a plain draw (its own descriptor push).
void NoteDraw(u8 cls, u64 pass_key, u64 bucket, u64 pipeline, u64 fixed, u64 index_buffer, u32 index_type, u64 index_offset, bool indirect, bool batched);
u64 PassKey(const Core::Vkb::Stream::Pass& pass);

} // namespace Core::G0Census
