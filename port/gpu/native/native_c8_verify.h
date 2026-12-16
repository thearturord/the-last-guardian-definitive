// SPDX-License-Identifier: GPL-2.0-or-later
// C8 revision 3 · independent verification of the S1 spot view beyond the atlas slot (native plan/c8-native-render-frontend.md §3.4). Off unless
// TLG_C8_VERIFY=downstream|final|all (and the S1 view runs in outcheck mode: TLG_C8_SPOT_VIEW=1 with the outcheck mode, so that both the legacy and the
// native slot contents exist in the same frame). Report: /c8_verify.
//
// Downstream lighting (the first consumer of atlas slot 0: the shadowed spot light mask 0x01c6ed40, which samples the atlas SRV render device + 0x4188[index]):
//   1. Spot outcheck (worker, P's hook): right after the legacy run, before Outcheck::Reference, the slot image (its depth view) is copied into a private
//      snapshot (LegacySlotDone). The frame then keeps the native contents (the outcheck's N) as usual.
//   2. Light mask (render thread, before the real call; LightMaskDownstream): the mask target and the depth-stencil are saved (S0); the legacy snapshot is put
//      into the atlas slot; the call's draws (described, DrawNativeEx) run -> R; the targets get S0 back; the native slot contents go back into the atlas;
//      the draws run again -> N; the targets get S0 back again (Meta::restore_after). Then the real call runs once, as it would have, on unchanged state.
//      Nothing of the game runs twice: no engine call, no query, label, callback, context word, counter or constant-buffer update (the extra draws carry
//      their constants as owned bytes); only GPU work on the targets and the atlas, each put back exactly before the real call.
//   3. R against N on the compare thread: the raw verdict (bytes) stays visible; then per texel the largest channel difference in normalized units: max, mean,
//      a histogram, the texels above the threshold; pass iff max <= max_abs and the fraction above the threshold <= fraction (TLG_C8_VERIFY_TOL=thr,max,frac;
//      default 2/255, 8/255, 0.001; the stencil plane exact). A failing check writes a heat map (PGM, |R - N| scaled to the threshold x 4).
//   Controls (must fail), applied to the N run only (the frame is untouched; the native slot is put back before the real call):
//     ClearOne / ClearZero  the slot's depth cleared to 1.0 / 0.0 (every caster gone / everything occluded, whichever depth convention: one of the two
//                           must change every footprint texel whose shadow state is not already that extreme)
//     WrongMatrix           rows +0x20 and +0x30 of the mask constants swapped (the light-space lookup transposed)
//     Shift                 the native slot shifted by TLG_C8_VERIFY_SHIFT texels (default 64: a translated light projection)
//     RemoveCaster          the native spot run leaves out its largest caster draw (P's hook; the frame keeps that slot): informative only, a caster
//                           outside the visible footprint cannot be caught
//   Evidence only from eligible checks: the mask plane's footprint (texels the consumer wrote, R vs S0) >= TLG_C8_VERIFY_MIN_FOOTPRINT (default 64).
//   `sensitivity` gives the per-control catch rates over eligible checks and `evidence_ready` (WrongMatrix and Shift >= 80 %, and the better of ClearOne
//   / ClearZero >= 80 %, each with >= 5 eligible checks).
//   No wait: KickDecide (ParKick, render thread) reserves the legacy snapshot; the worker's legacy run fills it (SnapshotTakeInto, in its placeholder,
//   ahead in stream order); the light mask puts it at once. A reservation the worker never filled copies nothing and the sample is ignored.
//
// Final image (no matched-state final image is possible without running the frame's post chain twice, which re-runs engine side effects; freeze_sim is
// excluded by D22): pairs of consecutive frames at the same place, one keeping the native slot, the next keeping the legacy slot (Meta::keep_reference on the
// spot outcheck), against A/A pairs (both native), each frame's presented image saved (TlgCapture::RequestScreenshotTo) with a manifest; the offline
// script compares test pairs with A/A pairs. It measures a systematic difference above the frame-to-frame noise only (see native plan/c8/c8v-verify.md).
#pragma once

#include <span>
#include <string>
#include <nlohmann/json_fwd.hpp>
#include "common/types.h"
#include "native/native_vkb_stream.h"

namespace Core::C8::Verify {

[[nodiscard]] bool DownstreamOn();
[[nodiscard]] bool FinalOn();
/// Registers /c8_verify (once; also done at the first use)
void RegisterEndpoint();

// ------------------------------------------------------------------------------------------------ spot side, preferred flow (decided at ParKick)
enum class SpotControl : u8;
struct SpotDecision {
    bool want{};          ///< force the S1 spot outcheck of this view instance
    SpotControl control{}; ///< the native spot run's control (RemoveCaster: leave out CasterToRemove's draw; set Meta::control)
    bool keep_legacy{};   ///< final image: set Meta::keep_reference
    u64 token{};          ///< the reservation (0: none)
};
/// ParKick (render thread), the S1 view of `slot`, publication seq `seq`, its depth view: the decision for this instance (carry it in the ParTask). On a
/// downstream frame the legacy snapshot is reserved here, so the light mask later in the frame needs no wait.
[[nodiscard]] SpotDecision KickDecide(u32 slot, u64 seq, u64 dsv_view_id);
/// r3g13: the same with the slot's viewport rectangle in the atlas image (SpotViewInput::atlas_rect: x, y, w, h). The dual run then changes only that
/// rectangle: R gets the legacy slot there, everything else of the atlas is the native snapshot's for both runs; the clear and shift controls stay inside
/// it; the slot diff counts inside and outside apart. Without it (w or h 0) the whole image, as before.
[[nodiscard]] SpotDecision KickDecide(u32 slot, u64 seq, u64 dsv_view_id, u32 rx, u32 ry, u32 rw, u32 rh);
/// Worker, the legacy run done (its targets hold the legacy output; before Outcheck::Reference): fills the reservation (in this worker's placeholder)
void LegacySlotDoneFor(const SpotDecision& d, u64 dsv_view_id);
/// Worker: the instance's outcheck did not happen (Begin refused, the legacy run faulted). Call it before the placeholder closes.
void LegacySlotSkippedFor(const SpotDecision& d, const char* why);
/// main r3m1: the native slot right after the unit's N (the worker, after the outcheck's Finish), for the AO diagnosis
void NativeSlotDoneFor(const SpotDecision& d, u64 dsv_view_id);
/// main r3.1: L and the native end filled by the slot outcheck's own Reference / Finish copy jobs (right after its Begin). False: not attached
bool AttachToCheck(const SpotDecision& d, Core::Vkb::Stream::Outcheck::Check* check);
/// main r3m1: the slot before the unit's draws (diagnosis of what the snapshots capture)
void PreSlotFor(const SpotDecision& d, u64 dsv_view_id);
/// Worker, after Outcheck::Finish of a final-image sample
void FinalSampleTakenFor(const SpotDecision& d);

// ------------------------------------------------------------------------------------------------ spot outcheck side, the earlier per-call API (kept; it waits)
enum class SpotControl : u8 { None, RemoveCaster };
static_assert(sizeof(SpotDecision) > 0);
/// Should the S1 spot outcheck of `slot` be sampled on this frame (forces the sampling on downstream / final frames)
[[nodiscard]] bool WantSlot(u32 slot);
/// exp-shadow-scene: ... this frame's, or one of the `frames` after it (the scene thread decides before the render thread's frame is known)
bool WantSlotWithin(u32 frames);
/// exp-shadow-scene: no frame is sampled while paused (a benchmark behind the checks in one launch)
void SetPaused(bool paused);
[[nodiscard]] bool Paused();
/// The native spot run's control on this frame (RemoveCaster: leave out the draw CasterToRemove names; the outcheck's Meta::control must be set)
[[nodiscard]] SpotControl SpotControlFor(u32 slot);
/// The draw to leave out: the one with the largest index count (`counts`: per planned draw)
[[nodiscard]] u32 CasterToRemove(std::span<const u32> counts);
/// Final image: the spot outcheck of this frame keeps the legacy slot (set Meta::keep_reference)
[[nodiscard]] bool FinalKeepLegacy(u32 slot);
/// The legacy run wrote the slot (its targets hold the legacy output; call before Outcheck::Reference). `dsv_view_id`: the slot's depth view (+ 0x10).
void LegacySlotDone(u32 slot, u64 dsv_view_id, u64 version_seq, SpotControl control);
/// The spot outcheck of a wanted frame did not happen (Begin refused, the legacy run faulted): the light mask does not wait for it
void LegacySlotSkipped(u32 slot, const char* why);
/// The spot outcheck of a final-image frame was recorded (the slot keeps legacy / native); a screenshot of the presented frame is requested
void FinalSampleTaken(u32 slot, bool kept_legacy);

// ------------------------------------------------------------------------------------------------ light mask side (render thread)
/// Is there a downstream check for the light mask that reads atlas `index` on this frame (cheap)
[[nodiscard]] bool WantLightMask(u32 index);
/// Issues the consumer's draws (DrawNativeEx) into the current targets; `wrong_matrix`: the control. False: a draw was not Recorded.
using DrawFn = bool (*)(void* ctx, bool wrong_matrix);
/// The dual run (see the file comment). `atlas_srv_view_id`: the view the consumer samples (+ 0x10); the snapshot must be of the same image (else skipped,
/// counted). `targets`: the consumer's outputs (the mask, the depth-stencil it writes).
void LightMaskDownstream(u32 index, u64 atlas_srv_view_id, std::span<const Core::Vkb::Stream::Outcheck::Target> targets, DrawFn draw, void* ctx);

/// r3g6: the dual run at another consumer of the S1 slot (TLG_C8_VERIFY_CONSUMER selects one per launch; the light mask is the default). `draw` issues the
/// consumer's work natively (draws or dispatches) into the current targets; `matrix_control`: the consumer can apply the WrongMatrix control when asked
/// (false: a WrongMatrix frame is skipped, counted). The rest is LightMaskDownstream's flow, the clear self-check included. Atlas reader census
/// (TLG_C8_VERIFY=readers, on with downstream): /c8_verify atlas_readers lists the bindings that resolve the slot image (graphics by program hash, compute
/// untagged, by queue), the frame of the S1 view and the next.
enum class Consumer : u8 { LightMask, Ao, Decal, Forward, Fur, Count };
[[nodiscard]] const char* ConsumerName(Consumer c);
[[nodiscard]] bool WantConsumer(Consumer c, u32 index);
void ConsumerDownstream(Consumer consumer, u32 index, u64 atlas_srv_view_id, std::span<const Core::Vkb::Stream::Outcheck::Target> targets, DrawFn draw, void* ctx,
                        bool matrix_control);

/// The consumer side could not set up a dual run (counted under `why`, static storage)
void NoteSkipped(const char* why);

[[nodiscard]] nlohmann::json Report();

} // namespace Core::C8::Verify
