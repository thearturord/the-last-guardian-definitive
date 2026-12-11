// SPDX-License-Identifier: GPL-2.0-or-later
// Physics query round trip trace (2026-12-11, test only; TLG_QUERY_TRACE=1, endpoint /query_trace, ?reset=1). One record per query unit (the unit BeginRecording's
// B5 submits on the async queue with the label RenderDev + 0x2c0), timestamps at each step:
//   request   tick N's DelayPostPhysicsComputeFrame told the frame's compute work (native_physics_delay ComputeFrame)
//   pickup    the render thread's BeginRecording first call (B1 FrameStart)
//   b5        B5 Finish: the engine's async queue submit with the label
//   recorder  the recording thread runs the submit job (native_vkb SubmitCompute)
//   submitted the work is on the Vulkan queue (SubmitQueue's done)
//   gpu_done  our own waiter thread sees the timeline pass the submit's value (independent of the completion thread's order)
//   popped    the completion thread takes the submit's records (in order behind every earlier submit)
//   waited    the completion thread's own wait for the value returned
//   label     the records ran: the label says done
//   enter     tick N+1's collect job runs the reader (its sync word cleared), collect_made = when CollectResults made that job
//   read      the reader's own wait on the label returned
#pragma once

#include "common/types.h"

namespace Core::QueryTrace {

bool On();
void NoteRequest();
void NoteBeginRecording();
/// B5: a new unit; returns its sequence (0 when off). SetSubmit(seq) before the engine's submit call, SetSubmit(0) after (same thread).
u32 NoteB5();
void SetSubmit(u32 seq);
/// native_vkb SubmitCompute: the unit of the submit made on this thread now (0: not a query unit)
u32 CurrentSubmit();
void NoteRecorder(u32 seq);
void NoteSubmitted(u32 seq, u64 value);
void NotePopped(u32 seq);
void NoteWaited(u32 seq);
void NoteLabel(u32 seq);
void NoteCollectMade();
void NoteReaderEnter();
void NoteReaderRead();

} // namespace Core::QueryTrace
