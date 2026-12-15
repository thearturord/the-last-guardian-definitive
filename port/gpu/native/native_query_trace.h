// SPDX-License-Identifier: GPL-2.0-or-later
// Physics query round trip trace (2026-12-11, test only; TLG_QUERY_TRACE=1, endpoint /query_trace, ?reset=1). One record per query unit (the unit BeginRecording's
// B5 submits on the async queue with the label RenderDev + 0x2c0), timestamps at each step:
//   request   entry to publication of this FrameData by DelayPostPhysicsComputeFrame (native_physics_delay ComputeFrame)
//   pickup    the render thread's BeginRecording first call (B1 FrameStart)
//   b5        B5 Finish: the engine's async queue submit with the label
//   recorder  the recording thread runs the submit job (native_vkb SubmitCompute)
//   submitted the resolver reports the timeline value (SubmitQueue's done). Actual queue submit is timed separately.
//   gpu_done  our own waiter thread sees the timeline pass the submit's value (independent of the completion thread's order)
//   popped    the completion thread takes the submit's records (in order behind every earlier submit)
//   waited    the completion thread's own wait for the value returned
//   label     the records ran: the label says done
//   enter     the collect job runs the reader (its sync word cleared), collect_made = when CollectResults made that job
//   read      the reader's own wait on the label returned
#pragma once

#include "common/types.h"

namespace Core::QueryTrace {

bool On();
void NoteRequest(u64 frame);
void NoteSegment(u32 seq, u64 value);
void SetSkinPass(bool active);
void NoteSkinOutput(u64 buffer, u64 address, u64 offset, u64 bytes);
void NoteRoute(u64 value, u64 compute);
void NoteBoxInput(u64 group, u64 mesh, u64 filter, u32 g, u32 m, u64 current, u64 previous);
void NoteReaderEnd();
void NoteBoxRead(u64 frame, u32 producer, u64 generation, u32 count);
void NoteBoxHit(u64 group, u64 object, u64 filter, u32 g, u32 m, bool kept);
void NoteBeginRecording(u64 frame);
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
void NoteCollectMade(u64 job);
void NoteCollectRun(u64 job);
void NoteReaderEnter();
/// the reader's read: `consumed_unit` = the label unit number the label's newest unit has now (Core::Vkb::LabelUnitOf), the explicit link to a B5 unit
void NoteReaderRead(u64 consumed_unit = 0);
/// BeginLabelUnit on the submitting thread: the label unit number the current B5 unit got
void NoteLabelUnit(u64 unit);
/// a finished stamped submission: its timeline value and GPU begin / end mapped to the CPU clock (0 when not calibrated)
void NoteGpuSubmission(u64 value, u64 begin_ns, u64 end_ns);
void NoteQueueSubmit(u64 value);
void NoteAppend(u64 group, u64 object, u32 count, const u8* entry);
void NoteConsumer(u64 site, u64 group, u32 count, const u8* first);
/// the query unit's submission content (stream SubmitImpl on the resolver): jobs already open in it before the compute queue's release (foreign), the released
/// jobs by Work kind (11 kinds), the label waits / signals among them
void NoteUnitContent(u32 seq, u32 foreign, const u32* released_by_kind, u32 kinds, u32 waits, u32 signals);

} // namespace Core::QueryTrace
