// SPDX-License-Identifier: GPL-2.0-or-later
// N6.3i: the cascade generator (documents/tlg/n6-pass-generator-design.md). The engine's depth pass loop (`RenderDev_DrawZPass`, ghidra 0x01c74a00) is replaced, for the view types the
// switch names, by native code that reads the same snapshot, writes the same per primitive state into the device context and issues the same draws through the engine's draw entry.
// Behind switches, off by default:
//   TLG_ZPASS_GEN=1            the generator runs (the hook of DrawZPass is wrapped; a pass the generator declines is run by the engine's loop through the original entry)
//   TLG_ZPASS_GEN_VIEWS=0,1,2,5,6,7  the view types it handles (default: the Z passes 0, 1, 2 and the shadow cascades 5, 6, 7)
//   TLG_ZPASS_GEN_VERIFY=N     one generated pass in N is run by the engine's loop instead, and compared draw by draw with what the generator would have written (default 32, 0: never);
//                              a difference switches the generator off for that view type for the rest of the run
// Report: /zpassgen.

#pragma once

#include <functional>
#include <utility>
#include <nlohmann/json_fwd.hpp>
#include "common/types.h"

namespace Core::C8 {
struct PassRecord;
}

namespace Core::NativeZPassGen {

[[nodiscard]] bool Enabled();
/// `DrawZPass(render_device, desc)` was entered. Returns true when the pass is done (generated, or run by the loop through `original_loop`, the hook's original entry) and the
/// hooked function must be skipped, false when nothing was done (the view type is not handled: the engine's loop runs).
/// milestone 3 (TLG_C8_VIEW_OWN_CLEAR=1, default off): A4h hands slot 0's atlas clear to the slot's task instead of clearing it itself. Ownable: the switch, the
/// generator on, S1 on and the engine's PS4 work skipped. Arm before the slot's DrawZPass; Disarm after it (true: never consumed, counted as lost).
bool SpotClearOwnable();
/// exp-shadow-scene: the hand-over of a light view the game has not prepared (ShadowOwn::Owns): ours draws it into slot view_type - 1, in this place of the frame
void OwnShadowKick(u64 rd, u64 frame_view, u32 view_type);
void ArmSpotClear(u64 view_id, float depth);
/// S6 keeps the context writes for later passes. No draw and no writes on refusal.
// S16 sorted list. Only validates the CPU handoff unless apply is set.
// Before applying, the caller must already hold its complete GPU work.
bool SortedForwardState(u64 rd,u64 camera,u64 env,u32 count,bool apply);
using ForwardMatch = std::function<bool(u32, u64, u64, u32, u32, bool)>;
bool ForwardDepthState(u64 rd, u64 camera, u32 draws, const ForwardMatch& matches, bool apply);
/// The geometry scene drew the camera's depth lists and this main list itself: the device context and the group buffers as the game's own path leaves them
void GBufferDrawnByOurs(u64 render_device, u64 list, u64 flags, u32 draws, u64 triangles);
bool DisarmSpotClear(bool count_lost = true);
bool HandlePass(u64 render_device, u64 desc, u64 original_loop);
/// note 107 census (debug, TLG_VKB_ZPASS_CENSUS=1): the Z pass about to run, scanned read only; `draws` / `ns` the engine loop's draws and time (counted by the caller)
[[nodiscard]] bool ZPassCensusOn();
/// R7 research census (debug, TLG_VKB_R7_CENSUS=1): predict a cascade's draws before the loop, check each engine draw, finish after the loop
[[nodiscard]] bool R7CensusOn();
void R7Predict(u64 render_device, u64 desc);
void R7Check(u64 ctx, u32 kind, u64 a1, u64 a2, const void* our_variant, const void* our_fixed);
void R7Finish();
void R7SetFixedBytes(u32 bytes);
void ZPassCensus(u64 render_device, u64 desc, const std::function<std::pair<u64, u64>()>& run); ///< `run` runs the engine's loop, returns its draws and ns
/// N6.6, the G-buffer loop (`RenderDev_DrawGBufferPrimitives`): `TLG_GBUFFER_GEN=1`. Same contract as HandlePass; `param7` is the
/// byte the loop takes on the stack, `original_loop` the hook's original entry.
[[nodiscard]] bool GBufferEnabled();
bool HandleGBuffer(u64 render_device, u64 mode, u64 list, u64 args, u64 flags, u64 query_mode, u64 param7, u64 original_loop);
/// N6.7, the forward loop (`RenderDev_DrawForwardPass(renderDev, a1, a2, list, mode)`): `TLG_FORWARD_GEN=1`. Same contract.
[[nodiscard]] bool ForwardEnabled();
bool HandleForward(u64 render_device, u64 a1, u64 a2, u64 list, u64 mode, u64 original_loop);

/// A7, the decal pass loop (`FUN_01c71680(renderDev, view, a3, a4, desc, flags, type, width, height)`): `TLG_DECAL_GEN=1`. Same contract.
[[nodiscard]] bool DecalEnabled();
bool HandleDecal(u64 render_device, u64 view, u64 a3, u64 a4, u64 desc, u32 flags, s32 type, u32 width, u32 height, u64 original_loop);

/// B3, the skinning loop (`FUN_01c93730(system, scene, async)`): `TLG_SKIN_GEN=1`. Same contract.
[[nodiscard]] bool SkinEnabled();
bool HandleSkin(u64 system, u64 scene, u64 async_flag, u64 original_loop, u64 matrix_bytes = 0);
[[nodiscard]] bool WetEnabled();
bool HandleWet(u64 system, u64 ctx, u64 scene, u64 original_loop);
[[nodiscard]] bool InstEnabled();
bool HandleInst(u64 holder, u64 scene, u64 original_loop);

nlohmann::json Report();

/// C8j (TLG_C8_PASSES=post): a post effect of the port (native_render_scene.cpp) under the C8 Post family. C8PostBegin(effect) before the effect's state
/// setup (false: the family is off for it; C8PostDraw then draws as before); C8PostDraw instead of the engine's DrawVertices(ctx, count, first) (the
/// legacy draw function `draw_function` when the family does not take the draw); C8PostEnd after the effect. C8PostAdapter: an engine call the effect still
/// makes (0 the shader variant cache 0x01c8ffd0, 1 UpdateSubresource, 2 a render target clear). Render thread; one effect at a time.
/// C8n: C8PostHdrOutput, the HDR output pass after S28 (only with TLG_C8_S25=1; its draw is a hand-over draw: outcheck leaves it to verify).
/// C8 native leaves (TLG_C8_NATIVE_LEAVES=1; native plan/c8/c8q-view-constants-leaf.md): RenderDev_UpdateViewConstants 0x01c90e20 (block, ctx, view, previous,
/// lod) for the family `family` (a Core::C8::Pass value): its pilot makes it in port code (the engine's instructions translated, bit-exact), verify checks the
/// engine's call against it; otherwise (leaves off, the family off, not live) the engine's call as before. C8SpotViewConstants: for the spot family (A4h).
void C8ViewConstants(u64 block, u64 ctx, u64 view, u32 previous, float lod, u32 family);
void C8SpotViewConstants(u64 block, u64 ctx, u64 view, u32 previous, float lod);
/// C8o: C8PostParticles = the port of the particle item's draw 0x01cf2140 (S19 / S21 item callbacks; a point list with an input layout and vertex buffer 0);
/// adapter kind 3 = the engine's texture lookup RenderDev_GetGpuTexture. (Integration: HdrOutput and Particles were both 2 in their worktrees; Particles is 3.)
/// C8o-b: C8PostElectricity = the port of the electricity manager's GPU tail (0x018acc10 from 0x018ae473: one auto draw per beam emitter, vertex buffer
/// 0 through the input layout, a renamed constant buffer per draw).
enum C8PostEffect : u32 { C8PostTemporal = 0, C8PostSmaa = 1, C8PostHdrOutput = 2, C8PostParticles = 3, C8PostElectricity = 4 };
bool C8PostBegin(u32 effect);
void C8PostDraw(u64 ctx, u32 count, u32 first, u64 site_ghidra, u64 draw_function);
void C8PostEnd();
void C8PostAdapter(u32 kind, u64 n = 1);
/// C8o (native plan/c8/c8o-item-callbacks-contract.md): the item verify of a ported auto draw. `engine(arg)` runs the engine's item callback on the live
/// context (the reference; its draw is taken by the reference sink); `at_draw` is the port's context image (0x13100 bytes) at its draw of `count` vertices.
/// With the Post family in verify / outcheck mode the pair (the engine draw's record, the description of `at_draw`) is submitted under Pass::Post with
/// identity view = effect | 0x100; otherwise only `engine` runs. Render thread.
void C8ItemVerifyAutoDraw(u32 effect, const u8* at_draw, u32 count, u64 site_ghidra, void (*engine)(void*), void* arg);
/// C8o-b: the item verify of a ported multi-draw tail. `ref`: what the compute / graphics reference sink took while the engine's own tail ran (its draws,
/// in order). Per candidate draw: the port's context image at it (0x13100 bytes), its auto draw (count, first), and the constant buffer the tail renames per
/// draw (`cb_object`), described as owned bytes (`cb_bytes`, `cb_size`: what the engine's UpdateSubresource uploaded for that draw). `words`: extra boundary
/// entries {tag, reference word, candidate word} (the context and object-word compares the caller made). Submitted under Pass::Post with view = effect |
/// 0x100 when the Post family is in verify / outcheck mode; otherwise nothing is submitted. Render thread.
struct C8ItemDraw {
    const u8* at_draw{};
    u32 count{}, first{};
    u64 cb_object{};
    const u8* cb_bytes{};
    u32 cb_size{};
};
void C8ItemVerifyDraws(u32 effect, const Core::C8::PassRecord& ref, const C8ItemDraw* draws, u32 draw_count, const u32 (*words)[3], u32 word_count);
/// (r3p11, G's r3g7) The S15 shadowed AO dispatch as a downstream consumer of the S1 atlas slot (TLG_C8_VERIFY=downstream TLG_C8_VERIFY_CONSUMER=ao):
/// `cs` the shader about to be dispatched, (x, y) its groups, `uav_view` the history UAV view it writes, `atlas_view` slot 0's atlas SRV view,
/// `history_srv_view` the same image's SRV view (TLG_C8_AO_TARGET=srv). Called right before the engine's dispatch, render thread.
/// (r3p15) Around the S15 shadowed AO dispatch (`after` false: right before it; true: right after): the AO / slot-0 unit order census (stream positions and
/// the submissions' timeline values) and, with TLG_C8_AO_GPU_EDGE=1, a stream-level GPU dependency (graphics signal after the unit, async wait before the AO).
/// No CPU wait. TLG_C8_SPOT_VIEW=1 only. Report: /zpassgen c8.spot_view.ao_edge.
void C8AoEdge(u64 async_ctx, bool after);
void C8AoDownstream(u64 async_ctx, u64 cs, u32 x, u32 y, u64 uav_view, u64 atlas_view, u64 history_srv_view);
/// True when C8ItemVerifyDraws submits (the Post family in verify / outcheck mode, live): the caller sets the reference sink only then
[[nodiscard]] bool C8ItemVerifyRecordsOn();

} // namespace Core::NativeZPassGen
