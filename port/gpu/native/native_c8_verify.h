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
//   Controls (must fail): RemoveCaster (the native spot run leaves out its largest caster draw: P's hook), WrongMatrix (the N run's light-space rows
//   +0x20..+0x3f of the mask constants scaled by 1.05 / 0.95), Shift (the native slot put back shifted by 8 texels: a translated light projection).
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

// ------------------------------------------------------------------------------------------------ spot outcheck side (P's hooks, the worker of the S1 view)
enum class SpotControl : u8 { None, RemoveCaster };
/// Should the S1 spot outcheck of `slot` be sampled on this frame (forces the sampling on downstream / final frames)
[[nodiscard]] bool WantSlot(u32 slot);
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

/// The consumer side could not set up a dual run (counted under `why`, static storage)
void NoteSkipped(const char* why);

[[nodiscard]] nlohmann::json Report();

} // namespace Core::C8::Verify
