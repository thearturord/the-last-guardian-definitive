// SPDX-License-Identifier: GPL-2.0-or-later
// Engine ownership plan A6b: see native_render_scene.h. Each section is written from the engine.db line notes of RenderDev_RenderScene, the saved decompile of the engine
// read (tools/ghidra_work/decomp, for understanding) and the disassembly of the section's boundaries.
//
// Full rewrite (owner 2026-11-29), stage by stage in the engine's order; each stage is a mid hook from its start to the next stage, so every stage runs and is checked
// on its own while the engine's code still does the rest. A stage writes what the code after it reads (registers, and the stack slots found with the eboot disassembly
// and tools/ghidra_work slot analysis). When every stage is ours the chain becomes one function.
//
// S1, the cascade shadow maps (line notes L301-594; view + 0xa49 cascades, their depth targets render device + 0x41b8[i], their views view + 0x7a8[i]).
// Pass 1, per cascade: cascades 0 and 1 are cleared (depth 1.0 from 0x024f151c, or 0 when view + 0xa10 is 0); cascade 2 is skipped when it has no static cache
// (view + 0xa1c == 0), else it gets the cached static shadow (view + 0xa28 texture, the engine's fullscreen depth copy 0x01c6ca70) when the cache is valid (view + 0xa14)
// or is cleared; cascade 3 (only with view + 0xa20 set): with the cache mode (view + 0xa18) its cached texture (view + 0xa30) is copied in when there is one (and the
// cascade then needs no redraw), else it is cleared; cascades 4+ are cleared. Every cleared cascade gets its bit for the depth decompress at the end.
// Pass 2, per cascade that is drawn (0 unless view + 0x9d0 < 0, 0 / 1 only with view + 0xa10, 2 only when it was not filled from its cache, 3 only while view + 0xa20,
// 4+ always): depth-stencil / blend (factors 0x02523930, mask -1) / rasterizer states of the shadow pass, a square viewport of the shadow size (render device + 0x4118),
// no colour targets, its depth target; when its view has draws (+ 0x480): the view constants (0x01c90e20 into render device + 0x2910, LOD value view + 0x360) and its
// Z pass (pass record: list view + 0x478, kind i + 5, `static` = the cache flag of that cascade, view + 0xa08, mode 3).
// Then the cleared cascades are decompressed. At the hook r13 = the render device, r14 = the view; the code after reads only r13 / r14.
//
// S2, the scene setup (L595-790). scene = view + 0x448, env = scene + 0x2b0 (its flags + 0x2e8, feature bits + 0x2e4). The main view's default environment texture set
// (RenderDev_GetDefaultEnvTexture of the view's render object view + 0x290) is fetched and the previous frame's environment depth (render device + 0x3a8 -> + 0x30) is
// cleared (depth 1.0, stencil 0x80, both). The view constants and the jitter / random table (0x01c92420) go into render device + 0x2910. The shader feature mask is built
// from the env bits (bits 0, 1, 3 kept; bit 4 -> 0x20, bit 5 -> 0x40; bit 6 -> 0x10; bit 7 -> 4; bits 8-10 -> 0x80-0x200) and a sun-shadow flag (mask bit 0x40: env + 0x2e0
// == 1). On a camera cut (FrameData + 0x31ea8) the env texture holder's + 0x108 is cleared. The 10 global constant buffers are bound on the compute stage (context virtual
// + 0x28). The view's sun / sky rows (view + 0x370 .. 0x3af) and counts (+ 0x2b8 probes, + 0x2d0 lights, + 0x2e8, + 0x300, + 0x3d0) are kept for the later stages; the
// render device takes the probe / light / item counts (+ 0x18 / + 0x1c / + 0x24). The four projector texture slots (render device + 0x4120) are reset to the resource
// system's default (engine core + 0x38 -> + 0x30, reference counted; an old texture whose last reference goes is destroyed when the thread may, else handed to the
// deferred delete). What the code after reads: r11 = the view, r13 = the render device, and the stack slots listed in Out (offsets from rsp).
//
// S3, the light records (L800-1553): see engine-ownership-notes.md "S3 light records" for the record layout and the order of the float operations (kept, so the records
// match the engine's to the bit where the engine's order is known; the inverse projection is a plain cofactor inverse and is checked with a tolerance).
//
// S4, the scene records (L1554-2010). Probes: view + 0x2b0 (0x60 each) into the buffer + 0x4428 (0x80 each: rows 1, 0, 2, 3, 4, 5, then 32 zero bytes). Items
// (view + 0x3c8, count + 0x3d0, sorted by the engine's comparator 0x01c6cc80 when 2 or more): two passes (buffers + 0x4430 / + 0x4438, pass 1 = the items whose
// object's kind word is 0x200), 0x100 per item from its + 0xb0 block, bounds, colours and flags; the item keeps its index at + 0x2d4. Decals (view + 0x2e0, count
// + 0x2e8) and the second decal list (view + 0x2f8, count + 0x300): 0x240 records by the engine's decal record writer 0x01c59160 into the buffer + 0x3ff8 after its
// first + 0x3ff0 records (mapped no-overwrite when that is not 0); the decals with a projector texture (flag 0x20, no spot shadow, projector slots left) also get a
// light-style 0x170 record in + 0x4440 (count + 0x4414) and take a projector slot. Then the scene constant block (render device + 0x3180, 0xc0 bytes: sky / sun rows,
// counts, the environment texture's size) is written into the buffer + 0x3240, and the two shadow-caster lists (+ 0x87e0, + 0x8808) are filled by 0x01c804a0.
// After: rbx = the view, r13 = the render device, rsp + 0x60 = render device + 0x87e0.
//
// S5 (L2452-2724). The first post stage is recorded on the async context (swapchain + 0x78[+ 0x38], PostFilterDriver 0x01c6ccb0) unless the env flag or the debug
// flag is set; it returns up to two labels (rsp + 0x500 / + 0x510). The G-buffer target set of the default env textures (4 targets + velocity unless env + 0x59 bit 0,
// depth = the previous env depth, viewport of the render object's size), the velocity target cleared; depth pre-passes of view + 0x700, view + 0x478 (only when it
// has draws, its own blend / depth-stencil) and view + 0x6d0 (each in the Pro target-7 bracket 0x01c6e1e0 / 0x01c6e670). The graphics stream then waits for the
// first label (the engine writes a WAIT_REG_MEM packet here; under our backend the async work is in the graphics stream's order already, the wait is census only, so
// no packet is written), clears env + 0x60 / + 0x68, and draws the main view's G-buffer (DrawGBufferPrimitives 0x01c76710, velocity on unless env + 0x58 bit 8); the
// second label wait (same); then view + 0x6d0 / + 0x6e8 with the second env set's + 0x50 as the sixth target. After: r10 = the view, rbx = the render device.
//
// S6 (L2725-2857). view + 0x6b8 (when + 0x6c0): the six G-buffer targets (velocity unless env + 0x58 bit 8), the scene's two textures (scene + 0x240 / + 0x248)
// in stage-1 slots ctx + 0xa28 / + 0xa30, DrawGBufferPrimitives(kind 1, stencil 0x10), slots cleared, targets back without the sixth. Pro off; the previous env depth
// decompressed and copied into the current env's (ExCsDepthCopy 0x0248e800, + 0x50 or + 0x58 by + 0x28); rasterizer + 0x3c30; Pro checkerboard: the texture LOD bias by
// frame parity (0x01c6e320); view + 0x760: depth only pre-pass; Pro off; 0x01c81ae0 on the current env. After: rbx = the view, r13 = the render device,
// rsp + 0x80 = view + 0x760.
//
// S7, the deferred decals (L2858-3158, view + 0x6a0, count + 0x6a8). A unit cube (36 corners: the index table 0x025b0460 into the corner table 0x0691f0c0, filled once
// from 0x024fd9a0) is appended to the decal vertex buffer (render device + 0x3ff8, after its + 0x3ff0 vertices, + 0x3ff0 += 36); targets = the default env set
// (env + 0x80 targets from env + 0x50, at most 8) with the previous env depth; depth-stencil + 0x3bf8, rasterizer + 0x3c48, stage-1 slot ctx + 0xa28 = the current env
// depth view, vertex buffer + 0x3ff8 (stride 16), input layout + 0x3d68, topology 4, VS + 0x7e8. Per decal whose object (0x01d67680 of its id) has textures: blend by
// its mode (+ 0x158: 2 -> 3, 3 -> 4, else 2; render device + 0x3ca8[n]), PS + 0x8e8[0x40 + (+ 0xd4 bit 0) + 2 (blend 2)], its constants (decal + 0x10 .. + 0x13f) into
// the block render device + 0x3510 written to the buffer + 0x3640, its textures (0x01c92b60) and a 36-vertex draw. Then the stage-1 slot table ctx + 0x980 is cleared.
// After: r9 = the view, r13 = the render device.
//
// S8, the cascade shadow constants (L3159-3853), found with the input / output study (TLG_VKB_RS_DUMP=s8, 24 frames, 2 and 4 cascades) and checked against the
// engine's code. Row-vector matrices: V = view + 0x00 (camera view, rigid), P = view + 0x80 (projection); per cascade view cv (view + 0x7a8[i]): C0 = cv + 0x00 (its
// view, rigid), Pc = cv + 0x80 (its projection), cv + 0x40 = C0 Pc. Block render device + 0x2e20 (0x350 bytes, into the buffer + 0x3170):
//   + 0x000 + 0x40 i  = cv + 0x40 (the cascade's view-projection)
//   + 0x100 + 0x40 i  = (P^-1 (V^-1 C0)) Pc: clip of the camera -> clip of the cascade, in this float order (other orders differ by up to 0.8 % where terms cancel)
//   + 0x250 + 0x40 i  = Pc^-1 C0^-1 (identity when |det Pc| <= 1e-5)
//   + 0x200 view + 0x9d0 (splits), + 0x210 view + 0x9e0..0x9e8 * view + 0x360 and + 0x9ec, + 0x220 view + 0x9f0, + 0x230 shadow size, 1 / size, view + 0x364, 0,
//   + 0x240 the cascade count, 0, 0, 0.  P^-1 is the identity when |det P| <= 1e-5. rsp + 0x9b = the depth-pass flag (view + 0x4e0, else view + 0x720).
//
// S9 (L3854-3883): a label from the engine's label pool (0x02476350 of [0x06b03558] + 0x10238, 8 bytes, 64 aligned) set to 0x11; the graphics stream stores 0x10
// into it at its end of pipe (the engine writes an EOP packet; we record the backend's fence, as the InlineFenceA hook did, and write no packet); the async context
// is handed the label (its virtual + 0xb0) and waits for it before its particle work. After: rsp + 0x3c8 = the render device, r13 = the async context.
//
// S10a (L3884-4191), on the async context A (rsp + 0xd8). The particle buffer object (FrameData + 0x29de8) gets its render texture with buffers (0x28 bytes, vtable
// 0x026e6e48, 0x01c45ba0 / 0x01c45fb0) and the index buffer object (FrameData + 0x31ed0) its buffer with views (0x48 bytes, vtable 0x026e6e28, 0x01c45170 stride 8)
// the first time. Then (unless the work buffers are being rebuilt, + 0x20 -> + 0x50): UAVs 0..4 = work buffers 5..9 (+ 0x60 list -> + 0x38 -> + 0x30), SRVs 0..5 =
// work buffers 0..4 (-> + 0x28) and the index view (+ 0x28), UAVs 0..5 again with + 0x48's view. When the view is not paused (view + 0xa4c == -1) and particles
// exist (FrameData + 0x29df8): CBs 12 / 13 = render device + 0x3980 / + 0x3b80, the count into + 0x3b30, the block + 0x3990 into + 0x3b80, the global simulation shader
// (render device + 0x1838) dispatched (count + 63) / 64 groups; A waits for its compute, CS cleared. The particle camera block (render device + 0x39f0 .. 0x3a2c from the
// view's camera object view + 0x298: its three rows with w 1, near, far, 1 / near, (near - far) / (far near); + 0x3b40 .. 0x3b7f = view + 0x210 .. 0x24f); CBs 12 / 13
// again; the emitter group list (FrameData + 0x29df0) locked (0x019efc40); per emitter (entry -> + 0x5b0): paused views clear + 0x84; its blocks uploaded (+ 0x70 <-
// + 0x10, + 0x110 <- + 0x80, flag 1: + 0x150 <- + 0x120 with + 0x13c = the index count, flag 8: + 0x1b0 <- + 0x160, flag 0x10: + 0x1f0 <- + 0x1c0) and their dirty
// words cleared. After: r13 = the view, r15 = A, rdi = the group list, eax = its count.
//
// S11 (L4455-4519): the async context waits for its compute (virtual + 0x78); 0x01c81ae0 on the previous env; the Pro LOD bias by frame parity; the default env's
// shadow mask target (env set -> + 0x20 -> + 0x50) cleared; with cascades the cascade shadow mask pass (0x01c6eaa0) and per spot shadow slot its mask boxes
// (0x01c6ed40, DrawDecalBoxes) over (that target, the previous env's + 0x48 depth and + 0x50 -> + 0x48 view); Pro off; all targets unbound. After: rcx = the view,
// r13 = the render device.
//
// S12 (L4512-4656). Without a sky object (view + 0x410): the second env set's + 0x50 cleared to the sky colour 0x02523960. With one and the scene's atmosphere flag
// clear (scene + 0x2b8 -> + 0xd0 == 0): targets env2 + 0x50, env + 0x50, velocity (depth = the previous env), the sky mesh by its kind (+ 0x4c == 3: 36 indices, buffers
// render device + 0x4020 / + 0x4028, VS + 0x7f8, PS + 0xd48; else 0x8e8 indices, + 0x4030 / + 0x4038, VS + 0x828, PS + 0xd78), rasterizer + 0x3bf0, blend + 0x3ca8,
// depth-stencil + 0x3c40 (0), index format 0x39, input layout + 0x3d68, topology 4, the sky texture in stage-1 slot ctx + 0x980, one indexed draw in the Pro bracket.
// After: r9 = the view, rbx = the render device.
//
// S12b (L4658-5153), the atmosphere path (scene + 0x2b8 = the sky settings S, scene + 0x2b0 = the env E): DrawSkyboxCloud (0x01c7fc90) at the second env set's size
// times S + 0x12c (clamped to [0x024f1534, 1]); with the cloud targets (render device + 0x4040 / + 0x4050): the cloud target + 0x60 alone, its viewport; the
// atmosphere block render device + 0x3810 .. 0x38cf (scattering colours from S's colour bytes times their scales (0x024f1538 = 1 / 255), the sun direction from the
// view's sun (view + 0x334: + 0x340 .. 0x358) or from S + 0xb0 .. 0xbc as a quaternion's axis, the HDR scale tables 0x02538998 / 0x025389a0 by render device globals
// + 0x18a51, S + 0x70 .. 0x153 copied) into the buffer + 0x38d0, bound at ctx + 0x2e0 and + 0x360; the atmosphere pass state (rasterizer + 0x3bf0, blend + 0x3ca8,
// depth-stencil + 0x3c40, layout + 0x3d90, topology 4, VS + 0x818, PS + 0xd68) and its 11 textures (S + 0x28 .. 0x50, E + 0x140 / + 0x148, S + 0x58 / + 0x60) in
// ctx + 0x988 .. 0x9d0; the cloud dome (render device + 0x4048: its render texture with buffers made once, vertex / index buffers, the mesh texture in ctx + 0x580,
// blend + 0x3cb0, one indexed draw); then the composite: viewport of env2, no input layout, targets env2 + 0x50, env + 0x50, velocity, depth-stencil + 0x3c40, blend
// + 0x3ca8, VS + 0x808, PS + 0xd58, the cloud target view in ctx + 0x980, a 3-vertex draw in the Pro bracket, stage-1 slots cleared.
//
// S13 (L5156-5449). With the depth flag (rsp + 0x9b, S8): in the Pro bracket, depth only on the previous env depth, rasterizer + 0x3c28 (8): the Z passes of view
// + 0x718 (when + 0x720) and view + 0x4d8 (when + 0x4e0), pass byte + 0x14 set; then at the render object's size, blend + 0x3d58, rasterizer + 0x3c48 (+ 0x3c68
// when scene + 0x300 bit 2) (8), targets env + 0x60 / + 0x68 (rsp + 0xa0), topology 5, VS + 0x698, PS + 0xa68, a 3-vertex draw; targets unbound, Pro off, 0x01c81ae0
// on the previous env. Then the view's custom render items (view + 0x430, count + 0x438, + 0x238 bit 0: their virtual + 0x50 (item, view)); targets unbound;
// RenderDev_TileLightCull 0x01c98c50 (env set + 0x38, ctx, current and previous env depth views, the env + 0x38 -> + 0x48 view, the shadow caster list rsp + 0x60,
// the view); the render object's viewport; the graphics context's compute wait (0x0247e510); a label for the async context (as S9, no EOP packet). After:
// r12 = the view, r13 = the render device.
//
// S14 (L5450-6243). L = the lighting target set (rsp + 0xb8: env + 0x80 targets from env + 0x50, at most 8), depth = the previous env's + 0x48 view; scene textures
// T0 / T1 = scene + 0x240 / + 0x248; E = the default env set (DefaultEnvTexture: E[0] its targets, E[4] / E[7] holders); rasterizer + 0x3bf0, blend + 0x3ca8,
// depth-stencil + 0x3c18 (0), no input layout, topology 5. With lights (view + 0x480 or the second list view + 0x6d8), flags = scene + 0x300 (b0 = bit 0, b1 = bit 1):
// first set (only without b1): blend + 0x3cd0 with the second list; inputs (current env depth, the 4 G-buffer views E[0] + 0x20 .. 0x38 -> + 0x48, 0, T0, T1, E[4] ->
// + 0x20 -> + 0x48, light buffers + 0x4448 / + 0x4458, E[7] + 0x18 / + 0x90, 0, 0, + 0x4060); compute when scene + 0x2c8 -> + 0x24 == 1 (the 10 global CBs, no
// targets, UAV = L + 0x20 -> + 0x50, CS + 0x1008[b0 * 2 (+ 4 with the second list)] and + 1, two DispatchIndirect of E[7] + 0x78 at 0xc and 0, the compute wait,
// targets back), else pixel (VS + 0x698, PS + 0x8e8[0x15 + b0], a 3-vertex draw); slots cleared, blend + 0x3cd0. Second set: inputs (current env depth, the 4
// G-buffer views, 0, T1, zeros, probes + 0x87e8, + 0x4460, E[7] + 0x38 -> + 0x38, + 0x4060) plus, with b0 or b1 and a special view object (view + 0x458, + 0x270 == 3,
// + 0x258 == 7), its 7 + 3 textures (compute ctx + 0x1ac0 .., CS 9; pixel ctx + 0xac0 .., PS 0x1a / 0x1b / 0x1c by scene + 0x290); compute: DispatchWithFence
// (0x02479810) of (L + 0x84 + 7) / 8 x (L + 0x88 + 7) / 8 with CS + 0x1008[8 or 9], targets back; pixel: VS + 0x6a8, PS + 0x8e8[0x19 ..], a 3-vertex draw; slots
// cleared. After: r14 = the view, r13 = the render device, r12 = E, rdx = E[0]; rsp + 0x368 / + 0x3b0 = T0 / T1, + 0x380 = L + 0x50.
//
// S15 (L6244-6609). View + 0x6c0 (not with scene + 0x300 bit 1): blend + 0x3cd0, rasterizer + 0x3c58 (0x10), topology 5, VS + 0x698, PS + 0xa58, the lighting inputs
// (current env depth, G-buffer views, 0, T0, T1, E[4] -> + 0x20 -> + 0x48, + 0x4448, + 0x4458, E[7] + 0x18, 0, 0, 0, + 0x4060) in ctx + 0x980, a 3-vertex draw.
// Async context A: the 10 global CBs; env feature bit 7: SSAO_ComputePasses (0x01ee43e0); bit 6: the AO history holder H (E2 + 0x50) flips its index (+ 0x14) when
// the view runs (+ 0xa4c == -1); without shadowed lights (render device + 0x4410 / + 0x4414) the plain AO (CS globals + 0x10e8 into H[3 + index] + 0x50),
// else the shadowed AO (12 inputs: projector views + 0x4120 .. 0x4138, shadow views + 0x4188 .. 0x41a0, + 0x4450, + 0x4470, E2[7] + 0x68, the previous history;
// CB 12 = H[8] with its jitter (when engine core + 0x1bc == 0: the "_default_env" parameters + 0x2cc / + 0x2d0, two sines of the frame counter H + 0x10),
// CS globals + 0x1008[0xe + shadowed count (1..4), else 0x13]); both dispatch (H.w + 7) / 8 x (H.h + 7) / 8. A waits for its compute and gives a label that the
// graphics stream waits for (the engine's WAIT_REG_MEM; census only here). After: r13 = the render device, r8 = the view, rsp + 0x370 = feature bit 6.
//
// S16 (L6610-6758): SSAO_ComputeChain (0x01c44560: render device + 0x4620, ctx, FrameData, the env set); the Pro LOD bias; depth-stencil default, rasterizer
// + 0x3c38; the forward passes (RenderDev_DrawForwardPass 0x01c779a0) of view + 0x700 (when + 0x708; depth = the current env + 0x48) and view + 0x760 (when + 0x768;
// depth + 0x30), each with blend + 0x3ca8 and 6 targets (the first lighting target, env + 0x50 .. 0x68 (rsp + 0xa0), velocity); Pro off; 0x01c81ae0 on the
// current env; a label 0x11 the graphics stream sets to 0x10 at its end (the engine's EOP packet; the backend fence here), kept in rsp + 0x3b0; then unless scene
// + 0x300 bit 1: the Pro LOD bias and RenderDev_FullscreenPassSequence (0x01c782a0) in the Pro bracket. After: r13 = the render device, r14 = the current env depth
// view, rbx = the env feature bits, r12 = the env set, r15 = the view, rsp + 0x368 = scene + 0x300 bit 1.
//
// S17a (L6759-6994). Fog runs with env feature bit 0 and without the debug flag rsp + 0xb4; else on to 0x01c65e8e (rcx = the debug flag, rdx = 0). Targets
// unbound; FrameData + 0x31ef0 block B: the 4 shadow slot indices (+ 0xf0) = -1, then for each of the view's lights (+ 0x2c8, 0x1f0 bytes, count + 0x2d0) the
// render device's shadowed light slot (+ 0x43f0 order, + 0x41f0 records, mask high word of + 0x4400) with the same light object (+ 0x1d8) gets its index;
// 0x01c7e430 (render device, current env size), 0x01c6fd40 (render device, + 0x40b8, current env depth view, + 0x4090 size); V = view state [9]: 0x01c95b90
// (V + 0x300, view settings + 0xf0); one target slot (all empty); V + 0x310 .. + 0x1450 = B (0x1140 bytes), then from the view settings S (rsp + 0xc0): + 0x390
// = S + 0x90, + 0x3a0 = S + 0xb0, + 0x3ac = S + 0xa0, + 0x3c0 = S + 0xc0, + 0x3e0 = the fog colour (bytes + 0xd6, + 0xd5, + 0xd4, + 0xd7 as floats times the
// 0x02523980 scale), + 0x3f0 = S + 0xe0 normalised (0 when length <= 0x025389a8) with S + 0xec, + 0x3b4 = (int) B + 0x9c (the sample count), + 0x3b8 = 0,
// + 0x3bc = S + 0xd0, + 0x3d0 = per lane (+ 0x4404 & 0x02523990 lane) ? 0x02523930 lane : 0; UpdateSubresource (V + 0x1450 <- V + 0x310) on the graphics context.
// After: r13 = the graphics context, r14 = V, rbx = the sample count, the slots the passes read (rsp + 0x250 .. + 0x3c8).
//
// S17b (L6995-7500), V = the fog object, all on the graphics context G. With samples: the tile grid = the screen (0x069b1820: w = bits 1..15, h = bits 17..)
// / 32; when the tile texture V + 0x1478 is missing or of another size: a new RenderTexture (0x68 bytes, 0x01c80b60, vtable 0x026e74c0) created by 0x01c96220
// (w, h, format 0x3d, 1 mip, flags 0xa8) with its render target view (0x98 bytes: vtable 0x026fe3b0, view id from 0x067d6b28, the device's view count + 0x10090,
// resource + 0x40, format word 0x40000003d, 0x02491080), the tile buffer V + 0x1480 (tiles x 0x20 bytes, desc 0x025239a0) with its SRV + 0x1488 and UAV + 0x1490
// ("DirectX call failed" log on errors); CB 2 = V + 0x1450; SRVs (+ 0x40c8, env G-buffer 0, V + 0x1498, + 0x14a0, 0), UAVs (tile texture + 0x50, tile UAV),
// CS + 0x1818 over the tiles, SRV 4 = the tile SRV, CS + 0x1808 over the half screen / 8; cleared. Then the half-res pass into V + 0x1460 (stage CBs ctx + 0x290 /
// + 0x310 = V + 0x1450, its viewport, depth-stencil + 0x3bf8, blend + 0x3ca8, rasterizer + 0x3c10, topology 5, VS + 0x838, PS + 0xef8, 9 inputs, 3 vertices),
// two blur dispatches (CS + 0x13e8: V + 0x1460 -> + 0x1468, CS + 0x13f8: back), the composite into V + 0x1470 (PS + 0x8e8[100, or 0x62 | shadowed with samples]),
// CBs back to + 0x2db0, the env viewport. After: r13 = the render device, r14 = the depth view, rbx = the env features, r12 = the env set, rcx = 0, rdx = 1.
//
// S18a (L7501-7628). Without env features 0x41 or with the debug flag: 0x01c7f9c0 (render device, the lighting set + 0x20). Else: depth-stencil + 0x3bf8,
// RenderDevSetup_CreateTarget4068 (0x01c7f790) at the lighting set's size, blend + 0x3ca8, rasterizer + 0x3c18, topology 5, two targets (E[2] + 0x50, render
// device + 0x4078), sampler 0 = + 0x3ba0, inputs (E[1] -> + 0x20 -> + 0x48, the depth view, env + 0x20 -> + 0x48, E[8] -> + 0x90 -> + 0x48, scene textures
// settings + 0x140 / + 0x148, the previous env depth view, the fog composite (V + 0x1470 + 0x48) when fog is on, + 0x4060, E[0] -> + 0x38 -> + 0x48), the
// shader from the variant cache (0x01c8ffd0, key {0x01c905e0, rsp + 0x4c (| 0x200 with HDR + 0x18a51), 1}), 3 vertices; the lighting set moves to E[2].
// After: r13 = the render device.
//
// S18b (L7629-7801), with the depth flag (rsp + 0x9b): the Pro LOD bias; D = DefaultEnvTexture (view + 0x290); the render object's viewport; targets
// unbound; ClearRenderTargetView (D[4] + 0x50, the 0x02523930 colour); view + 0xa49: 0x01c6eaa0 (cascade shadow mask); per shadowed light slot: 0x01c6ed40
// (decal boxes); one target (the lighting set + 0x50) with the previous env depth, depth-stencil default, blend + 0x3ca8; with view + 0x720 or + 0x4e0:
// rasterizer + 0x3c40, ctx + 0xb10 .. = (+ 0x4080, the current env depth view, D[8] -> + 0x90 -> + 0x48, scene textures settings + 0x140 / + 0x148), the
// forward pass of view + 0x718 (mode 0), the render object's viewport, 4 targets (the lighting set + 0x50, D[0] + 0x50 .. + 0x60) with the previous env + 0x30,
// the forward pass of view + 0x4d8 (mode 2), the slots cleared; Pro off; 0x01c81ae0 on the previous env. After: rcx = the view, r12 = settings, r13 = the device.
//
// S19 (L7802-7956). With custom render items (view + 0x430, count + 0x438): targets = the lighting set (count + 0x80, list + 0x50) with the current env
// + 0x48, depth-stencil + 0x3bf8, rasterizer + 0x3c40, blend + 0x3d18, items with + 0x238 bit 2: virtual + 0x58 (item, 4, the env set). Render device + 0x2e8 =
// the lighting set + 0x20 -> + 0x48 when settings + 0x5c, else 0. The async context gives a label the graphics stream waits for (the engine's WAIT_REG_MEM,
// census only here), then waits for the graphics label of S16 (rsp + 0x3b0). Engine core + 0xf8: under its spin lock (+ 0x138, word + 0x14c) every GPU job
// entry (+ 0x138 list, count + 0x140) with state + 0x74 == 2 gets virtual + 0x30 (entry, async context, FrameData). TransparentListPass (0x01c72a20: device,
// lighting set, env set, current env, previous env, view, rsp + 0x528, scene + 0x300 bit 2, fog applied without bit 2). After: r13 = the device, r14 = the view.
//
// S20 (L7957-8195). View + 0x780: targets = the lighting set with the current env + 0x48, blend + 0x3ca8, depth-stencil default, rasterizer + 0x3c40,
// ctx + 0xb10 .. = (0, 0, E[8] -> + 0x90 -> + 0x48, scene textures settings + 0x140 / + 0x148), the forward pass of view + 0x778 (mode 0). The Pro LOD bias.
// S20 field correction: +0x3bf8 supplies raster state at context +0x46c8. SetRasterizer sets depth/stencil at +0x46e0.
// Temporal resolve when (no debug flag and env features 0x88) or settings + 0x268 > 0: output O = E[1] (E[2] when E[1] is the lighting set), rasterizer
// + 0x3bf8, blend + 0x3ca8, depth-stencil + 0x3c18, topology 5, targets (O + 0x50, the history V9 + 0x14d0 [index ^ 1]) with the previous env + 0x48, 14 inputs
// (the lighting set + 0x20 view, previous depth view, E[0] + 0x20, E[8] + 0x90, scene textures, current depth view, history V9 + 0x14c0 [index], E[0] + 0x28 /
// + 0x30, the motion texture rsp + 0x58, probes + 0x87e8, + 0x4460, E[7] + 0x38 -> + 0x38), the variant cache shader (kind 2: key rsp + 0x520, or rsp + 0x380 with
// | 0x200 for HDR and & ~0x40 with rsp + 0x7c), 3 vertices, inputs cleared, the history index V9 + 0x1580 flips; else O = the lighting set. O goes to rsp + 0x3b0.
// After: rcx = the view, r12 = E, r13 = the device.
//
// S21 (L8199-8414), O = rsp + 0x3b0 (S20's output set). Custom items: targets O with the current env + 0x48, depth-stencil + 0x3bf8, rasterizer + 0x3c40,
// blend + 0x3d18, items with + 0x238 bit 3: virtual + 0x58 (item, 8, E). Without scene + 0x300 bit 1 (rsp + 0x368): FullscreenPassSequence phase 1 (device, E, O,
// previous env + 0x48, view, previous depth view). Pro off. TransparentListPass (device, O, E, previous env twice, view, rsp + 0x380, not bit 2, 0). When an
// item has bit 4: 0x01c7f9c0 (device, O + 0x20), targets O with the current env + 0x48, rasterizer + 0x3c40, ctx + 0xb10 / + 0xb18 = + 0x4080, the current depth
// view, items with bit 4: virtual + 0x58 (item, 0x10, E). Then depth-stencil + 0x3bf8, blend + 0x3ca8, rasterizer + 0x3c18, vertex buffer 0 = + 0x4018 (stride
// 0x10), input layout + 0x3d68, topology 5; on a camera cut (FrameData + 0x31ea8) or engine core + 0x1bc the velocity target is cleared to 0.
// After: r12 = E, r13 = the device.
//
// S22 (L8415-8698), A = E[10], its targets T = A + 0x28. Runs when rsp + 0x370 (env feature bit 6) and shadowed lights (+ 0x4410): A + 0xc = 0; A resized
// (0x01eeaff0) to half the previous env size when T's size * 2 differs; history H = A + 0x18 [A + 0x14] + 0x48. Pixel (settings + 0x27c bit 0 clear): T's
// viewport, stage CBs ctx + 0x2e0 / + 0x360 = A + 0x40, pass 1 into T + 0x50 (inputs 0, previous depth view, 0, H; VS + 0x718, PS + 0xb38), pass 2 into T + 0x58
// (input 0 = T[0] + 0x48; PS + 0xb48), the output set's viewport. Compute on the async context: the 10 global CBs, resource limits (virtual + 0xb8: 0x36), CB 12
// = A + 0x40, CS + 0x1148 into T[0] + 0x50, CS + 0x1158 into T[1] + 0x50 (inputs T[0] + 0x48, depth, E[7] + 0x68, H), (w + 7) / 8 x (h + 7) / 8, SRVs cleared.
// Otherwise, once (A + 0xc): T + 0x50 / + 0x58 cleared to 0 and both fast clears eliminated (0x02479db0). After: r12 = E, r13 = the device.
//
// S23 (L8700-8790). Render device + 0x2e0 = the output set + 0x20 -> + 0x48; with post filters (rsp + 0x9c) and no debug flag: targets unbound,
// PostFilterDriver (rsp + 0x860, device, graphics context, view, 0, count), stage-1 SRVs cleared (0x400 bytes); the display viewport (0x069b1824: w low
// word, h high word; rsp + 0x330 / + 0x320 the floats); targets = E[3] with the current env + 0x48 and its viewport. After: r13 = the device.
//
// S24 (L8876-8934, L9415-9422). Rsp + 0x368 = settings + 0x2e8. Without the Pro checkerboard (+ 0x8930): the final target = (E + 0x59 bit 0 and no debug
// flag) ? E[9] + 0x1548 : E[3] + 0x50 [view + 0xa4c, or 0]; the source = (AA mode rsp + 0x94 == 4) ? the output set + 0x20 -> + 0x48 : E[9] + 0x1510; one
// target, no depth, no input layout; modes 0 / 1 / 4: 0x01c71500 (device, PS 0x50 / 0x5f / 0x4e, source, 0, 0, 0); modes over 4: nothing. SMAA (2 / 3) and
// the checkerboard return to the engine. After: r10 = the view, r12 = E, r13 = the device.
// SMAA (L8935-9414), S = E[9], k = 1 - S + 0xa0, quality q = settings + 0x234, kind = settings + 0x230 (3 = temporal T2x): samplers 0 / 1 = + 0x3bb0 /
// + 0x3ba0; the edge target S + 0x90 [k] + 0x60 and the blend weights (E[4] + 0x50) cleared; no targets, no input layout, index buffer none (0x39); blend
// S + 0xe0; S + 0x100's viewport; constants S + 0xb0 = the subsample indices (kind 3: 0x025239c0 / 0x025239b0 by k and rsp + 0x368 bit 1; else 0), S + 0xc0
// = (1 / w, 1 / h, w, h) into the CB S + 0xd0 (stage CBs ctx + 0x290 / + 0x310); edges (VS + 0x888, PS + 0x8e8 [table 0x025dd760 [q]]; colour), weights
// (VS + 0x3f8 [0x025dd76c [q]], PS + 0x8e8 [0x025dd778 [q]]; edges, area / search S + 0x80), the neighbourhood blend (kind 3: into S + 0x90 [k] + 0x60 with
// PS + 0xfb8, S + 0x108 = the frame counter + 0x3c0; else into the final target with PS + 0xf48; VS + 0x898, rasterizer S + 0xe8; colour, weights E[4] +
// 0x20 -> + 0x48, velocity); kind 3: the resolve into the final target (PS + 0xfc8; current and, on consecutive frames, previous S + 0x90 views, velocity).
// Then the final target with the current env + 0x30 depth, inputs cleared, S + 0xa0 flips, stage CBs back to + 0x2db0.
//
// S25 (L9424-9738). With the async AO path (settings + 0x27c bit 0) the graphics stream waits for an async label (the engine's WAIT_REG_MEM; census only
// here). Non-HDR (+ 0x18a51 == 0), no debug flag and AA mode != 4: the lit export + 0x2e0 is set to the final view (E + 0x59 bit 0: S + 0x1538, else E[3] +
// 0x20 [view + 0xa4c or 0] + 0x48), targets unbound, PostFilterDriver (rsp + 0x860, device, ctx, view, 3, rsp + 0x9c); then with + 0x3c8: 4 targets from
// + 0x2f8 at the display viewport (rsp + 0x340 = 1), else E[3] (the view's slot, or the whole set) with the current env + 0x48 at its size; the final quad
// RenderDev_DebugTargetQuad (0x01c6ffa0: S + 0x1510, identity, zero rect, 0); + 0x2e0 and S + 0x1510 / + 0x1518 restored. RenderDev_UpdateViewConstants
// (0x01c90e20: rsp + 0x70, ctx, view, 1, 0.0); + 0x128 = scene + 0x304 (debug view mode). After: r12 = E, r13 = the device.
//
// S26 (L10169-10563). With view + 0x690, + 0x618 or + 0x630: screen-to-clip constants + 0x34c0 (2 / w, -2 / h, -1, 1 from engine core + 0x1d8) into the CB
// + 0x3500; + 0x618: RenderDev_DrawShadowSlotPass (0x01c701e0, kind 0x11). The + 0x688 items (count + 0x690): depth-stencil + 0x3bf8, blend + 0x3cb0,
// rasterizer + 0x3c18, input layout + 0x3d70, topology 4, stage CBs + 0x2900; per item with a mesh (+ 0x30): a mesh change binds its vertex / index
// buffers (a RenderTexture holder 0x28 bytes made once: 0x01c80b60, vtable 0x026e6e48, 0x01c45ba0, 0x01c45fb0) and its texture (ctx + 0x580); blend by
// + 0x44 (0: + 0x3cb0, 1: + 0x3cc0, 2: + 0x3cc8); inputs = the item texture (+ 0x20) twice; the item's two texture references (+ 0x20 / + 0x28) are released;
// shaders VS + 0x418 / PS + 0x928, or with item constants (+ 0x38 kind; + 0x28e0 <- the item's 0x20 bytes into the CB + 0x2900) VS + 0x8d8 / PS + 0xfd8 for
// the "SpellBackground" kind (hash 0x0691f170 made once); 3 x + 0x40 vertices from + 0x3c. After: SRV 0x580 cleared, CBs back to + 0x2db0; + 0x630: the
// shadow slot pass kind 0x12. After: r10 = the view, r12 = E, r13 = the device.
//
// S27 (L10565-10780): each list with its states and RenderDev_DrawIndexedAndAutoPasses (0x01c70820: device, view, kind, flag): + 0x648 (depth-stencil
// + 0x3c08, blend + 0x3ca8, input layout + 0x3d80, VS + 0x638, kind 0x13, 1), + 0x5d0 (+ 0x3bf0, + 0x3cb0, + 0x3d80, VS + 0x628, 0xe, 1), + 0x5e8 (+ 0x3bf0,
// + 0x3cb0, + 0x3d78, VS + 0x648, 0xf, 0); rasterizer + 0x3c40 and PS + 0x9e8 for all. After: r10 = the view, r12 = E, r13 = the device.
//
// S28 (L11082-11503). + 0x600: depth-stencil + 0x3bf8, blend + 0x3cb0, rasterizer + 0x3c18, input layout + 0x3d70, VS + 0x658, PS + 0x9f8, the indexed /
// auto passes (kind 0x10, 2). Without the final copy (rsp + 0x340) and not HDR: 4 targets from + 0x2f8 at the display viewport, cleared (0x025239f0) when
// + 0x3c8 is 0. UI sprites (view + 0x670, count + 0x678): screen-to-clip constants into + 0x3500, depth-stencil + 0x3bf8, blend + 0x3cb0, rasterizer + 0x3c18,
// input layout + 0x3d70, VS + 0x408, PS + 0x8f8; per batch {texture, start + 8, count + 0xc, mesh + 0x10, kind + 0x1c}: a texture in state 2 or more
// (+ 0x60) is only released; else (with a mesh) the mesh's buffers (holder as in S26), PS by the texture format (+ 0x50: 0x54 / 0x1f -> + 0x908, 0x50 -> +
// 0x918, else + 0x8f8), input 0 = its GPU view, the texture reference released, topology table 0x025384d0 [kind], vertices (kind 0: 3n, 1: n + 2, 2: 2n,
// 3: n, else 0) from start. SRV 0x580 cleared. After: r12 = E, r13 = the device.
//
// A6b-a, the object id buffers (line notes L2011-2451). When the view has any of its six instance features on (view + 0x510 / 0x528 / 0x540 / 0x558 / 0x570 / 0x588)
// and the engine core's object system exists (0x069a1b40 + 0xf0 -> [0]), its item list (system + 0x20, 0x50 bytes an item, count + 0x40; the number of items the GPU
// lists are sized for at + 0x28; lock + 0x50) fills three write-discard buffers of the render device for the GPU:
//   + 0x8880: per item a uint4 of the ids of its up to 4 objects at item + 0x08 / 0x10 / 0x18 / 0x20,
//   + 0x8888: the same for the objects at item + 0x28 / 0x30 / 0x38 / 0x40,
//   + 0x8890: per item one uint, the id of the object at item + 0x48.
// An object counts in the first two when it is active (+ 0x24 bit 0), not hidden (+ 0x240 bit 0 clear), placed (+ 0x21c != 0), larger than the engine's epsilon
// (+ 0x258 float > the constant at 0x024f1528) and has a slot (+ 0x3a8 >= 0); its id is slot + 1 (16 bits), written in order, the rest of the uint4 0. The third takes
// active objects with + 0x2d4 >= 0 (id + 0x2d4 + 1). Each buffer: the item count is read under the lock, the lock let go for the Map (context virtual + 0x98, size
// count * 16 or * 4), taken again while the ids are written, then the buffer is closed (virtual + 0xc8). At the hook r13 = the render device, rbx = the view;
// after: r13 = the render device, rcx = rbx = the view.

#include "native/post_live/own.h"
#include "native/display_stage/target.h"
#include "native/post_live/site.h"
#include "native/native_intrin.h"
#include "native/lighting_live/check.h"
// the engine computes in plain float multiplies and adds (no fused multiply-add): keep ours the same, bit for bit
#pragma clang fp contract(off)
#include <algorithm>
#include <cmath>
#include <map>
#include <mutex>
#include <span>
#include <string>
#include <vector>
#include <array>
#include <atomic>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <thread>
#include <nlohmann/json.hpp>

#include "common/logging/log.h"
#include "native/native_c_path.h"
#include "native/native_draw.h"
#include "native/native_light_publish.h"
#include "native/native_hooks.h"
#include "native/native_render_scene.h"
#include "native/shadow_live/sun.h"
#include "native/native_test_delay.h"
#include "native/native_vkb.h"
#include "native/native_vkb_fg_camera.h"
#include "native/native_c8.h"
#include "native/native_debug_server.h"
#include "native/native_vkb_graphics.h"
#include "native/native_vkb_compute.h" // C8p: DispatchNative
#include "native/native_vkb_objects.h"
#include "native/native_vkb_aa.h"
#include "native/native_shadow_census.h"
#include "native/frame_passes/finish.h"
#include "native/frame_passes/cascade_program.h"
#include "native/lighting_live/camera_depth.h"
#include "native/native_vkb_stream.h"
#include "native/shadps4/core/guest_heap.h"
#include "native/native_zpass_gen.h" // C8j: the Post family (C8PostBegin / C8PostDraw / C8PostEnd)
#include "native/geometry_live/capture.h" // (offline cave dataset)
#include "native/geometry_live/own.h"     // (the geometry scene, TLG_GBUFFER_OWN)
#include "native/fog_live/own.h"
#include "native/occlusion_live/own.h"    // (M4: the occlusion stage, TLG_M4_AO)
#include "native/native_c8_verify.h"  // r3p11: the AO downstream consumer (G's r3g7)
#include "tlg_settings.h"
#include "native/post_live/temporal.h"

namespace Core::NativeRenderScene {
/// Decoupling stage 1: the frame's draw lists that RenderScene CONSUMES (S26 overlay items, S28 UI sprites: each drawn item drops the frame's
/// reference) are per-tick data. While the scene is rendered more than once for one tick, only the last image releases them.
thread_local bool t_defer_consume = false;
std::atomic<u64> c_deferred_releases{0};
void SetDeferConsume(bool defer) {
    t_defer_consume = defer;
}
thread_local bool t_collect_consume = false;
std::vector<u64> g_collected; ///< the render thread's only
std::atomic<u64> c_collected{0}, c_collected_released{0};
void SetCollectConsume(bool collect) {
    t_collect_consume = collect;
}
void Collect(u64 object) {
    if (t_collect_consume && object != 0) {
        g_collected.push_back(object);
        c_collected.fetch_add(1, std::memory_order_relaxed);
    }
}
/// Decoupling stage 1: an image that is not the tick's first. Tick-owned work in RenderScene (S10: the GPU particle simulation, its emitter
/// uploads and group dispatches) runs for the tick's first image only; later images draw the simulated particles.
thread_local bool t_extra_image = false;
std::atomic<u64> c_s10_extra_skipped{0};
bool ExtraImage() {
    return t_extra_image;
}
void SetExtraImage(bool extra) {
    t_extra_image = extra;
}
namespace {

template <class T>
T R(u64 address) {
    T value;
    std::memcpy(&value, reinterpret_cast<const void*>(address), sizeof(T));
    return value;
}
template <class T>
void W(u64 address, T value) {
    std::memcpy(reinterpret_cast<void*>(address), &value, sizeof(T));
}
u64 Global(u64 ghidra) {
    return NativeDraw::ImageBase() + (ghidra - 0x1000000);
}

bool LegacyOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_LEGACY_ENGINE_RENDER_SCENE"); return e != nullptr && e[0] == '1'; }();
    return on;
}
/// One stage given back to the engine (debug bisect, 2026-11-29): TLG_LEGACY_RENDER_SCENE_STAGES=CascadeShadows,LightRecords,... names the stage handlers.
bool LegacyOn(const char* stage) {
    if (LegacyOn()) {
        return true;
    }
    static const std::string list = [] {
        const char* e = std::getenv("TLG_LEGACY_RENDER_SCENE_STAGES"); // names separated by ',' or ';'
        std::string v = e != nullptr ? "," + std::string{e} + "," : std::string{};
        std::replace(v.begin(), v.end(), ';', ',');
        return v;
    }();
    return !list.empty() && list.find("," + std::string{stage} + ",") != std::string::npos;
}

struct SpinLock {
    std::atomic_ref<u32> word;
    explicit SpinLock(u64 address) : word(*reinterpret_cast<u32*>(address)) {}
    void Take() {
        for (u32 expected = 0; !word.compare_exchange_weak(expected, 1); expected = 0) {
            std::this_thread::yield();
        }
    }
    void Give() {
        u32 held = 1;
        word.compare_exchange_strong(held, 0);
    }
};

using MapFn = s32(PS4_SYSV_ABI*)(u64, u64, u32, u32, u32, u32, u64);
using UnmapFn = void(PS4_SYSV_ABI*)(u64, u64, u32);

constexpr u64 EngineCore = 0x069a1b40, Epsilon = 0x024f1528, ObjectIdBuffersEnd = 0x01c5d2a4;

std::atomic<u64> ids_frames{0}, ids_items{0}, ids_map_failed{0};
std::array<std::atomic<u64>, 2> ids_items_image{}; ///< stage 2: items per twin image (kind 2 list), set while the twin census runs
extern "C" uint32_t runtime_thread_tcb_offset(void);

/// The guest thread's TCB (the engine reads it as fs:[0]; the port keeps it in a TEB TLS slot, src/runtime_thread.c).
u64 GuestTcb() {
    return __readgsqword(runtime_thread_tcb_offset());
}

/// An engine object with a 32-bit reference count at + 8 (0xdeadc0de once destroyed): the engine's release.
void ReleaseRef32(u64 object) {
    if (object == 0 || R<u32>(object + 8) == 0xdeadc0deu) {
        return;
    }
    std::atomic_ref<u32> refs(*reinterpret_cast<u32*>(object + 8));
    if (refs.fetch_sub(1) != 1) {
        return;
    }
    if ((R<u8>(GuestTcb() - 0x48) & 1) == 1) {
        refs.store(0xdeadc0deu);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(R<u64>(R<u64>(object) + 0x10))(object);
    } else {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(0x01cd54c0))(object); // the engine's deferred delete
    }
}

std::atomic<u64> s2_frames{0};
std::atomic<u64> s3_frames{0}, s3_lights{0}, s3_second{0}, s3_projectors{0}, s3_verify_frames{0}, s3_verify_records{0}, s3_verify_exact{0}, s3_verify_close{0},
    s3_verify_differ{0};
std::atomic<u32> s3_first_differ_offset{0xffffffffu};
constexpr u64 LightRecordsEnd = 0x01c5ba65;
std::atomic<u64> s5_frames{0}, s5_async_posts{0}, s5_waits{0}, s5_zpasses{0}, s5_gbuffer{0};
// C8k census: the six-target secondary G-buffer lists (view + 0x6d0 / + 0x6e8; The Nest): frames with them, lists with entries, entries (the count words + 0x6d8 /
// + 0x6f0), by list
std::atomic<u64> s5_second_frames{0}, s5_second_lists[2]{}, s5_second_entries[2]{};
constexpr u64 GBufferFirstEnd = 0x01c5dbf5, PostFilterDriver = 0x01c6ccb0, ClearRtv = 0x02483380, ProOn = 0x01c6e1e0, ProOff = 0x01c6e670,
              DrawGBufferPrimitives = 0x01c76710;
std::atomic<u64> s6_frames{0}, s6_scene_lists{0}, s6_zpasses{0};
constexpr u64 GBufferSecondEnd = 0x01c5e049, ExCsDepthCopy = 0x0248e800, ProLodBias = 0x01c6e320, ProFrameParity = 0x0691f098, EnvFinish = 0x01c81ae0;
std::atomic<u64> s7_frames{0}, s7_decals{0}, s7_frames_with{0}, s7_no_textures{0};
constexpr u64 DeferredDecalsEnd = 0x01c5e70c, CubeGuard = 0x0691f0b0, CubeCorners = 0x0691f0c0, CubeCornerSource = 0x024fd9a0, CubeIndices = 0x025b0460,
              GuardAcquire = 0x024bd958, GuardRelease = 0x024bd8e8, DecalObject = 0x01d67680, DecalTextures = 0x01c92b60, DrawVertices = 0x02488220;
std::atomic<u64> s9_frames{0};
std::atomic<u64> s10a_frames{0}, s10a_simulations{0}, s10a_emitters{0}, s10_group_dispatches{0};
std::atomic<u64> s11_frames{0}, s11_spot_boxes{0};
std::atomic<u64> s12_frames{0}, s12_no_sky{0}, s12_mesh{0}, s12_atmosphere_engine{0}, s12_atmosphere{0}, s12_clouds{0};
std::atomic<u64> s12v_frames{0}, s12v_exact{0}, s12v_differ{0};
std::atomic<u32> s12v_first_offset{0xffffffffu};
thread_local u8 t_s12_ours[0xc0];
thread_local bool t_s12_armed = false;
bool S12VerifyOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_RS_VERIFY"); return e != nullptr && std::string{e}.find("s12") != std::string::npos; }();
    return on;
}
/// The atmosphere constant block (render device + 0x3810, 0xc0 bytes) into `out`, in the engine's float order.
void BuildAtmosphereBlock(u64 view, u8* out) {
    const u64 scene = R<u64>(view + 0x448);
    const u64 S = R<u64>(scene + 0x2b8), E = R<u64>(scene + 0x2b0);
    const u64 o = reinterpret_cast<u64>(out);
    const float k255 = R<float>(Global(0x024f1538));
    const u8 hdr = R<u8>(R<u64>(Global(0x0689eed8)) + 0x18a51);
    const float hdr_scale = R<float>(Global(0x02538998) + (hdr != 0 ? 4 : 0));
    const float hdr_scale2 = R<float>(Global(0x025389a0) + 4ull * hdr);
    const auto byte = [](u64 a) { return static_cast<float>(R<u8>(a)); };
    const float sky_scale = R<float>(S + 0xa4) * k255;
    const float c2 = sky_scale * byte(S + 0xa2), c1 = byte(S + 0xa1) * sky_scale, c0 = byte(S + 0xa0) * sky_scale;
    const u32 a8 = R<u32>(S + 0xa8);
    float r2, r1, r0;
    if (R<u32>(view + 0x334) == 0) {
        const float q7 = R<float>(S + 0xb8), q8 = R<float>(S + 0xb0), q152 = R<float>(S + 0xb4), q156 = R<float>(S + 0xbc);
        const float f172 = static_cast<float>(R<u32>(S + 0xa0) >> 24) * k255;
        W<float>(o + 0x30, (q8 * -q7 - q7 * q8) + (q152 * R<float>(Global(0x024f153c))) * q156);
        const float f159 = q156 * q8 - q152 * q7;
        W<float>(o + 0x34, f159 + f159);
        W<float>(o + 0x38, (q152 * q152 - q7 * q7) - (q156 * q156 - q8 * q8));
        W<u32>(o + 0x3c, 0);
        W<float>(o + 0x40, c2);
        W<float>(o + 0x44, c1);
        W<float>(o + 0x48, c0);
        W<float>(o + 0x4c, f172);
        const float t = k255 * R<float>(S + 0xac);
        const float g = t * hdr_scale;
        r2 = (byte(S + 0xaa) * hdr_scale) * t;
        r1 = g * byte(S + 0xa9);
        r0 = g * static_cast<float>(a8 & 0xff);
    } else {
        std::memcpy(out + 0x30, reinterpret_cast<const void*>(view + 0x350), 0x10);
        W<float>(o + 0x40, c2 * R<float>(view + 0x340));
        W<float>(o + 0x44, c1 * R<float>(view + 0x344));
        W<float>(o + 0x48, c0 * R<float>(view + 0x348));
        W<u32>(o + 0x4c, R<u32>(view + 0x34c));
        const float t = R<float>(S + 0xac) * k255;
        r2 = ((c2 * hdr_scale) * byte(S + 0xaa)) * t;
        r1 = ((c1 * hdr_scale) * t) * byte(S + 0xa9);
        r0 = ((c0 * hdr_scale) * t) * static_cast<float>(a8 & 0xff);
    }
    W<float>(o + 0x50, r2);
    W<float>(o + 0x54, r1);
    W<float>(o + 0x58, r0);
    W<float>(o + 0x5c, static_cast<float>(a8 >> 24) * k255);
    const float u = k255 * R<float>(S + 0x6c), v = k255 * R<float>(E + 0x17c);
    W<float>(o + 0x00, ((u * byte(S + 0x6a)) * byte(E + 0x17a)) * v);
    W<float>(o + 0x04, ((byte(S + 0x69) * u) * v) * byte(E + 0x179));
    W<float>(o + 0x08, ((static_cast<float>(R<u32>(S + 0x68) & 0xff) * u) * v) * byte(E + 0x178));
    W<float>(o + 0x0c, static_cast<float>(R<u32>(S + 0x68) >> 24) * k255);
    W<u32>(o + 0x10, R<u32>(S + 0x13c));
    W<u32>(o + 0x14, R<u32>(S + 0x10c));
    W<u32>(o + 0x18, R<u32>(S + 0x138));
    W<float>(o + 0x1c, R<float>(S + 0x130) + R<float>(Global(0x024f1540)));
    std::memcpy(out + 0x20, reinterpret_cast<const void*>(S + 0x114), 0x10);
    std::memcpy(out + 0x60, reinterpret_cast<const void*>(S + 0x70), 0x30);
    W<u32>(o + 0x90, R<u32>(S + 0x124));
    W<u32>(o + 0x94, R<u32>(S + 0x128));
    W<u32>(o + 0x98, R<u32>(S + 0x108));
    W<u32>(o + 0x9c, 0);
    W<u32>(o + 0xa0, R<u32>(S + 0x140));
    W<u32>(o + 0xa4, R<u32>(S + 0x104));
    W<u32>(o + 0xa8, R<u32>(S + 0x110));
    const float density = R<float>(S + 0x14c);
    W<float>(o + 0xac, density > 0.0f ? density : 0.0f);
    W<u32>(o + 0xb0, R<u32>(S + 0x144));
    W<float>(o + 0xb4, hdr_scale2 * R<float>(S + 0x148));
    W<u64>(o + 0xb8, R<u64>(S + 0x150));
}
std::atomic<u64> s13_frames{0}, s13_depth_flag{0}, s13_callbacks{0};
std::atomic<u64> s14_frames{0}, s14_lit{0}, s14_first_compute{0}, s14_first_pixel{0}, s14_second_compute{0}, s14_second_pixel{0}, s14_special{0};
std::atomic<u64> s15_frames{0}, s15_rests{0}, s15_second_pass{0}, s15_ssao{0}, s15_ao_plain{0}, s15_ao_shadowed{0}, s15_jitter{0};
std::atomic<u64> s16_frames{0}, s16_forward{0}, s16_fullscreen{0};
std::atomic<u64> s17_frames{0}, s17_fog{0}, s17_lit_slots{0};
std::atomic<u64> s17b_frames{0}, s17b_march{0}, s17b_rebuilds{0}, s17b_errors{0};
std::atomic<u64> s18a_frames{0}, s18a_applied{0};
std::atomic<u64> s18b_frames{0}, s18b_depth_flag{0}, s18b_shadow_mask{0}, s18b_boxes{0}, s18b_forward{0};
std::atomic<u64> s19_frames{0}, s19_callbacks{0}, s19_gpu_jobs{0};
std::atomic<u64> s20_frames{0}, s20_forward{0}, s20_resolve{0};
std::atomic<u64> s21_frames{0}, s21_bit3{0}, s21_bit4{0}, s21_fullscreen{0}, s21_cuts{0}, s21_engine_path{0};
std::atomic<u64> s22_frames{0}, s22_pixel{0}, s22_compute{0}, s22_cleared{0}, s22_resized{0};
std::atomic<u64> s23_frames{0}, s23_filters{0};
std::atomic<u64> s24_frames{0}, s24_modes[6]{}, s24_pro{0}, s24_smaa{0}, s24_temporal{0};
std::atomic<u64> s25_frames{0}, s25_waits{0}, s25_post{0}, s25_engine{0}, s25_debug{0};
// C8n (native plan/c8/c8m-s25-contract.md; TLG_C8_S25=1, default off): S25's HDR branch (render device + 0x18a51, not Pro) and the HDR output tail after S28
// in port code. hdr: S25 HDR frames done by the port (hdr_post: with PostFilterDriver mode 3, hdr_skip: + 0xb4 / AA mode 4, no post chain); pro: Pro
// checkerboard frames left to the engine (0x01c6942b as before); out: HDR output draws by the port; out_engine: tails left to the engine (over 8 targets).
std::atomic<u64> s25_hdr{0}, s25_hdr_post{0}, s25_hdr_skip{0}, s25_pro{0}, s25_out{0}, s25_out_engine{0};
/// TLG_C8_S25=1: the S25 HDR branch and the HDR output tail in port code (C8n). Unset: both stay with the engine, as before (bit-identical).
bool S25PortOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_C8_S25"); return e != nullptr && e[0] == '1'; }();
    return on;
}
std::atomic<u64> s26_frames{0}, s26_items{0}, s26_holders{0};
std::atomic<u64> s27_frames{0}, s27_lists{0}, s27_spheres{0};
std::atomic<u64> s28_frames{0}, s28_list{0}, s28_sprites{0}, s28_released{0}, s28_cleared{0};
std::atomic<u64> s4_frames{0}, s4_probes{0}, s4_items{0}, s4_decals{0}, s4_decal_lights{0};
constexpr u64 SceneRecordsEnd = 0x01c5c67d, SortFn = 0x024bd948, ItemCompare = 0x01c6cc80, DecalRecord = 0x01c59160, CasterList = 0x01c804a0,
              FrameHook = 0x01d4c160, FrameHookObject = 0x069a3838;
constexpr u64 SceneSetupEnd = 0x01c5a1d0, DefaultEnvTexture = 0x01c58e50, JitterTable = 0x01c92420;
std::atomic<u64> s1_frames{0}, s1_clears{0}, s1_static_copies{0}, s1_zpasses{0};
// Observe decisions only. Reuse S1's existing reads, without requesting
// another cache lookup, any texture transitions or any command changes.
bool WatchCascades() {
    static const bool on=[] {
        const char* p=std::getenv("TLG_M4_CASCADES");
        return p && p[0]=='1' && !p[1];
    }();
    return on;
}
// This probe only reads the queue. Pair each S1 request with that same
// layer's GPU result before any downstream pass. Never wait for a submit
// or retain a guest object on a worker. Bound the outstanding readbacks.
namespace CascadeProbe {
namespace O=Core::Vkb::Stream::Outcheck;
using Start=frame_passes::Cascade::Start;
bool Enabled() {
    static const bool on=[] {
        const auto* p=std::getenv("TLG_M4_CASCADE_DEPTH");
        return p && p[0]=='1' && !p[1];
    }();
    return on && WatchCascades();
}
std::mutex mutex;
nlohmann::json results=nlohmann::json::array();
std::array<std::array<unsigned,5>,4> attempts{};
struct Sample {
    u64 dsv{},before{},pending{};
    nlohmann::json facts;
};
std::array<Sample,4> slots{};
void Record(Sample& s,const char* why) {
    std::scoped_lock lock(mutex);
    if(why)s.facts["failure"]=why;
    results.push_back(std::move(s.facts));
    s={};
}
void Poll() {
    for(auto& s:slots)if(s.pending) {
        O::SnapDiff d{};
        const auto state=O::SnapshotDiffResult(s.pending,d);
        if(state==O::ProbeState::Pending)continue;
        if(state!=O::ProbeState::Ready || d.a_untaken || d.layers!=1) {
            Record(s,"missing_or_wrong_layer");
            continue;
        }
        s.facts["depth"]={{"before",d.hash_a},{"after",d.hash_b},{"texels",d.texels},
            {"changed",d.differing},{"clear_to_drawn",d.a_clear_b_drawn},{"drawn_to_clear",d.b_clear_a_drawn}};
        Record(s,nullptr);
    }
}
void Begin(u32 i,u64 target,Start start,bool nativeClear=false) {
    auto& s=slots[i];
    auto& n=attempts[i][static_cast<unsigned>(start)];
    if(!target || s.pending || s.before || n>=3)return;
    ++n;
    s.dsv=R<u64>(target+0x10);
    s.facts={{"frame",s1_frames.load()},{"layer",i},{"initial",static_cast<unsigned>(start)},{"target",s.dsv}};
    s.facts["native_clear"]=nativeClear;
    const char* why=nullptr;
    Core::Vkb::Graphics::FlushBatch();
    s.before=O::SnapshotTake(s.dsv,true,Core::Vkb::GraphicsQueue,why);
    if(!s.before)Record(s,why?why:"before");
}
void Inputs(u32 i,u64 camera,u32 count) {
    auto& s=slots[i];
    if(!s.before)return;
    s.facts["count"]=count;
    std::array<u32,16> matrix{};
    for(u32 j=0;j<16;++j)matrix[j]=R<u32>(camera+0x40+4*j);
    s.facts["matrix"]=matrix;
}
void End(u32 i,bool z) {
    auto& s=slots[i];
    if(!s.before)return;
    s.facts["z"]=z;
    const char* why=nullptr;
    Core::Vkb::Graphics::FlushBatch();
    const u64 after=O::SnapshotTake(s.dsv,true,Core::Vkb::GraphicsQueue,why);
    if(after) {
        s.pending=O::SnapshotDiff(s.before,after,Core::Vkb::GraphicsQueue,why);
        O::SnapshotDrop(after);
    }
    O::SnapshotDrop(s.before);
    s.before=0;
    if(!s.pending)Record(s,why?why:"after");
}
nlohmann::json Report() {
    std::scoped_lock lock(mutex);
    return results;
}
}
struct CascadeCounts {
    std::atomic<u64> agree{},differ{},zero{},one{},restore{},preserve{},select{},zpass{},missing_cache{},missing_view{},empty{};
};
std::array<CascadeCounts,4> cascade_counts{};
std::array<LightingOwn::DepthCount,4> sunClear{};
std::atomic<u64> sunAccepted{},sunRefused{},sunDiscarded{};
int SunClearMode() {
    static const int mode=[] {
        const auto* v=std::getenv("TLG_M4_SUN_CLEAR");
        return !v?0:!std::strcmp(v,"1")?1:!std::strcmp(v,"exercise")?2:0;
    }();
    return mode;
}
std::atomic<u64> cascade_unsupported{},cascade_inactive{};
std::atomic<u64> cascade_sequence_equal{},cascade_sequence_different{};
nlohmann::json CascadeReport() {
    nlohmann::json slots=nlohmann::json::array();
    for(const auto& s:cascade_counts)slots.push_back({
        {"agree",s.agree.load()},{"differ",s.differ.load()},{"clear_zero",s.zero.load()},
        {"clear_one",s.one.load()},{"restore",s.restore.load()},{"preserve",s.preserve.load()},
        {"selected",s.select.load()},{"z_passes",s.zpass.load()},{"cache_lookup_missing",s.missing_cache.load()},
        {"cache_view_missing",s.missing_view.load()},{"empty_selected",s.empty.load()}});
    nlohmann::json reports=nlohmann::json::array();
    for(const auto& counts:sunClear) reports.push_back({{"recorded",counts.recorded.load()},
        {"submitted",counts.submitted.load()},{"last",counts.last.load()}});
    return {{"native_clear",{{"accepted",sunAccepted.load()},{"refused",sunRefused.load()},
        {"discarded",sunDiscarded.load()},{"completed",SunClearMode()?Vkb::Stream::CompletedValue():0},{"layers",reports}}},
        {"depth_samples",CascadeProbe::Report()},{"on",WatchCascades()},{"inactive",cascade_inactive.load()},
            {"sequence_equal",cascade_sequence_equal.load()},{"sequence_different",cascade_sequence_different.load()},
            {"unsupported",cascade_unsupported.load()},{"slots",std::move(slots)}};
}

constexpr u64 CascadeShadowsEnd = 0x01c59cbd, ShadowClearDepth = 0x024f151c, ShadowBlendFactors = 0x02523930;
constexpr u64 ClearDepthStencil = 0x024860c0, StaticDepthCopy = 0x01c6ca70, GetGpuTexture = 0x01c59060, ViewConstants = 0x01c90e20, DrawZPass = 0x01c74a00,
              DecompressDepth = 0x0247c680;
using ClearDepthFn = void(PS4_SYSV_ABI*)(u64, u64, u32, u32, float);
using StaticCopyFn = void(PS4_SYSV_ABI*)(u64, u32, u64, u64);
using Call2 = u64(PS4_SYSV_ABI*)(u64, u64);
using ViewConstantsFn = void(PS4_SYSV_ABI*)(u64, u64, u64, u32, float);

/// The render device's shadow pass states and a full square viewport of the shadow map size, no colour targets, `depth` as the depth target.
void ShadowPassTarget(u64 rd, u64 depth) {
    u64 ctx = R<u64>(rd + 0x2d8);
    if (R<u64>(ctx + 0x46c8) != R<u64>(rd + 0x3bf0)) {
        W<u64>(ctx + 0x46c8, R<u64>(rd + 0x3bf0));
        W<u8>(ctx + 0x46d8, 1);
        ctx = R<u64>(rd + 0x2d8);
    }
    W<u64>(ctx + 0x46f0, R<u64>(rd + 0x3ce0));
    std::memcpy(reinterpret_cast<void*>(ctx + 0x46f8), reinterpret_cast<const void*>(Global(ShadowBlendFactors)), 0x10);
    W<u32>(ctx + 0x4708, 0xffffffffu);
    W<u8>(ctx + 0x470c, 1);
    ctx = R<u64>(rd + 0x2d8);
    W<u64>(ctx + 0x46e0, R<u64>(rd + 0x3c10));
    W<u32>(ctx + 0x46e8, 0);
    W<u8>(ctx + 0x46ec, 1);
    const float size = static_cast<float>(R<u32>(rd + 0x4118));
    ctx = R<u64>(rd + 0x2d8);
    W<u32>(ctx + 0x44e8, 1);
    W<u32>(ctx + 0x44ec, 0);
    W<u32>(ctx + 0x44f0, 0);
    W<float>(ctx + 0x44f4, size);
    W<float>(ctx + 0x44f8, size);
    W<u32>(ctx + 0x44fc, 0);
    W<u32>(ctx + 0x4500, 0x3f800000);
    W<u8>(ctx + 0x466c, 1);
    ctx = R<u64>(rd + 0x2d8);
    std::memset(reinterpret_cast<void*>(ctx + 0x44a4), 0, 0x20);
    std::memset(reinterpret_cast<void*>(ctx + 0x4484), 0, 0x20);
    W<u32>(ctx + 0x44c4, 0);
    W<u8>(ctx + 0x44c8, 1);
    W<u64>(ctx + 0x44d0, depth);
    W<u8>(ctx + 0x44d8, 1);
}

bool CountsInGroup(u64 object, float epsilon) {
    return object != 0 && (R<u8>(object + 0x24) & 1) != 0 && (R<u8>(object + 0x240) & 1) == 0 && R<u32>(object + 0x21c) != 0 &&
           epsilon < R<float>(object + 0x258) && R<s32>(object + 0x3a8) >= 0;
}

/// One of the three id buffers: `kind` 0 / 1 the uint4 groups (objects at item + 8 + 0x20 * kind ...), 2 the single ids.
void FillIdBuffer(u64 rd, u64 sp, u64 system, SpinLock& lock, u32 kind, float epsilon) {
    lock.Take();
    const u32 sized = R<u32>(system + 0x28);
    lock.Give();
    const u32 bytes = kind == 2 ? sized << 2 : sized << 4;
    if (bytes == 0) {
        return;
    }
    const u64 ctx = R<u64>(rd + 0x2d8), vtable = R<u64>(ctx);
    const u64 buffer = R<u64>(rd + 0x8880 + 8ull * kind);
    if (reinterpret_cast<MapFn>(R<u64>(vtable + 0x98))(ctx, buffer, 0, 4, 0, bytes, sp + 0x820) < 0) {
        ids_map_failed.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const u64 out = R<u64>(sp + 0x820);
    lock.Take();
    const u64 items = R<u64>(system + 0x20);
    u32 count = 0;
    for (; count < R<u32>(system + 0x40); ++count) {
        const u64 item = items + 0x50ull * count;
        if (kind == 2) {
            const u64 object = R<u64>(item + 0x48);
            W<u32>(out + 4ull * count, 0);
            if (object != 0 && (R<u8>(object + 0x24) & 1) != 0 && R<s32>(object + 0x2d4) >= 0) {
                W<u32>(out + 4ull * count, (R<u32>(object + 0x2d4) + 1) & 0xffff);
            }
            continue;
        }
        const u64 group = out + 0x10ull * count;
        std::memset(reinterpret_cast<void*>(group), 0, 0x10);
        u32 n = 0;
        for (u32 slot = 0; slot < 4; ++slot) {
            const u64 object = R<u64>(item + 8 + 0x20ull * kind + 8ull * slot);
            if (CountsInGroup(object, epsilon)) {
                W<u32>(group + 4ull * n, (R<u32>(object + 0x3a8) + 1) & 0xffff);
                ++n;
            }
        }
    }
    lock.Give();
    reinterpret_cast<UnmapFn>(R<u64>(vtable + 0xc8))(ctx, buffer, 0);
    ids_items.fetch_add(count, std::memory_order_relaxed);
    if (kind == 2) {
        if (const u32 image = Core::TestDelay::TwinImageNow(); image < 2) {
            ids_items_image[image].fetch_add(count, std::memory_order_relaxed);
        }
    }
}

} // namespace

u64 PS4_SYSV_ABI CascadeShadows(GuestHooks::MidContext* c) {
    if (LegacyOn("CascadeShadows")) {
        return 0;
    }
    const u64 rd = c->r13, view = c->r14, sp = c->rsp;
    const u32 cascades = R<u8>(view + 0xa49);
    const bool watch=WatchCascades() && cascades>=2 && cascades<=4;
    const bool sample=CascadeProbe::Enabled();
    if(sample)CascadeProbe::Poll();
    if(Core::ShadowLive::SunZ())Core::ShadowLive::PollSun();
    if(WatchCascades() && !watch) {
        if(cascades)++cascade_unsupported;
        else ++cascade_inactive;
    }
    if (cascades != 0) {
        const bool cache2_valid = R<u32>(view + 0xa14) != 0, cache_mode = R<u32>(view + 0xa18) != 0;
        bool cascade3 = R<u32>(view + 0xa20) != 0;
        bool draw2 = R<u32>(view + 0xa1c) != 0; // cascade 2 has a static cache and was not filled from it
        const float lod = R<float>(view + 0x360);
        const float one = R<float>(Global(ShadowClearDepth));
        const bool near_on = R<u32>(view + 0xa10) != 0;
        using Start=frame_passes::Cascade::Start;
        using Cache=frame_passes::CascadeInputs::Cache;
        frame_passes::CascadeInputs request{cascades,near_on};
        frame_passes::Cascades seen{};
        using Op=frame_passes::CascadeOp;
        frame_passes::CascadeProgram observed;
        u32 populated=0, suppressed=0;
        if(watch) {
            request.far[0]={draw2,cache2_valid};
            request.far[1]={cascade3,cache_mode};
            for(u32 i=2;i<cascades;++i)seen[i].start=Start::Preserve;
        }
        u32 cleared = 0;
        const auto depth_target = [&](u32 i) { return R<u64>(rd + 0x41b8 + 8ull * i); };
        // A preserved layer and a texture restore are external producers.
        // Never announce either as initialized by a clear.
        std::optional<frame_passes::Cascades> native;
        u32 ourClears{};
        if(SunClearMode() && cascades>=2 && cascades<=4 && one==1.f) {
            auto facts=request;
            facts.firstInRange=!(R<float>(view+0x9d0)<0.f);
            facts.far[0]={draw2,cache2_valid};
            facts.far[1]={cascade3,cache_mode};
            for(u32 layer=2;layer<cascades;++layer) {
                auto& f=facts.far[layer-2];
                if(f.refresh && f.useCache && R<u64>(view+0xa28+8ull*(layer-2))) f.texture=Cache::Pending;
            }
            native=frame_passes::CascadeRequests(facts);
        }
        const auto clear = [&](u32 i, float depth) {
            bool done=false;
            if(native && ((*native)[i].start==Start::ClearOne || (*native)[i].start==Start::ClearZero)) {
                const auto planned=(*native)[i].start==Start::ClearOne?1.f:0.f;
                const bool discard=SunClearMode()==2 && (s1_frames.load()+i)%5==0;
                if(discard) ++sunDiscarded;
                else if(planned==depth && depth_target(i) &&
                        Vkb::ClearSunLayer(R<u64>(depth_target(i)+0x10),i,planned,sunClear[i])) {
                    done=true;
                    ourClears|=1u<<i;
                    ++sunAccepted;
                } else ++sunRefused;
            }
            if(!done) reinterpret_cast<ClearDepthFn>(Global(ClearDepthStencil))(R<u64>(rd + 0x2d8), depth_target(i), 1, 0, depth);
            cleared |= 1u << i;
            if(watch)seen[i].start=depth==1.f ? Start::ClearOne : depth==0.f ? Start::ClearZero : Start::Inactive;
            if(watch)observed.Add(depth==1.f ? Op::ClearOne : Op::ClearZero,i);
            s1_clears.fetch_add(1, std::memory_order_relaxed);
        };
        const auto copy_static = [&](u32 i, u64 texture) {
            if(watch && sample) CascadeProbe::Begin(i,depth_target(i),Start::RestoreDepth);
            const u64 gpu = reinterpret_cast<Call2>(Global(GetGpuTexture))(rd, texture);
            const u64 srv = gpu != 0 ? R<u64>(gpu + 0x48) : 0;
            reinterpret_cast<StaticCopyFn>(Global(StaticDepthCopy))(R<u64>(rd + 0x2d8), R<u32>(rd + 0x4118), depth_target(i), srv);
            s1_static_copies.fetch_add(1, std::memory_order_relaxed);
            if(watch) {
                seen[i].start=Start::RestoreDepth;
                observed.Add(Op::Restore,i);
                if(!gpu)++cascade_counts[i].missing_cache;
                else if(!srv)++cascade_counts[i].missing_view;
            }
        };
        for (u32 i = 0; i < cascades; ++i) {
            if (i < 2) {
                clear(i, near_on ? one : 0.0f);
            } else if (i == 2) {
                if (!draw2) {
                    continue;
                }
                const u64 cached = R<u64>(view + 0xa28);
                if(watch && cached)request.far[0].texture=Cache::Pending;
                if (!cache2_valid || cached == 0) {
                    clear(2, one);
                } else {
                    copy_static(2, cached);
                    draw2 = false;
                }
            } else if (i == 3) {
                if (!cascade3) {
                    continue;
                }
                const u64 cached = R<u64>(view + 0xa30);
                if(watch && cached)request.far[1].texture=Cache::Pending;
                if (cache_mode && cached != 0) {
                    copy_static(3, cached);
                    cascade3 = false;
                } else {
                    clear(3, one);
                }
            } else {
                clear(i, one);
            }
        }
        if(watch && sample)for(u32 i=0;i<cascades;++i)
            if(seen[i].start!=Start::RestoreDepth) CascadeProbe::Begin(i,depth_target(i),seen[i].start,bool(ourClears&(1u<<i)));
        for (u32 i = 0; i < cascades; ++i) {
            bool cached_flag = false;
            if (i == 0) {
                const bool outside=0.0f > R<float>(view + 0x9d0);
                if(watch)request.firstInRange=!outside;
                if (outside || !near_on) {
                    continue;
                }
            } else if (i == 1) {
                if (!near_on) {
                    continue;
                }
            } else if (i == 2) {
                if (!draw2) {
                    continue;
                }
                cached_flag = cache2_valid;
            } else if (i == 3) {
                if (!cascade3) {
                    continue;
                }
                cached_flag = cache_mode;
            }
            const u64 cascade_view = R<u64>(view + 0x7a8 + 8ull * i);
            if(watch) {
                seen[i].selectCasters=true;
                seen[i].cacheFlag=cached_flag;
            }
            ShadowPassTarget(rd, depth_target(i));
            if(watch)observed.Add(Op::SetTarget,i);
            const auto objects=R<u32>(cascade_view+0x480);
            if(watch && sample)CascadeProbe::Inputs(i,cascade_view,objects);
            if (objects == 0) {
                if(watch)++cascade_counts[i].empty;
                continue;
            }
            reinterpret_cast<ViewConstantsFn>(Global(ViewConstants))(rd + 0x2910, R<u64>(rd + 0x2d8), cascade_view, 0, lod);
            if(watch) {
                populated|=1u<<i;
                observed.Add(Op::Constants,i);
            }
            const u64 pass = sp + 0x860;
            W<u64>(pass + 0x00, cascade_view + 0x478);
            W<u32>(pass + 0x08, i + 5);
            W<u8>(pass + 0x0c, cached_flag ? 1 : 0);
            W<u8>(pass + 0x0d, 0);
            W<u32>(pass + 0x10, 0);
            W<u8>(pass + 0x14, 0);
            W<u32>(pass + 0x18, R<u32>(view + 0xa08));
            W<u8>(pass + 0x1c, 0);
            W<u8>(pass + 0x1d, 0);
            W<u32>(pass + 0x20, 3);
            W<u64>(pass + 0x28, 0);
            if ((Core::TestDelay::SkipShadows() & 1) != 0) [[unlikely]] { // shadow bound (test only): the cascade's z-pass not drawn
                if(watch)suppressed|=1u<<i;
                continue;
            }
            const bool stage=Core::ShadowLive::SunZ() && !cached_flag && one==1.f &&
                (ourClears & (1u<<i)) && Core::ShadowLive::StageSun(cascade_view,i);
            reinterpret_cast<Call2>(Global(DrawZPass))(rd, pass);
            s1_zpasses.fetch_add(1, std::memory_order_relaxed);
            if(stage) {
                Core::Vkb::Graphics::FlushBatch();
                Core::ShadowLive::CompareSunDepth(rd,cascade_view,depth_target(i),i,false);
                Core::Vkb::Stream::StageCommit(); // on any refusal this still contains the original commands
            } else if(Core::ShadowLive::CompareSun() && !Core::ShadowLive::SunZ())
                Core::ShadowLive::CompareSunDepth(rd,cascade_view,depth_target(i),i,cached_flag);
            if(watch) {
                observed.Add(Op::ZPass,i,cached_flag);
                ++cascade_counts[i].zpass;
            }
        }
        if(watch) {
            const auto wants=frame_passes::CascadeRequests(request);
            for(u32 i=0;i<cascades;++i) {
                if(sample)CascadeProbe::End(i,((populated & ~suppressed)>>i)&1);
                auto& s=cascade_counts[i];
                if(wants && (*wants)[i]==seen[i])++s.agree;
                else ++s.differ;
                if(seen[i].selectCasters)++s.select;
                switch(seen[i].start) {
                case Start::ClearZero: ++s.zero; break;
                case Start::ClearOne: ++s.one; break;
                case Start::RestoreDepth: ++s.restore; break;
                case Start::Preserve: ++s.preserve; break;
                case Start::Inactive: break;
                }
            }
        }
        for (u32 i = 0; i < cascades; ++i) {
            if ((cleared >> i & 1) != 0) {
                reinterpret_cast<Call2>(Global(DecompressDepth))(R<u64>(rd + 0x2d8), R<u64>(depth_target(i) + 0x30));
                if(watch)observed.Add(Op::Decompress,i);
            }
        }
        if(watch) {
            const auto wants=frame_passes::CascadeRequests(request);
            if(wants && !observed.overflow && frame_passes::Sequence(*wants,populated,suppressed)==observed)
                ++cascade_sequence_equal;
            else ++cascade_sequence_different;
        }
    }
    c->r13 = rd;
    c->r14 = view;
    s1_frames.fetch_add(1, std::memory_order_relaxed);
    return Global(CascadeShadowsEnd);
}

u64 PS4_SYSV_ABI SceneSetup(GuestHooks::MidContext* c) {
    if (LegacyOn("SceneSetup")) {
        return 0;
    }
    const u64 rd = c->r13, view = c->r14, sp = c->rsp;
    const u64 scene = R<u64>(view + 0x448), env = R<u64>(scene + 0x2b0);
    Core::Vkb::FgCamera::NoteView(view); // F2b G2: the main view's camera for DLSS frame generation (only with it on)
    W<u64>(sp + 0x3c0, view);
    W<u64>(sp + 0x68, R<u64>(view + 0x290));
    W<u64>(sp + 0x88, scene);
    W<u64>(sp + 0x58, R<u64>(scene + 0x248));
    const u32 env_flag = R<u32>(env + 0x2e8) & 1;
    const u64 env_texture = reinterpret_cast<Call2>(Global(DefaultEnvTexture))(rd, R<u64>(view + 0x290));
    W<u64>(sp + 0xb8, R<u64>(env_texture + 8));
    W<u64>(sp + 0xa0, R<u64>(env_texture));
    const u64 camera_depth=R<u64>(R<u64>(rd+0x3a8)+0x30);
    const float clear_depth=R<float>(Global(ShadowClearDepth));
    if (!LightingOwn::TryCameraClear(LightingOwn::ClearSlot::Depth,camera_depth,clear_depth))
        reinterpret_cast<ClearDepthFn>(Global(ClearDepthStencil))(R<u64>(rd+0x2d8),camera_depth,3,0x80,clear_depth);
    const u32 bits = R<u32>(env + 0x2e4);
    W<u64>(sp + 0xa8, bits);
    // the final AA mode (01c59dba): PostProcessSettings.aaType (+0x230) when its features (+0x2e4) have AA (bit 2), 0 when renderDev + 0x128 is set,
    // 4 (PostDisabled) with flags (+0x2e8) bit 0. The game's data always says SMAA_1X (every .bod, engine.db 01c593d0 note 2026-12-08).
    // The AA row's Off: the engine's own mode 0 (a plain copy, the three SMAA passes not run), read every frame so the menu switches it live.
    const u32 aa_type = (bits & 4) != 0 ? R<u32>(env + 0x230) : 0;
    const u32 forced = R<u32>(rd + 0x128) == 0 && !TlgSettings::NoAaChosen() ? aa_type : 0;
    W<u64>(sp + 0xc0, env);
    W<u32>(sp + 0xb4, env_flag);
    W<u32>(sp + 0x7c, 0);
    W<u64>(sp + 0x70, rd + 0x2910);
    W<u32>(sp + 0x94, env_flag == 0 ? forced : 4);
    const u64 ctx = R<u64>(rd + 0x2d8);
    reinterpret_cast<ViewConstantsFn>(Global(ViewConstants))(rd + 0x2910, ctx, view, 0, 0.0f);
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u32)>(Global(JitterTable))(rd + 0x2910, ctx, view, 1);
    const u32 doubled = bits * 2;
    u32 mask = ((bits & 0xb) | (doubled & 0x20) | (doubled & 0x40)) + ((bits >> 2) & 0x10) + ((bits & 0x80) != 0 ? 4 : 0);
    const u32 features = ((bits >> 1) & 0x380) | mask;
    W<u64>(sp + 0x520, Global(0x01c905e0)); // the shader variant key {callback, features, 1} the lighting / TAA passes hand to the variant cache 0x01c8ffd0
    W<u32>(sp + 0x528, features);
    W<u32>(sp + 0x52c, 1);
    if ((mask & 0x40) != 0) {
        W<u32>(sp + 0x7c, R<u32>(env + 0x2e0) == 1 ? 1 : 0);
    }
    W<u32>(sp + 0x4c, features);
    if (R<u32>(R<u64>(sp + 0xc8) + 0x31ea8) != 0) {
        W<u64>(R<u64>(env_texture + 0x48) + 0x108, 0);
    }
    u64 buffers[10] = {R<u64>(rd + 0x2bc0), R<u64>(rd + 0x2d00), R<u64>(rd + 0x2db0), 0, R<u64>(rd + 0x2e10), R<u64>(rd + 0x3170),
                       R<u64>(rd + 0x3240), R<u64>(rd + 0x34b0), R<u64>(rd + 0x3500), R<u64>(rd + 0x3640)};
    std::memcpy(reinterpret_cast<void*>(sp + 0x7c0), buffers, sizeof(buffers));
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, u64)>(R<u64>(R<u64>(R<u64>(rd + 0x2d8)) + 0x28))(R<u64>(rd + 0x2d8), 0, 10, sp + 0x7c0);
    std::memset(reinterpret_cast<void*>(sp + 0x7c0), 0, 0x40);
    W<u64>(sp + 0xd0, env_texture);
    std::memcpy(reinterpret_cast<void*>(sp + 0x828), reinterpret_cast<const void*>(R<u64>(scene + 0x2c8) + 0x40), 0x10);
    std::memcpy(reinterpret_cast<void*>(sp + 0x500), reinterpret_cast<const void*>(view + 0x370), 0x10);
    std::memcpy(reinterpret_cast<void*>(sp + 0x840), reinterpret_cast<const void*>(view + 0x380), 0x10);
    std::memcpy(reinterpret_cast<void*>(sp + 0x570), reinterpret_cast<const void*>(view + 0x390), 0x10);
    std::memcpy(reinterpret_cast<void*>(sp + 0x560), reinterpret_cast<const void*>(view + 0x3a0), 0x10);
    W<u64>(sp + 0x168, R<u32>(view + 0x2e8));
    W<u64>(sp + 0x188, R<u32>(view + 0x2d0));
    W<u64>(sp + 0x158, R<u32>(view + 0x300));
    const u32 probes = R<u32>(view + 0x2b8);
    W<u32>(rd + 0x18, probes);
    W<u32>(rd + 0x1c, R<u32>(view + 0x2d0));
    W<u32>(sp + 0x164, probes);
    W<u32>(rd + 0x24, R<u32>(view + 0x3d0));
    W<u32>(rd + 0x4140, 0);
    const u64 fallback = R<u64>(R<u64>(R<u64>(Global(EngineCore)) + 0x38) + 0x30);
    for (u32 i = 0; i < 4; ++i) {
        const u64 old = std::atomic_ref<u64>(*reinterpret_cast<u64*>(rd + 0x4120 + 8ull * i)).exchange(fallback);
        if (old == fallback) {
            continue;
        }
        if (fallback != 0 && R<u32>(fallback + 8) != 0xdeadc0deu) {
            std::atomic_ref<u32>(*reinterpret_cast<u32*>(fallback + 8)).fetch_add(1);
        }
        ReleaseRef32(old);
    }
    c->r11 = view;
    c->r13 = rd;
    s2_frames.fetch_add(1, std::memory_order_relaxed);
    return Global(SceneSetupEnd);
}

namespace {
bool S3VerifyOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_RS_VERIFY"); return e != nullptr && std::string{e}.find("s3") != std::string::npos; }();
    return on;
}
struct Vec4 {
    float x, y, z, w;
};
Vec4 Row(u64 address) {
    return {R<float>(address), R<float>(address + 4), R<float>(address + 8), R<float>(address + 12)};
}
/// The 4x4 inverse of the rows r[0..3] (cofactors, row-major result); false when |det| <= eps.
bool Inverse(const Vec4 r[4], float eps, float out[16]) {
    // in double: the engine's float inverse loses up to ~1e-4 (relative) in the translation row to cancellation; ours is at least as close to the true inverse
    const double m[16] = {r[0].x, r[0].y, r[0].z, r[0].w, r[1].x, r[1].y, r[1].z, r[1].w, r[2].x, r[2].y, r[2].z, r[2].w, r[3].x, r[3].y, r[3].z, r[3].w};
    double inv[16];
    inv[0] = m[5] * m[10] * m[15] - m[5] * m[11] * m[14] - m[9] * m[6] * m[15] + m[9] * m[7] * m[14] + m[13] * m[6] * m[11] - m[13] * m[7] * m[10];
    inv[4] = -m[4] * m[10] * m[15] + m[4] * m[11] * m[14] + m[8] * m[6] * m[15] - m[8] * m[7] * m[14] - m[12] * m[6] * m[11] + m[12] * m[7] * m[10];
    inv[8] = m[4] * m[9] * m[15] - m[4] * m[11] * m[13] - m[8] * m[5] * m[15] + m[8] * m[7] * m[13] + m[12] * m[5] * m[11] - m[12] * m[7] * m[9];
    inv[12] = -m[4] * m[9] * m[14] + m[4] * m[10] * m[13] + m[8] * m[5] * m[14] - m[8] * m[6] * m[13] - m[12] * m[5] * m[10] + m[12] * m[6] * m[9];
    inv[1] = -m[1] * m[10] * m[15] + m[1] * m[11] * m[14] + m[9] * m[2] * m[15] - m[9] * m[3] * m[14] - m[13] * m[2] * m[11] + m[13] * m[3] * m[10];
    inv[5] = m[0] * m[10] * m[15] - m[0] * m[11] * m[14] - m[8] * m[2] * m[15] + m[8] * m[3] * m[14] + m[12] * m[2] * m[11] - m[12] * m[3] * m[10];
    inv[9] = -m[0] * m[9] * m[15] + m[0] * m[11] * m[13] + m[8] * m[1] * m[15] - m[8] * m[3] * m[13] - m[12] * m[1] * m[11] + m[12] * m[3] * m[9];
    inv[13] = m[0] * m[9] * m[14] - m[0] * m[10] * m[13] - m[8] * m[1] * m[14] + m[8] * m[2] * m[13] + m[12] * m[1] * m[10] - m[12] * m[2] * m[9];
    inv[2] = m[1] * m[6] * m[15] - m[1] * m[7] * m[14] - m[5] * m[2] * m[15] + m[5] * m[3] * m[14] + m[13] * m[2] * m[7] - m[13] * m[3] * m[6];
    inv[6] = -m[0] * m[6] * m[15] + m[0] * m[7] * m[14] + m[4] * m[2] * m[15] - m[4] * m[3] * m[14] - m[12] * m[2] * m[7] + m[12] * m[3] * m[6];
    inv[10] = m[0] * m[5] * m[15] - m[0] * m[7] * m[13] - m[4] * m[1] * m[15] + m[4] * m[3] * m[13] + m[12] * m[1] * m[7] - m[12] * m[3] * m[5];
    inv[14] = -m[0] * m[5] * m[14] + m[0] * m[6] * m[13] + m[4] * m[1] * m[14] - m[4] * m[2] * m[13] - m[12] * m[1] * m[6] + m[12] * m[2] * m[5];
    inv[3] = -m[1] * m[6] * m[11] + m[1] * m[7] * m[10] + m[5] * m[2] * m[11] - m[5] * m[3] * m[10] - m[9] * m[2] * m[7] + m[9] * m[3] * m[6];
    inv[7] = m[0] * m[6] * m[11] - m[0] * m[7] * m[10] - m[4] * m[2] * m[11] + m[4] * m[3] * m[10] + m[8] * m[2] * m[7] - m[8] * m[3] * m[6];
    inv[11] = -m[0] * m[5] * m[11] + m[0] * m[7] * m[9] + m[4] * m[1] * m[11] - m[4] * m[3] * m[9] - m[8] * m[1] * m[7] + m[8] * m[3] * m[5];
    inv[15] = m[0] * m[5] * m[10] - m[0] * m[6] * m[9] - m[4] * m[1] * m[10] + m[4] * m[2] * m[9] + m[8] * m[1] * m[6] - m[8] * m[2] * m[5];
    const double det = m[0] * inv[0] + m[1] * inv[4] + m[2] * inv[8] + m[3] * inv[12];
    if (!(std::fabs(static_cast<float>(det)) > eps)) {
        return false;
    }
    for (int i = 0; i < 16; ++i) {
        out[i] = static_cast<float>(inv[i] / det);
    }
    return true;
}

/// One light's record (0x170 bytes) into `record`; projector / slot bookkeeping is done by the caller (`slot`, `has_slot`, `projector`).
void BuildLightRecord(u64 rd, u64 view, u64 light, u64 record, u64 corners_out) {
    const float one = R<float>(Global(0x024f151c));
    const Vec4 r[4] = {Row(light + 0x110), Row(light + 0x120), Row(light + 0x130), Row(light + 0x140)};
    const auto combo = [&](int k) -> Vec4 {
        switch (k) {
        case 0:
            return {r[0].x - r[1].x, r[0].y - r[1].y, r[0].z - r[1].z, r[0].w - r[1].w};
        case 1:
            return {r[0].x + r[1].x, r[0].y + r[1].y, r[0].z + r[1].z, r[0].w + r[1].w};
        case 2:
            return {r[1].x - r[0].x, r[1].y - r[0].y, r[1].z - r[0].z, r[1].w - r[0].w};
        default:
            return {-r[0].x - r[1].x, -r[0].y - r[1].y, -r[0].z - r[1].z, -r[0].w - r[1].w};
        }
    };
    Vec4 corner[8];
    for (int k = 0; k < 4; ++k) {
        const Vec4 a = combo(k);
        const float near_scale = one / (r[3].w + a.w);
        corner[k] = {(r[3].x + a.x) * near_scale, (r[3].y + a.y) * near_scale, (r[3].z + a.z) * near_scale, 1.0f};
        const float far_scale = one / ((r[2].w + a.w) + r[3].w);
        corner[4 + k] = {((r[2].x + a.x) + r[3].x) * far_scale, ((r[2].y + a.y) + r[3].y) * far_scale, ((r[2].z + a.z) + r[3].z) * far_scale, 1.0f};
    }
    std::memcpy(reinterpret_cast<void*>(corners_out), corner, sizeof(corner));
    float V[16];
    std::memcpy(V, reinterpret_cast<const void*>(view), sizeof(V));
    const float px = R<float>(light + 0xc0), py = R<float>(light + 0xc4), pz = R<float>(light + 0xc8);
    const float pvx = ((px * V[0] + V[12]) + py * V[4]) + pz * V[8];
    const float pvy = ((px * V[1] + V[13]) + py * V[5]) + pz * V[9];
    const float pvz = ((px * V[2] + V[14]) + py * V[6]) + pz * V[10];
    const float a64 = R<float>(light + 0x64), a6c = R<float>(light + 0x6c);
    const float range = a64 < a6c ? a64 : a6c;
    const auto to_view = [&](float x, float y, float z, float out[3]) {
        out[0] = ((y * V[4] + x * V[0]) + z * V[8]) + V[12];
        out[1] = ((y * V[5] + x * V[1]) + z * V[9]) + V[13];
        out[2] = ((y * V[6] + x * V[2]) + z * V[10]) + V[14];
    };
    if (R<float>(Global(0x024f1524)) <= R<float>(light + 0x10) || std::isnan(R<float>(light + 0x10))) {
        const float row[4] = {pvx, pvy, pvz, range};
        std::memcpy(reinterpret_cast<void*>(record + 0x40), row, 16);
        std::memcpy(reinterpret_cast<void*>(record + 0x50), row, 16);
        std::memset(reinterpret_cast<void*>(record + 0x60), 0, 0x60);
    } else {
        float sx = corner[0].x, sy = corner[0].y, sz = corner[0].z;
        for (int k = 1; k < 8; ++k) {
            sx = sx + corner[k].x;
            sy = sy + corner[k].y;
            sz = sz + corner[k].z;
        }
        const float eighth = R<float>(Global(0x024f1520));
        const float cx = sx * eighth, cy = sy * eighth, cz = sz * eighth;
        float radius = 0.0f;
        for (int k = 0; k < 8; ++k) {
            const float dx = corner[k].x - cx, dy = corner[k].y - cy, dz = corner[k].z - cz;
            const float d = std::sqrt((dy * dy + dx * dx) + dz * dz);
            radius = k == 0 ? d : (radius > d ? radius : d);
        }
        float c[3];
        to_view(cx, cy, cz, c);
        const float sphere[4] = {c[0], c[1], c[2], radius};
        std::memcpy(reinterpret_cast<void*>(record + 0x40), sphere, 16);
        const float row[4] = {pvx, pvy, pvz, range};
        std::memcpy(reinterpret_cast<void*>(record + 0x50), row, 16);
        for (int k = 0; k < 4; ++k) {
            float f[4];
            to_view(corner[4 + k].x, corner[4 + k].y, corner[4 + k].z, f);
            f[3] = 1.0f;
            std::memcpy(reinterpret_cast<void*>(record + 0x60 + 0x10 * k), f, 16);
        }
        std::memset(reinterpret_cast<void*>(record + 0xa0), 0, 0x20);
    }
    std::memset(reinterpret_cast<void*>(record + 0x150), 0, 0x20);
    float inv[16];
    if (Inverse(r, R<float>(Global(0x024f1528)), inv)) {
        std::memcpy(reinterpret_cast<void*>(record), inv, 0x40);
    } else {
        std::memcpy(reinterpret_cast<void*>(record), reinterpret_cast<const void*>(Global(0x024fd980)), 0x20);
        std::memcpy(reinterpret_cast<void*>(record + 0x20), reinterpret_cast<const void*>(Global(0x024fd960)), 0x20);
    }
    W<u64>(record + 0xc0, R<u64>(light + 0xc0));
    W<u32>(record + 0xc8, R<u32>(light + 0xc8));
    W<u32>(record + 0xcc, R<u32>(light + 0x64));
    std::memcpy(reinterpret_cast<void*>(record + 0xd0), reinterpret_cast<const void*>(light + 0x40), 16);
    std::memcpy(reinterpret_cast<void*>(record + 0xe0), reinterpret_cast<const void*>(light + 0x50), 16);
    std::memcpy(reinterpret_cast<void*>(record + 0xf0), reinterpret_cast<const void*>(light + 0x30), 16);
    W<u32>(record + 0xfc, R<u32>(light + 0x60));
    W<u32>(record + 0x100, R<u32>(light + 0x1c));
    W<u32>(record + 0x104, R<u32>(light + 0x18));
    W<u32>(record + 0x108, R<u32>(light + 0x14));
    W<u32>(record + 0x10c, 0);
    std::memcpy(reinterpret_cast<void*>(record + 0x130), reinterpret_cast<const void*>(light + 0x70), 16);
    std::memcpy(reinterpret_cast<void*>(record + 0x140), reinterpret_cast<const void*>(light + 0x80), 16);
}

/// The spot shadow slot of a shadowed light (flag 2): the atlas slot whose view's light (+ 0x2c8 -> + 0x1d8) is this light's; -1 when none.
s32 SpotSlot(u64 rd, u64 light) {
    if ((R<u32>(light) & 2) == 0) {
        return -1;
    }
    const u32 count = R<u32>(rd + 0x4400);
    for (u32 s = 0; s < count; ++s) {
        const u64 slot_view = R<u64>(rd + 0x41f0 + 0x10ull * R<u32>(rd + 0x43f0 + 4ull * s));
        if (R<u64>(R<u64>(slot_view + 0x2c8) + 0x1d8) == R<u64>(light + 0x1d8)) {
            return s <= 0x1f ? static_cast<s32>(s) : -1;
        }
    }
    return -1;
}

/// The per-light loop: `buffer` / `second` the mapped records; `live` does the projector slot swaps (false in the verify run: the engine does them).
void LightLoop(u64 rd, u64 view, u64 sp, u64 buffer, u64 second, bool live, u32& projectors, u32& second_count, u32& projector_frame_count) {
    const u32 count = R<u32>(view + 0x2d0);
    const u64 lights = R<u64>(view + 0x2c8);
    const u64 fallback = R<u64>(R<u64>(R<u64>(Global(EngineCore)) + 0x38) + 0x30);
    for (u32 i = 0; i < count; ++i) {
        const u64 light = lights + 0x1f0ull * i;
        const u64 record = buffer + 0x170ull * i;
        BuildLightRecord(rd, view, light, record, sp + 0x860);
        const u32 flags = R<u32>(light);
        const s32 slot = SpotSlot(rd, light);
        float weights[4] = {0, 0, 0, 0};
        if (slot >= 0 && slot < 4) {
            weights[slot] = 1.0f;
        }
        u32 projector = 0;
        const u64 texture = R<u64>(light + 0x1d0);
        if (projectors <= 3 && texture != 0 && (flags & 0x20) != 0 && (flags & 2) == 0 && texture != fallback && projector_frame_count <= 3) {
            ++projector_frame_count;
            if (live) {
                W<u32>(rd + 0x4140, projector_frame_count);
                const u64 old = std::atomic_ref<u64>(*reinterpret_cast<u64*>(rd + 0x4120 + 8ull * projectors)).exchange(texture);
                if (old != texture) {
                    if (R<u32>(texture + 8) != 0xdeadc0deu) {
                        std::atomic_ref<u32>(*reinterpret_cast<u32*>(texture + 8)).fetch_add(1);
                    }
                    ReleaseRef32(old);
                }
                s3_projectors.fetch_add(1, std::memory_order_relaxed);
            }
            ++projectors;
            projector = projectors;
        }
        std::memcpy(reinterpret_cast<void*>(record + 0x110), weights, 16);
        W<u32>(record + 0x120, slot >= 0 ? 1 : 0);
        W<u32>(record + 0x124, 0);
        W<u32>(record + 0x128, slot >= 0 ? static_cast<u32>(slot) : 0);
        W<u32>(record + 0x12c, projector);
        if (texture != 0 && (projector | (slot >= 0 ? 1u : 0u)) != 0 && R<float>(light + 0x8c) > R<float>(Global(0x024f1558))) {
            std::memcpy(reinterpret_cast<void*>(second + 0x170ull * second_count), reinterpret_cast<const void*>(record), 0x170);
            ++second_count;
        }
    }
}

struct S3Verify {
    std::vector<u8> ours, ours_second;
    u32 count{0}, second{0};
    bool armed{false};
};
thread_local S3Verify t_s3;
} // namespace

u64 PS4_SYSV_ABI LightRecords(GuestHooks::MidContext* c) {
    if (LegacyOn("LightRecords")) {
        return 0;
    }
    const u64 rd = c->r13, view = c->r11, sp = c->rsp;
    const u32 count = R<u32>(view + 0x2d0);
    if (S3VerifyOn()) {
        // our records into a host buffer; the engine's code runs and LightRecordsVerifyEnd compares
        t_s3.ours.assign(0x170ull * count + 0x170, 0);
        t_s3.ours_second.assign(0x170ull * count + 0x170, 0);
        u32 projectors = 0, second = 0, frame_count = R<u32>(rd + 0x4140);
        LightLoop(rd, view, sp, reinterpret_cast<u64>(t_s3.ours.data()), reinterpret_cast<u64>(t_s3.ours_second.data()), false, projectors, second, frame_count);
        t_s3.count = count;
        t_s3.second = second;
        t_s3.armed = true;
        return 0;
    }
    W<u32>(rd + 0x4410, 0);
    W<u32>(sp + 0x290, 0);
    if (count != 0) {
        const u64 ctx = R<u64>(rd + 0x2d8);
        const s32 a = reinterpret_cast<MapFn>(Global(0x0247f990))(ctx, R<u64>(rd + 0x4418), 0, 4, 0, count * 0x170, sp + 0x550);
        // A second Map normally publishes the first. Here LightLoop has
        // not written a single record yet. Keep that map local until it has.
        const u64 held = a>=0 ? NativeDraw::DetachLightMap(R<u64>(rd + 0x4418), R<u64>(sp + 0x550), 94208) : 0;
        const s32 b = reinterpret_cast<MapFn>(Global(0x0247f990))(R<u64>(rd + 0x2d8), R<u64>(rd + 0x4420), 0, 4, 0, 0, sp + 0x540);
        W<u64>(sp + 0x3c8, rd);
        if ((a | b) >= 0) {
            u32 projectors = 0, second = 0, frame_count = R<u32>(rd + 0x4140);
            LightLoop(rd, view, sp, R<u64>(sp + 0x550), R<u64>(sp + 0x540), true, projectors, second, frame_count);
            W<u32>(rd + 0x4410, second);
            W<u32>(sp + 0x290, projectors);
            s3_lights.fetch_add(count, std::memory_order_relaxed);
            s3_second.fetch_add(second, std::memory_order_relaxed);
        }
        NativeDraw::FinishLightMap(held,94208);
    }
    c->r11 = view;
    c->r13 = rd;
    s3_frames.fetch_add(1, std::memory_order_relaxed);
    return Global(LightRecordsEnd);
}

u64 PS4_SYSV_ABI LightRecordsVerifyEnd(GuestHooks::MidContext* c) {
    if (!S3VerifyOn() || !t_s3.armed) {
        return 0;
    }
    t_s3.armed = false;
    const u64 sp = c->rsp, rd = c->r13;
    if (t_s3.count == 0) {
        return 0;
    }
    const u8* engine = reinterpret_cast<const u8*>(R<u64>(sp + 0x550));
    if (engine == nullptr) {
        return 0;
    }
    s3_verify_frames.fetch_add(1, std::memory_order_relaxed);
    for (u32 i = 0; i < t_s3.count; ++i) {
        const u8* e = engine + 0x170ull * i;
        const u8* o = t_s3.ours.data() + 0x170ull * i;
        s3_verify_records.fetch_add(1, std::memory_order_relaxed);
        if (std::memcmp(e, o, 0x170) == 0) {
            s3_verify_exact.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        bool close = true;
        for (u32 w = 0; w < 0x170; w += 4) {
            u32 ew, ow;
            std::memcpy(&ew, e + w, 4);
            std::memcpy(&ow, o + w, 4);
            if (ew == ow) {
                continue;
            }
            float ef, of;
            std::memcpy(&ef, &ew, 4);
            std::memcpy(&of, &ow, 4);
            const float tol = (w < 0x40 ? 1e-3f : 1e-4f) * std::max(1.0f, std::fabs(ef)); // the inverse projection: the engine's own float error (see Inverse)
            if (!(std::fabs(ef - of) <= tol)) {
                close = false;
                u32 expected = 0xffffffffu;
                if (s3_first_differ_offset.compare_exchange_strong(expected, w)) {
                    std::string text;
                    for (u32 k = 0; k < 0x170; k += 4) {
                        float a, b;
                        std::memcpy(&a, e + k, 4);
                        std::memcpy(&b, o + k, 4);
                        text += fmt::format(" {:x}:{}/{}", k, a, b);
                    }
                    LOG_WARNING(Render, "S3 verify: record {} differs at {:#x} (engine/ours):{}", i, w, text);
                }
                break;
            }
        }
        (close ? s3_verify_close : s3_verify_differ).fetch_add(1, std::memory_order_relaxed);
    }
    if (R<u32>(rd + 0x4410) != t_s3.second) {
        s3_verify_differ.fetch_add(1000000, std::memory_order_relaxed); // the second buffer count differs
    }
    return 0;
}

namespace {
bool S4VerifyOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_RS_VERIFY"); return e != nullptr && std::string{e}.find("s4") != std::string::npos; }();
    return on;
}

/// Where S4 writes. Live: the mapped engine buffers and the render device. Verify: host copies, compared with the engine's output at the stage end.
struct S4Out {
    bool live{true};
    u64 probes{0}, items[2]{0, 0}, decals{0}, second{0};
    bool probes_ok{false}, items_ok[2]{false, false}, decals_ok{false}, second_ok{false};
    u32 item_count[2]{0, 0}, decal_first{0}, decal_end{0}, second_count{0}, projectors{0}, frame_projectors{0};
    std::vector<u32> item_index; // verify: the + 0x2d4 values
    std::vector<u64> item_order; // verify: the sorted list
    u8 block[0xc0]{};
    u8 stack7c0[0x40]{};
};

struct S4Verify {
    bool armed{false};
    S4Out ours;
    std::vector<u8> probes, items[2], decals, second;
    u64 engine_probes{0}, engine_items[2]{0, 0};
};
thread_local S4Verify t_s4;

void BuildSceneRecords(u64 rd, u64 view, u64 sp, S4Out& o) {
    const auto map = [&](u64 buffer, u32 mode, u32 size) {
        return reinterpret_cast<MapFn>(Global(0x0247f990))(R<u64>(rd + 0x2d8), R<u64>(rd + buffer), 0, mode, 0, size, sp + 0x860);
    };
    // probes
    const u32 probes = R<u32>(sp + 0x164);
    if (probes != 0) {
        o.probes_ok = !o.live || map(0x4428, 4, probes << 7) >= 0;
        if (o.live && o.probes_ok) {
            o.probes = R<u64>(sp + 0x860);
        }
        if (o.probes_ok) {
            u64 out = o.probes;
            for (u32 i = 0; i < probes; ++i, out += 0x80) {
                const u64 src = R<u64>(view + 0x2b0) + 0x60ull * i;
                std::memcpy(reinterpret_cast<void*>(out + 0x00), reinterpret_cast<const void*>(src + 0x10), 0x10);
                std::memcpy(reinterpret_cast<void*>(out + 0x10), reinterpret_cast<const void*>(src + 0x00), 0x10);
                std::memcpy(reinterpret_cast<void*>(out + 0x20), reinterpret_cast<const void*>(src + 0x20), 0x40);
                std::memset(reinterpret_cast<void*>(out + 0x60), 0, 0x20);
            }
            if (o.live) NativeDraw::FinishLightMap(NativeDraw::DetachLightMap(R<u64>(rd+0x4428),o.probes,16384),16384);
            s4_probes.fetch_add(o.live ? probes : 0, std::memory_order_relaxed);
        }
    }
    // items (verify: a sorted copy of the list, the engine sorts the real one)
    const u32 items = R<u32>(view + 0x3d0);
    std::vector<u64> sorted;
    u64 list = R<u64>(view + 0x3c8);
    if (items != 0) {
        if (!o.live) {
            sorted.assign(reinterpret_cast<const u64*>(list), reinterpret_cast<const u64*>(list) + items);
            list = reinterpret_cast<u64>(sorted.data());
            o.item_index.assign(items, 0xffffffffu);
        }
        if (items >= 2) {
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Global(SortFn))(list, items, 8, Global(ItemCompare));
        }
        for (u32 pass = 0; pass < 2; ++pass) {
            o.items_ok[pass] = !o.live || map(0x4430 + 8 * pass, 4, 0) >= 0;
            if (!o.items_ok[pass]) {
                continue;
            }
            if (o.live) {
                o.items[pass] = R<u64>(sp + 0x860);
            }
            const u64 out = o.items[pass];
            u32 n = 0;
            for (u32 i = 0; i < items; ++i) {
                const u64 item = R<u64>(list + 8ull * i);
                const u64 object = R<u64>(item + 0x280);
                const u64 kind_holder = R<u64>(object + 0x68);
                const u32 kind = R<u32>(kind_holder != 0 ? kind_holder + 0x10 : object + 0x84);
                if ((kind == 0x200 ? 1u : 0u) != pass || R<s32>(item + 0x2d0) == -1) {
                    continue;
                }
                const u64 r = out + (static_cast<u64>(n) << 8);
                std::memcpy(reinterpret_cast<void*>(r), reinterpret_cast<const void*>(item + 0xb0), 0x40);
                W<u64>(r + 0x40, R<u64>(item + 0x120));
                W<u32>(r + 0x48, R<u32>(item + 0x128));
                W<u32>(r + 0x4c, R<u32>(item + 0x250));
                std::memcpy(reinterpret_cast<void*>(r + 0x80), reinterpret_cast<const void*>(item + 0x270), 0x10);
                const float size = R<float>(item + 0x250), floor = R<float>(Global(Epsilon));
                W<u64>(r + 0x50, R<u64>(item + 0x240));
                W<u32>(r + 0x58, R<u32>(item + 0x248));
                W<float>(r + 0x5c, size > floor ? size : floor);
                W<u64>(r + 0x60, R<u64>(item + 0x2b0));
                W<u32>(r + 0x68, R<u32>(item + 0x2b8));
                W<u32>(r + 0x6c, R<u32>(item + 0x250));
                std::memcpy(reinterpret_cast<void*>(r + 0x70), reinterpret_cast<const void*>(item + 0x2c0), 0x10);
                W<u32>(r + 0x90, R<u32>(item + 0x2d0));
                W<s32>(r + 0x94, static_cast<s32>(R<float>(item + 0x294)) + 0x10000);
                W<u32>(r + 0x98, (R<u32>(item + 0x2a0) >> 2) & 1);
                W<u32>(r + 0x9c, 0);
                if (o.live) {
                    W<u32>(item + 0x2d4, n);
                } else {
                    o.item_index[i] = n;
                }
                ++n;
            }
            if (o.live) NativeDraw::FinishLightMap(NativeDraw::DetachLightMap(R<u64>(rd+0x4430+8*pass),o.items[pass],16384),16384);
            o.item_count[pass] = n;
            s4_items.fetch_add(o.live ? n : 0, std::memory_order_relaxed);
        }
    }
    // the environment texture's size, sky rows, the sun shadow slot (rsp + 0x7c0 .. 0x7ff, read by the block below and later stages)
    u32 env_lo = 0, env_hi = 0;
    if (const u64 size = R<u64>(R<u64>(sp + 0xd0) + 0x38); size != 0) {
        const u64 v = R<u64>(size);
        env_lo = static_cast<u32>(v);
        env_hi = static_cast<u32>(v >> 32);
    }
    u8* const s7c0 = o.live ? reinterpret_cast<u8*>(sp + 0x7c0) : o.stack7c0;
    if (!o.live) {
        std::memcpy(s7c0, reinterpret_cast<const void*>(sp + 0x7c0), 0x40);
    }
    const u32 decals = R<u32>(sp + 0x168);
    if (R<u32>(view + 0x310) != 0) {
        std::memcpy(s7c0, reinterpret_cast<const void*>(view + 0x320), 0x10);
    }
    u64 sun_slot = 0;
    if (R<u32>(view + 0x334) != 0) {
        std::memcpy(s7c0 + 0x20, reinterpret_cast<const void*>(view + 0x340), 0x10);
        std::memcpy(s7c0 + 0x10, reinterpret_cast<const void*>(view + 0x350), 0x10);
        u8 weights[0x80]{};
        if (R<u32>(view + 0x338) != 0) {
            const s64 slot = R<s32>(rd + 0x4400);
            if (static_cast<u64>(slot) <= 0x1f) {
                sun_slot = 1;
                W<u32>(reinterpret_cast<u64>(weights) + 4 * slot, 0x3f800000);
            }
        }
        if (o.live) {
            std::memcpy(reinterpret_cast<void*>(sp + 0x860), weights, 0x10);
            if (sun_slot != 0 && R<s32>(rd + 0x4400) >= 4) {
                W<u32>(sp + 0x860 + 4ull * R<s32>(rd + 0x4400), 0x3f800000); // the engine's own store past the 4 weights
            }
        }
        std::memcpy(s7c0 + 0x30, weights, 0x10);
    }
    // decals
    const u32 decals2 = R<u32>(sp + 0x158);
    u32 second_count = 0;
    o.decal_first = R<u32>(rd + 0x3ff0);
    o.decal_end = o.decal_first;
    o.projectors = R<u32>(sp + 0x290);
    o.frame_projectors = R<u32>(rd + 0x4140);
    if (decals + decals2 != 0) {
        const u32 first = o.decal_first;
        o.decals_ok = !o.live || map(0x3ff8, first != 0 ? 5 : 4, 0) >= 0;
        u64 out = 0;
        if (o.decals_ok) {
            if (o.live) {
                o.decals = R<u64>(sp + 0x860) + 16ull * first;
            }
            out = o.decals;
        }
        if (o.decals_ok && out != 0) {
            o.second_ok = !o.live || map(0x4440, 4, 0) >= 0;
            if (o.second_ok) {
                if (o.live) {
                    o.second = R<u64>(sp + 0x860);
                    W<u32>(rd + 0x4408, first);
                }
                const u64 fallback = R<u64>(R<u64>(R<u64>(Global(EngineCore)) + 0x38) + 0x30);
                for (u32 i = 0; i < decals; ++i, out += 0x240) {
                    const u64 light = R<u64>(view + 0x2e0) + 0x1f0ull * i;
                    reinterpret_cast<Call2>(Global(DecalRecord))(out, light);
                    if ((R<u8>(light) & 0x20) == 0) {
                        continue;
                    }
                    const u64 rec = o.second + 0x170ull * second_count;
                    std::memcpy(reinterpret_cast<void*>(rec), reinterpret_cast<const void*>(light + 0x150), 0x40);
                    W<u64>(rec + 0xc0, R<u64>(light + 0xc0));
                    W<u64>(rec + 0xc8, R<u64>(light + 0xc8));
                    W<u32>(rec + 0xcc, R<u32>(light + 0x64));
                    std::memcpy(reinterpret_cast<void*>(rec + 0xd0), reinterpret_cast<const void*>(light + 0x40), 0x10);
                    std::memcpy(reinterpret_cast<void*>(rec + 0xe0), reinterpret_cast<const void*>(light + 0x50), 0x10);
                    std::memcpy(reinterpret_cast<void*>(rec + 0xf0), reinterpret_cast<const void*>(light + 0x20), 0x10);
                    W<u32>(rec + 0xfc, R<u32>(light + 0x60));
                    const u32 flags = R<u32>(light);
                    const s32 slot = SpotSlot(rd, light);
                    float weights[4] = {0, 0, 0, 0};
                    if (slot >= 0 && slot < 4) {
                        weights[slot] = 1.0f;
                    }
                    const u64 texture = R<u64>(light + 0x1d0);
                    if (o.projectors > 3 || texture == 0 || (flags & 0x20) == 0 || (flags & 2) != 0 || texture == fallback || o.frame_projectors > 3) {
                        continue;
                    }
                    ++o.frame_projectors;
                    if (o.live) {
                        W<u32>(rd + 0x4140, o.frame_projectors);
                        const u64 old = std::atomic_ref<u64>(*reinterpret_cast<u64*>(rd + 0x4120 + 8ull * o.projectors)).exchange(texture);
                        if (old != texture) {
                            if (R<u32>(texture + 8) != 0xdeadc0deu) {
                                std::atomic_ref<u32>(*reinterpret_cast<u32*>(texture + 8)).fetch_add(1);
                            }
                            ReleaseRef32(old);
                        }
                        s3_projectors.fetch_add(1, std::memory_order_relaxed);
                    }
                    ++o.projectors;
                    if (R<u64>(light + 0x1d0) == 0 || !(R<float>(light + 0x8c) > R<float>(Global(0x024f1558)))) {
                        continue;
                    }
                    std::memcpy(reinterpret_cast<void*>(rec + 0x110), weights, 0x10);
                    W<u32>(rec + 0x120, slot >= 0 ? 1 : 0);
                    W<u32>(rec + 0x124, 0);
                    W<u32>(rec + 0x128, slot >= 0 ? static_cast<u32>(slot) : 0);
                    W<u32>(rec + 0x12c, o.projectors);
                    std::memcpy(reinterpret_cast<void*>(rec + 0x130), reinterpret_cast<const void*>(light + 0x70), 0x10);
                    std::memcpy(reinterpret_cast<void*>(rec + 0x140), reinterpret_cast<const void*>(light + 0x80), 0x10);
                    W<u32>(rec + 0x100, R<u32>(light + 0x1c));
                    W<u32>(rec + 0x104, R<u32>(light + 0x18));
                    W<u64>(rec + 0x108, 0);
                    ++second_count;
                    s4_decal_lights.fetch_add(o.live ? 1 : 0, std::memory_order_relaxed);
                }
                u32 end = first + 36 * decals;
                if (o.live) {
                    W<u32>(sp + 0x290, o.projectors);
                    W<u32>(rd + 0x440c, end);
                }
                for (u32 j = 0; j < decals2; ++j, out += 0x240) {
                    reinterpret_cast<Call2>(Global(DecalRecord))(out, R<u64>(view + 0x2f8) + 0x1f0ull * j);
                }
                end += 36 * decals2;
                o.decal_end = end;
                if (o.live) {
                    W<u32>(rd + 0x3ff0, end);
                }
                s4_decals.fetch_add(o.live ? decals + decals2 : 0, std::memory_order_relaxed);
            }
        }
    }
    o.second_count = second_count;
    if (!o.live) {
        o.item_order = std::move(sorted);
    }
    if (o.live) {
        W<u32>(rd + 0x4414, second_count);
    }
    // the scene constant block (render device + 0x3180, 0xc0 bytes)
    const u64 seconds = static_cast<u64>(R<u32>(rd + 0x4410)) | static_cast<u64>(second_count) << 32;
    const u64 block = o.live ? rd + 0x3180 : reinterpret_cast<u64>(o.block);
    std::memcpy(reinterpret_cast<void*>(block), s7c0, 0x40);
    W<u64>(block + 0x40, sun_slot);
    W<u64>(block + 0x48, 0);
    W<u32>(block + 0x50, R<u32>(sp + 0x188));
    W<u32>(block + 0x54, R<u32>(sp + 0x164));
    W<u32>(block + 0x58, env_lo);
    W<u32>(block + 0x5c, env_hi);
    W<u64>(block + 0x60, seconds);
    std::memcpy(reinterpret_cast<void*>(block + 0x68), reinterpret_cast<const void*>(sp + 0x820), 0x18);
    std::memcpy(reinterpret_cast<void*>(block + 0x80), reinterpret_cast<const void*>(sp + 0x500), 0x10);
    std::memcpy(reinterpret_cast<void*>(block + 0x90), reinterpret_cast<const void*>(sp + 0x840), 0x10);
    std::memcpy(reinterpret_cast<void*>(block + 0xa0), reinterpret_cast<const void*>(sp + 0x570), 0x10);
    std::memcpy(reinterpret_cast<void*>(block + 0xb0), reinterpret_cast<const void*>(sp + 0x560), 0x10);
    if (!o.live) {
        return;
    }
    W<u32>(rd + 0x20, R<u32>(rd + 0x4410));
    const u64 ctx = R<u64>(rd + 0x2d8);
    ::Core::NativeDraw::UpdateSubresource(ctx, R<u64>(rd + 0x3240), rd + 0x3180); // (C8 JS leaves: UpdateSubresource; the switch off: the virtual as before)
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(FrameHook))(R<u64>(Global(FrameHookObject)));
    W<u64>(sp + 0x60, rd + 0x87e0);
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64)>(Global(CasterList))(rd + 0x87e0, R<u64>(rd + 0x2d8), view);
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64)>(Global(CasterList))(rd + 0x8808, R<u64>(rd + 0x2d8), view);
}

std::atomic<u64> s4v_frames{0}, s4v_checked{0}, s4v_differ{0};
std::atomic<u32> s4v_first_part{0};
std::atomic<u64> s4v_part_differ[12]{};
std::atomic<u64> s4v_index_reset{0};

void S4Compare(u32 part, const void* engine, const void* ours, u64 bytes, u64 stride = 0, u64 used = 0) {
    if (engine == nullptr || bytes == 0) {
        return;
    }
    bool same = true;
    if (stride == 0) {
        same = std::memcmp(engine, ours, bytes) == 0;
    } else {
        for (u64 at = 0; at < bytes && same; at += stride) {
            same = std::memcmp(static_cast<const u8*>(engine) + at, static_cast<const u8*>(ours) + at, used) == 0;
        }
    }
    s4v_checked.fetch_add(1, std::memory_order_relaxed);
    if (!same) {
        s4v_differ.fetch_add(1, std::memory_order_relaxed);
        s4v_part_differ[part].fetch_add(1, std::memory_order_relaxed);
        u32 expected = 0;
        if (s4v_first_part.compare_exchange_strong(expected, part)) {
            const u8* e = static_cast<const u8*>(engine);
            const u8* o = static_cast<const u8*>(ours);
            for (u64 at = 0; at + 4 <= bytes; at += 4) {
                if (std::memcmp(e + at, o + at, 4) != 0 && (stride == 0 || at % stride < used)) {
                    u32 a, b;
                    std::memcpy(&a, e + at, 4);
                    std::memcpy(&b, o + at, 4);
                    LOG_WARNING(Render, "S4 verify: part {} differs at {:#x}: engine {:#x}, ours {:#x}", part, at, a, b);
                    break;
                }
            }
        }
    }
}
} // namespace

u64 PS4_SYSV_ABI SceneRecordsProbeMapped(GuestHooks::MidContext* c) {
    if (S4VerifyOn() && t_s4.armed) {
        t_s4.engine_probes = c->rax >> 31 & 1 ? 0 : R<u64>(c->rsp + 0x860);
    }
    return 0;
}

u64 PS4_SYSV_ABI SceneRecordsItemsMapped(GuestHooks::MidContext* c) {
    if (S4VerifyOn() && t_s4.armed && c->r12 < 2) {
        t_s4.engine_items[c->r12] = c->rax >> 31 & 1 ? 0 : R<u64>(c->rsp + 0x860);
    }
    return 0;
}

u64 PS4_SYSV_ABI SceneRecords(GuestHooks::MidContext* c) {
    LightRecordsVerifyEnd(c); // S3's verify end sits at this address
    if (LegacyOn("SceneRecords")) {
        return 0;
    }
    const u64 rd = c->r13, view = c->r11, sp = c->rsp;
    if (S4VerifyOn()) {
        // ours into host copies; the engine's code runs; SceneRecordsVerifyEnd (at 0x01c5c67d) compares
        S4Verify& v = t_s4;
        v.ours = S4Out{};
        v.ours.live = false;
        v.probes.assign(0x80ull * R<u32>(sp + 0x164) + 0x80, 0);
        const u32 items = R<u32>(view + 0x3d0);
        for (u32 p = 0; p < 2; ++p) {
            v.items[p].assign(0x100ull * items + 0x100, 0);
            v.ours.items[p] = reinterpret_cast<u64>(v.items[p].data());
        }
        const u32 decals = R<u32>(sp + 0x168) + R<u32>(sp + 0x158);
        v.decals.assign(0x240ull * decals + 0x240, 0);
        v.second.assign(0x170ull * R<u32>(sp + 0x168) + 0x170, 0);
        v.ours.probes = reinterpret_cast<u64>(v.probes.data());
        v.ours.decals = reinterpret_cast<u64>(v.decals.data());
        v.ours.second = reinterpret_cast<u64>(v.second.data());
        v.engine_probes = 0;
        v.engine_items[0] = v.engine_items[1] = 0;
        BuildSceneRecords(rd, view, sp, v.ours);
        v.armed = true;
        return 0;
    }
    S4Out out;
    BuildSceneRecords(rd, view, sp, out);
    W<u64>(sp + 0x3c0, view);
    c->rbx = view;
    c->r13 = rd;
    s4_frames.fetch_add(1, std::memory_order_relaxed);
    return Global(SceneRecordsEnd);
}

void SceneRecordsVerifyEnd(GuestHooks::MidContext* c) {
    if (!S4VerifyOn() || !t_s4.armed) {
        return;
    }
    S4Verify& v = t_s4;
    v.armed = false;
    const u64 rd = c->r13, view = c->rbx, sp = c->rsp;
    s4v_frames.fetch_add(1, std::memory_order_relaxed);
    const u32 probes = R<u32>(sp + 0x164);
    if (v.engine_probes != 0) {
        S4Compare(1, reinterpret_cast<const void*>(v.engine_probes), v.probes.data(), 0x80ull * probes);
    }
    for (u32 p = 0; p < 2; ++p) {
        if (v.engine_items[p] != 0) {
            S4Compare(2 + p, reinterpret_cast<const void*>(v.engine_items[p]), v.items[p].data(), 0x100ull * v.ours.item_count[p], 0x100, 0xa0);
        }
    }
    const u32 items = R<u32>(view + 0x3d0);
    if (!v.ours.item_index.empty()) {
        // the engine sorted its list in place; ours was a sorted copy of the unsorted list, so the same order
        std::vector<u32> engine_index(items);
        for (u32 i = 0; i < items && i < v.ours.item_index.size(); ++i) {
            // the skipped items (+ 0x2d0 == -1 at the stage start; the caster lists change + 0x2d0 later in the stage) keep their old index
            engine_index[i] = v.ours.item_index[i] == 0xffffffffu ? 0xffffffffu : R<u32>(v.ours.item_order[i] + 0x2d4);
            if (engine_index[i] == 0xffffffffu && v.ours.item_index[i] != 0xffffffffu) {
                // reset by the item's (re)initialisation outside RenderScene (0x01a01558 writes -1) while the stage ran: not this stage's output
                engine_index[i] = v.ours.item_index[i];
                s4v_index_reset.fetch_add(1, std::memory_order_relaxed);
            }
        }
        S4Compare(4, engine_index.data(), v.ours.item_index.data(), 4ull * std::min<u64>(items, v.ours.item_index.size()));
        if (items == v.ours.item_order.size()) {
            S4Compare(10, reinterpret_cast<const void*>(R<u64>(view + 0x3c8)), v.ours.item_order.data(), 8ull * items); // the sort order
        }
    }
    const u32 decals = R<u32>(sp + 0x168) + R<u32>(sp + 0x158);
    if (decals != 0 && v.ours.second_ok) {
        S4Compare(5, reinterpret_cast<const void*>(R<u64>(sp + 0x320) + 16ull * v.ours.decal_first), v.decals.data(), 0x240ull * decals);
        // + 0x40 .. 0xbf of these records is not written by S4 (the buffer's old contents, read as such by the shader): not compared
        const u8* engine_second = reinterpret_cast<const u8*>(R<u64>(sp + 0x370));
        for (u32 i = 0; i < v.ours.second_count && engine_second != nullptr; ++i) {
            std::memcpy(v.second.data() + 0x170ull * i + 0x40, engine_second + 0x170ull * i + 0x40, 0x80);
        }
        S4Compare(6, engine_second, v.second.data(), 0x170ull * v.ours.second_count, 0x170, 0x150);
    }
    const u32 counts_engine[4] = {R<u32>(rd + 0x4414), R<u32>(rd + 0x3ff0), R<u32>(sp + 0x290), R<u32>(rd + 0x4140)};
    const u32 counts_ours[4] = {v.ours.second_count, v.ours.decal_end, decals != 0 && v.ours.second_ok ? v.ours.projectors : R<u32>(sp + 0x290),
                                v.ours.frame_projectors};
    S4Compare(7, counts_engine, counts_ours, sizeof(counts_engine));
    S4Compare(8, reinterpret_cast<const void*>(rd + 0x3180), v.ours.block, 0xc0);
    S4Compare(9, reinterpret_cast<const void*>(sp + 0x7c0), v.ours.stack7c0, 0x40);
}

namespace {
using ClearRtvFn = void(PS4_SYSV_ABI*)(u64, u64, u64);
using DrawGBufferFn = void(PS4_SYSV_ABI*)(u64, u32, u64, u64, u32, u32, u32);

void SetDefaultDepthStencil(u64 rd) {
    const u64 ctx = R<u64>(rd + 0x2d8);
    if (R<u64>(ctx + 0x46c8) != R<u64>(rd + 0x3bf0)) {
        W<u64>(ctx + 0x46c8, R<u64>(rd + 0x3bf0));
        W<u8>(ctx + 0x46d8, 1);
    }
}
void SetBlend(u64 rd, u64 blend_field) {
    const u64 ctx = R<u64>(rd + 0x2d8);
    W<u64>(ctx + 0x46f0, R<u64>(rd + blend_field));
    std::memcpy(reinterpret_cast<void*>(ctx + 0x46f8), reinterpret_cast<const void*>(Global(ShadowBlendFactors)), 0x10);
    W<u32>(ctx + 0x4708, 0xffffffffu);
    W<u8>(ctx + 0x470c, 1);
}
void SetRasterizer(u64 rd, u64 field, u32 value) {
    const u64 ctx = R<u64>(rd + 0x2d8);
    W<u64>(ctx + 0x46e0, R<u64>(rd + field));
    W<u32>(ctx + 0x46e8, value);
    W<u8>(ctx + 0x46ec, 1);
}
/// DrawZPass with the plain pass record at rsp + 0x860 (the slot the engine uses; read after the stage).
void ZPass(u64 rd, u64 sp, u64 list, u8 flag_0d) {
    const u64 pass = sp + 0x860;
    W<u64>(pass + 0x00, list);
    W<u32>(pass + 0x08, 0);
    W<u8>(pass + 0x0c, 0);
    W<u8>(pass + 0x0d, flag_0d);
    W<u32>(pass + 0x10, 0);
    W<u8>(pass + 0x14, 0);
    W<u32>(pass + 0x18, 0);
    W<u8>(pass + 0x1c, 0);
    W<u8>(pass + 0x1d, 0);
    W<u32>(pass + 0x20, 3);
    W<u64>(pass + 0x28, 0);
    reinterpret_cast<Call2>(Global(DrawZPass))(rd, pass);
    s5_zpasses.fetch_add(1, std::memory_order_relaxed);
}
/// The engine's inline label wait, without its packet: the async work it waits for is already ahead in our graphics stream's order.
void LabelWait(u64 label) {
    const u32 low = static_cast<u32>(label) & (label > 0xffff ? 0xfffffffcu : 0xffffu);
    const u64 high = (label >> 32) & 0xffff;
    Core::Vkb::Census::GraphicsWait(low | high << 32); // R6 census (note 36), as the InlineWait hooks
    s5_waits.fetch_add(1, std::memory_order_relaxed);
}
void Clear(u64 rd, u64 view_object, u64 color_slot, LightingOwn::ClearSlot slot=LightingOwn::ClearSlot::Count) {
    std::memset(reinterpret_cast<void*>(color_slot), 0, 0x10);
    if (slot!=LightingOwn::ClearSlot::Count && LightingOwn::TryCameraClear(slot,view_object)) return;
    reinterpret_cast<ClearRtvFn>(Global(ClearRtv))(R<u64>(rd + 0x2d8), view_object, color_slot);
}
} // namespace

u64 PS4_SYSV_ABI GBufferFirst(GuestHooks::MidContext* c) {
    if (LegacyOn("GBufferFirst") || !Core::Vkb::On()) {
        return 0; // the PS4 path needs the engine's wait packets
    }
    const u64 rd = c->r13, view = c->rcx, sp = c->rsp;
    const u64 swapchain = R<u64>(rd + 0x2d0);
    const u64 async_ctx = R<u64>(swapchain + 8ull * R<u32>(swapchain + 0x38) + 0x78);
    std::memset(reinterpret_cast<void*>(sp + 0x500), 0, 0x18);
    W<u64>(sp + 0xd8, async_ctx);
    if (PostOwn::Mode()) PostOwn::BeginScene(rd,async_ctx,view);
    if ((R<u32>(sp + 0xb4) | R<u32>(sp + 0x9c)) == 0) {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64, u32)>(Global(PostFilterDriver))(sp + 0x500, rd, async_ctx, view, 0, R<u32>(sp + 0x9c));
        s5_async_posts.fetch_add(1, std::memory_order_relaxed);
    }
    const u64 object = R<u64>(view + 0x290);
    const u64 env_texture = reinterpret_cast<Call2>(Global(DefaultEnvTexture))(rd, object);
    const u64 env = R<u64>(env_texture), env2 = R<u64>(env_texture + 8);
    W<u64>(sp + 0x3b0, env_texture);
    W<u64>(sp + 0x380, env2);
    {
        const u64 ctx = R<u64>(rd + 0x2d8);
        W<u32>(ctx + 0x44e8, 1);
        W<u32>(ctx + 0x44ec, 0);
        W<u32>(ctx + 0x44f0, 0);
        W<float>(ctx + 0x44f4, static_cast<float>(R<u32>(object + 0x4c)));
        W<float>(ctx + 0x44f8, static_cast<float>(R<u32>(object + 0x50)));
        W<u32>(ctx + 0x44fc, 0);
        W<u32>(ctx + 0x4500, 0x3f800000);
        W<u8>(ctx + 0x466c, 1);
    }
    const auto velocity_target = [&] { return R<u64>(R<u64>(rd + 0x8920 + 8ull * R<u32>(rd + 0x8918)) + 0x60); };
    const u64 depth = R<u64>(R<u64>(rd + 0x3a8) + 0x30);
    {
        const u64 ctx = R<u64>(rd + 0x2d8);
        W<u32>(ctx + 0x4484, 5);
        std::memcpy(reinterpret_cast<void*>(ctx + 0x4488), reinterpret_cast<const void*>(env + 0x50), 0x20);
        W<u64>(ctx + 0x44a8, (R<u8>(env_texture + 0x59) & 1) != 0 ? 0 : velocity_target());
        std::memset(reinterpret_cast<void*>(ctx + 0x44b0), 0, 0x18);
        W<u8>(ctx + 0x44c8, 1);
        W<u64>(ctx + 0x44d0, depth);
        W<u8>(ctx + 0x44d8, 1);
    }
    Clear(rd, velocity_target(), sp + 0x860, LightingOwn::ClearSlot::Velocity);
    if (Core::GeometryCapture::On()) [[unlikely]] {
        Core::GeometryCapture::BeforeDepth(rd, view); // (offline cave dataset, TLG_SCENE_CAPTURE)
    }
    // (the geometry scene, TLG_GBUFFER_OWN: a frame it has planned it draws itself, both passes behind the clears below; this pass's states are set all the same)
    const bool own = Core::GeometryOwn::On() && Core::GeometryOwn::Begin(rd, view);
    SetRasterizer(rd, 0x3c30, 0x20);
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(ProOn))(rd);
    if (R<u32>(view + 0x708) != 0) {
        SetDefaultDepthStencil(rd);
        SetBlend(rd, 0x3ca8);
        if (!own) [[likely]] {
            ZPass(rd, sp, view + 0x700, 0);
        }
    }
    W<u64>(sp + 0x50, view + 0x700);
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(ProOff))(rd);
    const auto* exit=own ? Core::GeometryOwn::ExitFor(view) : nullptr;
    if (exit ? exit->last.has_value() : R<u32>(view + 0x480) != 0) {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(ProOn))(rd);
        SetDefaultDepthStencil(rd);
        SetBlend(rd, 0x3ce0);
        SetRasterizer(rd, 0x3c28, 0x20);
        if (!own) [[likely]] {
            ZPass(rd, sp, view + 0x478, 1);
        }
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(ProOff))(rd);
    }
    if (R<u32>(view + 0x6d8) != 0) {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(ProOn))(rd);
        if (R<u32>(view + 0x6d8) != 0) {
            SetDefaultDepthStencil(rd);
            SetBlend(rd, 0x3ca8);
            ZPass(rd, sp, view + 0x6d0, 0);
        }
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(ProOff))(rd);
    }
    SetDefaultDepthStencil(rd);
    SetBlend(rd, 0x3ca8);
    if (const u64 label = R<u64>(sp + 0x500); label != 0) {
        LabelWait(label);
    }
    W<u64>(sp + 0x370, env);
    Clear(rd, R<u64>(env + 0x60), sp + 0x7c0, LightingOwn::ClearSlot::Surface2);
    Clear(rd, R<u64>(env + 0x68), sp + 0x820, LightingOwn::ClearSlot::Surface3);
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(ProOn))(rd);
    const u32 velocity_on = (R<u32>(env_texture + 0x58) & 0x100) == 0 ? 1 : 0;
    if (Core::GeometryCapture::On()) [[unlikely]] {
        Core::GeometryCapture::BeforeColour(rd, view, env_texture, velocity_on != 0);
    }
    if (Core::GeometryOwn::On() && !own) [[unlikely]] {
        Core::GeometryOwn::BeforeColour();
    }
    if (own) [[unlikely]] {
        const auto drawn = Core::GeometryOwn::Draw();
        if (drawn.draws && Core::LightingOwn::Checking()) Core::LightingOwn::Geometry(view);
        Core::NativeZPassGen::GBufferDrawnByOurs(rd, view + 0x478, 0x20, drawn.draws, drawn.triangles);
    } else if (R<u32>(view + 0x480) != 0) {
        reinterpret_cast<DrawGBufferFn>(Global(DrawGBufferPrimitives))(rd, 0, view + 0x478, R<u64>(view + 0x448), 0x20, 0, velocity_on);
        s5_gbuffer.fetch_add(1, std::memory_order_relaxed);
    }
    if (Core::GeometryOwn::On() && !own) [[unlikely]] {
        Core::GeometryOwn::After();
    }
    if (Core::GeometryOwn::On()) [[unlikely]] {
        Core::GeometryOwn::NoteState(rd, own);
    }
    if (Core::GeometryCapture::On()) [[unlikely]] {
        Core::GeometryCapture::After(rd, view);
    }
    if (const u64 label = R<u64>(sp + 0x510); label != 0) {
        LabelWait(label);
    }
    if (R<u32>(view + 0x6d8) != 0 || R<u32>(view + 0x6f0) != 0) {
        s5_second_frames.fetch_add(1, std::memory_order_relaxed);
        for (u32 k = 0; k < 2; ++k) {
            const u32 n = R<u32>(view + (k == 0 ? 0x6d8 : 0x6f0));
            s5_second_lists[k].fetch_add(n != 0 ? 1 : 0, std::memory_order_relaxed);
            s5_second_entries[k].fetch_add(n, std::memory_order_relaxed);
        }
        Clear(rd, R<u64>(env2 + 0x50), sp + 0x860);
        const auto targets = [&](u64 sixth) {
            const u64 ctx = R<u64>(rd + 0x2d8);
            W<u32>(ctx + 0x4484, 6);
            std::memcpy(reinterpret_cast<void*>(ctx + 0x4488), reinterpret_cast<const void*>(env + 0x50), 0x20);
            W<u64>(ctx + 0x44a8, velocity_target());
            W<u64>(ctx + 0x44b0, sixth);
            std::memset(reinterpret_cast<void*>(ctx + 0x44b8), 0, 0x10);
            W<u8>(ctx + 0x44c8, 1);
            W<u64>(ctx + 0x44d0, R<u64>(R<u64>(rd + 0x3a8) + 0x30));
            W<u8>(ctx + 0x44d8, 1);
        };
        targets(R<u64>(env2 + 0x50));
        reinterpret_cast<DrawGBufferFn>(Global(DrawGBufferPrimitives))(rd, 0, view + 0x6d0, R<u64>(view + 0x448), 0x20, 0, velocity_on);
        reinterpret_cast<DrawGBufferFn>(Global(DrawGBufferPrimitives))(rd, 0, view + 0x6e8, R<u64>(view + 0x448), 0x20, 0, velocity_on);
        s5_gbuffer.fetch_add(2, std::memory_order_relaxed);
        targets(0);
    }
    c->r10 = view;
    c->rbx = rd;
    s5_frames.fetch_add(1, std::memory_order_relaxed);
    return Global(GBufferFirstEnd);
}

u64 PS4_SYSV_ABI GBufferSecond(GuestHooks::MidContext* c) {
    if (LegacyOn("GBufferSecond")) {
        return 0;
    }
    const u64 view = c->r10, rd = c->rbx, sp = c->rsp;
    const auto depth = [&] { return R<u64>(R<u64>(rd + 0x3a8) + 0x30); };
    if (R<u32>(view + 0x6c0) != 0) {
        const u64 env = R<u64>(sp + 0x370), env_texture = R<u64>(sp + 0x3b0), env2 = R<u64>(sp + 0x380);
        const u32 no_velocity = R<u32>(env_texture + 0x58) & 0x100;
        const u64 velocity = no_velocity != 0 ? 0 : R<u64>(R<u64>(rd + 0x8920 + 8ull * R<u32>(rd + 0x8918)) + 0x60);
        const auto targets = [&](u64 sixth) {
            const u64 ctx = R<u64>(rd + 0x2d8);
            W<u32>(ctx + 0x4484, 6);
            std::memcpy(reinterpret_cast<void*>(ctx + 0x4488), reinterpret_cast<const void*>(env + 0x50), 0x20);
            W<u64>(ctx + 0x44a8, velocity);
            W<u64>(ctx + 0x44b0, sixth);
            std::memset(reinterpret_cast<void*>(ctx + 0x44b8), 0, 0x10);
            W<u8>(ctx + 0x44c8, 1);
            W<u64>(ctx + 0x44d0, depth());
            W<u8>(ctx + 0x44d8, 1);
        };
        targets(R<u64>(env2 + 0x50));
        const u64 scene = R<u64>(view + 0x448);
        const auto gpu_view = [&](u64 texture) -> u64 {
            if (texture == 0) {
                return 0;
            }
            const u64 gpu = reinterpret_cast<Call2>(Global(GetGpuTexture))(rd, texture);
            return gpu != 0 ? R<u64>(gpu + 0x48) : 0;
        };
        const u64 t0 = gpu_view(R<u64>(scene + 0x240));
        const u64 t1 = gpu_view(R<u64>(scene + 0x248));
        W<u64>(R<u64>(rd + 0x2d8) + 0xa28, t0);
        W<u64>(R<u64>(rd + 0x2d8) + 0xa30, t1);
        reinterpret_cast<DrawGBufferFn>(Global(DrawGBufferPrimitives))(rd, 1, view + 0x6b8, R<u64>(view + 0x448), 0x10, 0, no_velocity == 0 ? 1 : 0);
        std::memset(reinterpret_cast<void*>(R<u64>(rd + 0x2d8) + 0xa28), 0, 0x10);
        targets(0);
        s6_scene_lists.fetch_add(1, std::memory_order_relaxed);
    }
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(ProOff))(rd);
    reinterpret_cast<Call2>(Global(DecompressDepth))(R<u64>(rd + 0x2d8), R<u64>(depth() + 0x30));
    {
        const u64 current = R<u64>(rd + 0x3b0), previous = R<u64>(rd + 0x3a8);
        const u64 field = R<u64>(current + 0x28) != 0 ? 0x58 : 0x50;
        const u64 ctx=R<u64>(rd+0x2d8), dst=R<u64>(R<u64>(current+field)+0x40), src=R<u64>(R<u64>(previous+field)+0x40);
        if (!Core::LightingOwn::TryCameraDepth(view,ctx,dst,src))
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64)>(Global(ExCsDepthCopy))(ctx,dst,src);
    }
    SetRasterizer(rd, 0x3c30, 0x20);
    if (R<u64>(rd + 0x8930) != 0) {
        const float bias = R<u32>(Global(ProFrameParity)) != 0 ? R<float>(Global(0x024f1530)) : R<float>(Global(0x024f152c));
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float)>(Global(ProLodBias))(R<u64>(rd + 0x2d8), bias);
    }
    W<u64>(sp + 0x80, view + 0x760);
    if (R<u32>(view + 0x768) != 0) {
        const u64 forward_depth=depth();
        if (const u64 d = forward_depth; d != 0) {
            const u64 ctx = R<u64>(rd + 0x2d8);
            W<u32>(ctx + 0x4484, 5);
            std::memset(reinterpret_cast<void*>(ctx + 0x4488), 0, 0x40);
            W<u8>(ctx + 0x44c8, 1);
            W<u64>(ctx + 0x44d0, d);
            W<u8>(ctx + 0x44d8, 1);
        }
        SetDefaultDepthStencil(rd);
        SetBlend(rd, 0x3ca8);
        if (!Core::GeometryOwn::BeginForwardDepth(rd,view,forward_depth)) {
            ZPass(rd, sp, view + 0x760, 0);
            Core::GeometryOwn::EndForwardDepth();
        }
        s6_zpasses.fetch_add(1, std::memory_order_relaxed);
    }
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(ProOff))(rd);
    reinterpret_cast<Call2>(Global(EnvFinish))(R<u64>(rd + 0x3b0), R<u64>(rd + 0x2d8));
    c->rbx = view;
    c->r13 = rd;
    s6_frames.fetch_add(1, std::memory_order_relaxed);
    return Global(GBufferSecondEnd);
}

namespace {
/// A shader slot of the draw context (64-bit reference counts at + 8, released through virtual + 0x10), as the engine's inline swap.
void SetShader(u64 ctx, u64 slot, u64 shader, u8 dirty_bit) {
    const u64 old = R<u64>(ctx + slot);
    if (old == shader) {
        return;
    }
    if (old != 0 && std::atomic_ref<u64>(*reinterpret_cast<u64*>(old + 8)).fetch_sub(1) == 1) {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(R<u64>(R<u64>(old) + 0x10))(old);
    }
    W<u64>(ctx + slot, shader);
    if (shader != 0) {
        std::atomic_ref<u64>(*reinterpret_cast<u64*>(shader + 8)).fetch_add(1);
    }
    W<u8>(ctx + 0x46a0, R<u8>(ctx + 0x46a0) | dirty_bit);
}
} // namespace

// ------------------------------------------------------------------------------------------------------------------------------- C8k: S7 under the C8 front end
// C8k (native plan/c8/c8k-s7-decals-contract.md; TLG_C8_PASSES=deferred_decal with TLG_C8_MODE=verify|outcheck|pilot; default off, not in `all`): each decal's
// 36-vertex cube as an explicit description (Core::Vkb::Graphics::DrawDesc), issued with DrawNative. The pass's own context writes stay (it is port code: the
// context it leaves is the legacy one by construction); the engine's texture bind (0x01c92b60) and the constant update stay as counted adapters.
//   description  from the pass's inputs: the default env targets (at most 8) and the previous env depth, the cube vertex buffer (render device + 0x3ff8,
//                stride 16) with input layout + 0x3d68 and its fetch shader, VS + 0x7e8, the decal's PS and blend, rasterizer + 0x3bf8, depth-stencil
//                + 0x3c48 ref 0x20, topology 4; viewport, blend factors and target 7 as the context holds them. Slots: the context's tables as the pass
//                starts, then the pass's writes (pixel SRV 21 = the current env depth view) and per decal the texture bind as its plain stores (pixel SRVs
//                0 .. 8, 10 .. 18 and 55 + its list, vertex SRVs 66 + its list, constant buffers 2 / 3 of both stages; under the bind set's reader lock).
//                A constant buffer slot holding render device + 0x3640 (the decal block) is owned bytes: render device + 0x3510 as the update sends it.
//   pilot        before the first draw the pending Maps (the cube) taken and the targets' first-use effects; each draw DrawNative, then the captured
//                draw's context effects (DrawContextEffects). A refusal: that decal's legacy draw (the leak gate counts it).
//   verify       the pass runs legacy with the graphics reference sink; per decal the description before the draw, DescribeNative and the reference's record
//                after it, and the boundary (a copy of the context with the candidate's effects against the context after the legacy draw).
//   outcheck     a sampled verify instance: the colour targets and the depth stencil view saved before the first draw, R after the pass, the descriptions
//                replayed natively, N. TLG_C8_OUTCHECK_CONTROL=2: the native replay left out (every written texel differs).
namespace {
namespace CG = Core::Vkb::Graphics;
namespace CC = Core::C8;
constexpr u32 C8S7CtxBytes = 0x13100;
constexpr u64 C8S7View = 0x7e00;
CG::ObjectRef C8S7Ref(u64 object) {
    if (object == 0 || !IsHeapPointer(object) || (object & 7) != 0) {
        return {};
    }
    return {.object = object, .id = R<u64>(object + 0x10), .pointer_gen = Core::Vkb::ObjectPointerGen(object)};
}
const char* C8S7Why(CG::NativeWhy why) {
    static constexpr const char* names[] = {"vkb_not_ready",  "vkb_kind",        "vkb_no_fixed",    "vkb_variant_missing", "vkb_flat_stage",
                                            "vkb_record_stage", "vkb_attributes", "vkb_slot_missing", "vkb_unsupported",   "vkb_hand_over",
                                            "vkb_object_stale", "vkb_fetch_missing", "vkb_flat_slot_missing", "vkb_flat_input"};
    const u32 i = static_cast<u32>(why);
    return i < std::size(names) ? names[i] : "vkb_refused";
}
struct C8S7State {
    std::atomic<u64> seq{0};
    std::atomic<u64> passes{0}, decals{0}, native_draws{0}, legacy_draws{0}, submit_failed{0}, fixed_null{0};
    std::atomic<u64> ref_draws{0}, ref_captured{0}, described{0}, describe_refused{0}, unresolved{0}, boundary_draws{0}, boundary_differs{0};
    std::atomic<u64> adapter_binds{0}, adapter_updates{0}, owned_blocks{0};
    std::atomic<u64> oc_seen{0}, oc_begun{0}, oc_native{0}, oc_aborted{0}, oc_controls{0};
    std::array<std::atomic<u64>, static_cast<size_t>(CG::NativeWhy::Count)> refusals{};
    std::array<std::atomic<u64>, static_cast<size_t>(CG::NativeWhy::Count)> describe_refusals{}; // verify: why DescribeNative refused a decal
    std::atomic<u64> describe_fixed_null{0}, not_submitted{0};
    std::mutex mutex;
    std::map<u32, u64> diff_offsets; // (mutex) the first differing context offset of a boundary difference -> draws (at most 64 offsets)
};
C8S7State& C8S7() {
    static C8S7State state;
    return state;
}
/// One run of the family over the pass (render thread): role 1 pilot, 2 verify reference
struct C8S7Run {
    u32 role{0};
    u64 ctx{0}, rd{0};
    std::array<std::array<u64, 128>, 2> srv{};
    std::array<std::array<u64, 16>, 2> sampler{}, cbs{};
    std::array<u64, 8> rtv{};
    u32 targets{0}, first{0}, instances{1};
    u64 dsv{0}, target7{0}, vs{0}, layout{0}, fetch{0}, vb{0}, cbo{0};
    std::array<u32, 6> viewport{};
    std::array<u32, 4> factors{};
    bool effects_done{false};
    std::vector<CG::DrawDesc> descs;
    std::vector<u8> desc_ok; // verify: per issued decal, whether its description was made (its fixed state)
    // verify / outcheck
    CC::PassRecord ref, ref_out, cand_out;
    size_t records_before{0};
    std::vector<u8> scratch;
    u32 captured{0}, issued{0};
    bool unresolved{false}, described_all{true};
    Core::Vkb::Stream::Outcheck::Check* oc{nullptr};
    bool oc_control{false};
};
thread_local C8S7Run t_c8_s7;

/// The pass's inputs, after its own context writes and before the first decal (the tables: the context as the pass found them, plus the pass's SRV 21)
void C8S7Begin(C8S7Run& run, u32 role, u64 rd, u64 env, u32 targets, u32 first) {
    run.role = role, run.rd = rd, run.ctx = R<u64>(rd + 0x2d8);
    const u64 ctx = run.ctx;
    for (u32 s = 0; s < 2; ++s) {
        for (u32 i = 0; i < 128; ++i) {
            run.srv[s][i] = R<u64>(ctx + 0x580 + s * 0x400 + i * 8);
        }
        for (u32 i = 0; i < 16; ++i) {
            run.sampler[s][i] = R<u64>(ctx + 0x1d80 + s * 0x80 + i * 8);
            run.cbs[s][i] = R<u64>(ctx + 0x280 + s * 0x80 + i * 8);
        }
    }
    run.srv[1][21] = R<u64>(R<u64>(R<u64>(rd + 0x3b0) + 0x50) + 0x48); // (the pass's write: ctx + 0xa28, the current env depth view)
    run.targets = targets, run.first = first;
    run.rtv = {};
    for (u32 i = 0; i < targets && i < 8; ++i) {
        run.rtv[i] = R<u64>(env + 0x50 + 8ull * i);
    }
    run.dsv = R<u64>(R<u64>(rd + 0x3a8) + 0x30);
    run.target7 = R<u64>(ctx + 0x130e0);
    run.vs = R<u64>(rd + 0x7e8);
    run.layout = R<u64>(rd + 0x3d68);
    run.fetch = Core::NativeDraw::FetchObjectFor(run.layout, run.vs);
    run.vb = R<u64>(rd + 0x3ff8);
    run.cbo = R<u64>(rd + 0x3640);
    run.instances = std::max<u32>(R<u32>(ctx + 0x4724), 1);
    for (u32 i = 0; i < 6; ++i) {
        run.viewport[i] = R<u32>(ctx + 0x44ec + 4 * i);
    }
    for (u32 i = 0; i < 4; ++i) {
        run.factors[i] = R<u32>(Global(ShadowBlendFactors) + 4 * i); // (SetBlend's factors)
    }
    run.effects_done = false;
    run.descs.clear();
    run.desc_ok.clear();
    if (role == 2) {
        run.scratch.resize(C8S7CtxBytes);
    }
    run.ref = {}, run.ref_out = {}, run.cand_out = {};
    run.records_before = 0;
    run.captured = run.issued = 0;
    run.unresolved = false, run.described_all = true;
    run.oc = nullptr, run.oc_control = false;
}
/// The texture bind of decal object `object` (0x01c92b60) as its plain stores into the run's tables, under the bind set's reader lock (FUN_0120d030)
void C8S7Bind(C8S7Run& run, u64 object) {
    auto* lock = reinterpret_cast<std::atomic<u32>*>(object + 0x1e0);
    for (;;) {
        u32 expected = lock->load(std::memory_order_relaxed) & 0xffff;
        if (lock->compare_exchange_strong(expected, expected + 1, std::memory_order_acquire)) {
            break;
        }
        std::this_thread::yield();
    }
    const u64 set = R<u64>(object + 0x38);
    for (u32 i = 0; i < 9; ++i) {
        run.srv[1][i] = R<u64>(set + 0x450 + 8ull * i);
    }
    if (R<u32>(set + 0x444) != 0) {
        for (u32 i = 0; i < 9; ++i) {
            run.srv[1][10 + i] = R<u64>(set + 0x498 + 8ull * i);
        }
    }
    if (const u64 views = R<u64>(set + 0x4f0); views != 0) {
        for (u32 i = 0; i < R<u32>(set + 0x4f8) && 66 + i < 128; ++i) {
            run.srv[0][66 + i] = R<u64>(views + 8ull * i);
        }
    }
    if (const u64 views = R<u64>(set + 0x4e0); views != 0) {
        for (u32 i = 0; i < R<u32>(set + 0x4e8) && 55 + i < 128; ++i) {
            run.srv[1][55 + i] = R<u64>(views + 8ull * i);
        }
    }
    const u64 index_word = R<u64>(set + 0x440);
    const u64 index = (index_word & 0xffffffffull) * 0xb0;
    const u64 slot = R<u64>(set + 0xc0 + index);
    run.cbs[0][2] = slot, run.cbs[1][2] = slot;
    if ((index_word >> 32) != 0) {
        const u64 second = R<u64>(set + 0x2d0 + index);
        run.cbs[0][3] = second, run.cbs[1][3] = second;
    }
    lock->fetch_sub(1, std::memory_order_release);
}
/// The description of the decal about to be drawn (its pixel shader and blend object). False: its fixed state could not be made.
bool C8S7Describe(C8S7Run& run, u64 ps, u64 blend, CG::DrawDesc& d) {
    d.Clear();
    d.kind = 1;
    d.count = 0x24;
    d.first = run.first;
    d.instances = run.instances;
    d.vs = C8S7Ref(run.vs);
    d.ps = C8S7Ref(ps);
    d.input_layout = run.layout;
    d.fetch = run.fetch;
    d.vertex[0] = {.slot = 0, .buffer = C8S7Ref(run.vb), .stride = 0x10, .offset = 0};
    d.vertex_count = 1;
    Core::NativeDraw::FixedInputs in;
    in.blend = blend;
    in.raster = R<u64>(run.rd + 0x3bf8);
    in.depth_stencil = R<u64>(run.rd + 0x3c48);
    in.dsv = run.dsv;
    in.ps = ps;
    in.topology = 4;
    in.target7 = run.target7 != 0;
    in.stencil_ref = 0x20;
    in.blend_factor = run.factors;
    in.viewport = run.viewport;
    d.fixed = Core::NativeDraw::FixedStateFrom(in, &d.fixed_key);
    if (d.fixed == nullptr) {
        C8S7().fixed_null.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    d.rtv_count = run.targets;
    for (u32 i = 0; i < run.targets && i < 7; ++i) {
        d.rtv[i] = C8S7Ref(run.rtv[i]);
    }
    d.rtv[7] = C8S7Ref(run.target7);
    d.dsv = C8S7Ref(run.dsv);
    const u32 owned = run.cbo != 0 ? std::min<u32>(R<u32>(run.cbo + 0x180), 0x10000) : 0;
    for (u8 s = 0; s < 2; ++s) {
        for (u32 i = 0; i < 128; ++i) {
            if (const CG::ObjectRef r = C8S7Ref(run.srv[s][i]); r.object != 0) {
                d.slots.push_back({.stage = s, .kind = 1, .slot = static_cast<u8>(i), .object = r});
            }
        }
        for (u32 i = 0; i < 16; ++i) {
            if (const CG::ObjectRef r = C8S7Ref(run.sampler[s][i]); r.object != 0) {
                d.slots.push_back({.stage = s, .kind = 2, .slot = static_cast<u8>(i), .object = r});
            }
        }
        for (u32 i = 0; i < 16; ++i) {
            const CG::ObjectRef r = C8S7Ref(run.cbs[s][i]);
            if (r.object == 0) {
                continue;
            }
            CG::SlotBinding b{.stage = s, .kind = 3, .slot = static_cast<u8>(i)};
            b.cb.buffer = r;
            if (r.object == run.cbo && owned != 0) { // the decal block: the bytes the update sends (render device + 0x3510, the resource's size)
                if (d.constants.empty()) {
                    d.constants.assign(reinterpret_cast<const u8*>(run.rd + 0x3510), reinterpret_cast<const u8*>(run.rd + 0x3510) + owned);
                    C8S7().owned_blocks.fetch_add(1, std::memory_order_relaxed);
                }
                b.cb.kind = CG::ConstRange::Kind::Owned, b.cb.offset = 0, b.cb.size = owned;
            } else {
                b.cb.kind = CG::ConstRange::Kind::Engine;
            }
            d.slots.push_back(b);
        }
    }
    return true;
}
/// The decal's draw (after its texture bind and constant update). True: taken natively (the legacy draw is not made).
bool C8S7Draw(C8S7Run& run, u64 ps, u64 blend) {
    C8S7State& z = C8S7();
    CG::DrawDesc& d = run.descs.emplace_back();
    const bool described = C8S7Describe(run, ps, blend, d);
    if (run.role == 2) {
        run.desc_ok.push_back(described ? 1 : 0);
        std::memcpy(run.scratch.data(), reinterpret_cast<const void*>(run.ctx), C8S7CtxBytes);
        Core::NativeDraw::DrawContextEffects(reinterpret_cast<u64>(run.scratch.data()), 1, 0x24, run.first, 0, false);
        run.records_before = run.ref.draws.size();
        return false;
    }
    if (!described) {
        run.descs.pop_back();
        z.legacy_draws.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    if (!run.effects_done) { // (before the first native draw: what the legacy first draw takes: the pending Maps, the targets' first-use effects)
        run.effects_done = true;
        Core::NativeDraw::FlushPendingMaps();
        std::array<u64, 8> views = run.rtv;
        Core::NativeDraw::TargetSideEffects(run.targets, views.data(), run.dsv, R<u32>(run.ctx + 0x47ac));
    }
    if (!CG::DrawNative(d, CG::Site{.ghidra = DeferredDecalsEnd, .family = static_cast<u8>(CC::Pass::DeferredDecal)})) {
        CG::NativeWhy w{};
        (void)CG::CanDrawNative(d, &w);
        z.refusals[std::min<size_t>(static_cast<size_t>(w), z.refusals.size() - 1)].fetch_add(1, std::memory_order_relaxed);
        z.legacy_draws.fetch_add(1, std::memory_order_relaxed);
        CC::NoteLegacy(CC::Pass::DeferredDecal, CC::LegacyKind::Recapture, 1, CC::LegacyScope::NativeInstance); // (the leak gate)
        run.descs.pop_back();
        return false;
    }
    z.submit_failed.fetch_add(CG::LastDrawResult().outcome == CG::DrawOutcome::Dropped ? 1 : 0, std::memory_order_relaxed);
    Core::NativeDraw::DrawContextEffects(run.ctx, 1, 0x24, run.first, 0, true);
    z.native_draws.fetch_add(1, std::memory_order_relaxed);
    return true;
}
/// Verify, after the decal's legacy draw: the pair and the boundary entry
void C8S7After(C8S7Run& run) {
    if (run.role != 2) {
        return;
    }
    C8S7State& z = C8S7();
    const u32 i = run.issued++;
    const bool captured = run.ref.draws.size() != run.records_before;
    run.captured += captured ? 1 : 0;
    const auto put = [](CC::PassRecord& out, const CC::DrawRecord& src) {
        CC::DrawRecord& r = out.draws.emplace_back(src);
        r.epoch = out.id.epoch, r.frame = out.id.frame, r.view = out.id.view, r.pass_index = out.id.pass_index;
        r.ordinal = static_cast<u32>(out.draws.size() - 1);
    };
    thread_local CC::DrawRecord described;
    described = CC::DrawRecord{};
    const bool made = run.desc_ok.size() == run.issued && run.desc_ok.back() != 0;
    const bool have = made && CG::DescribeNative(run.descs.back(), described);
    (have ? z.described : z.describe_refused).fetch_add(1, std::memory_order_relaxed);
    if (!have) { // the reason, counted (a description without a fixed state apart)
        if (!made) {
            z.describe_fixed_null.fetch_add(1, std::memory_order_relaxed);
        } else {
            CG::NativeWhy w = CG::NativeWhy::Unsupported;
            (void)CG::CanDrawNative(run.descs.back(), &w);
            z.describe_refusals[std::min<size_t>(static_cast<size_t>(w), z.describe_refusals.size() - 1)].fetch_add(1, std::memory_order_relaxed);
        }
    }
    run.described_all = run.described_all && have;
    if (captured && have) {
        put(run.ref_out, run.ref.draws[run.records_before]);
        put(run.cand_out, described);
    } else {
        run.unresolved = true;
        z.unresolved.fetch_add(1, std::memory_order_relaxed);
    }
    z.boundary_draws.fetch_add(1, std::memory_order_relaxed);
    const u8* live = reinterpret_cast<const u8*>(run.ctx);
    const u8* cand = run.scratch.data();
    u32 cand_word = 0, ref_word = 0;
    if (std::memcmp(live, cand, C8S7CtxBytes) != 0) {
        u32 at = 0;
        while (at + 4 <= C8S7CtxBytes && std::memcmp(live + at, cand + at, 4) == 0) {
            at += 4;
        }
        std::memcpy(&cand_word, cand + at, 4);
        std::memcpy(&ref_word, live + at, 4);
        cand_word ^= 0x80000000u | at, ref_word ^= 0x80000000u | at;
        z.boundary_differs.fetch_add(1, std::memory_order_relaxed);
        std::scoped_lock lock{z.mutex};
        if (z.diff_offsets.size() < 64 || z.diff_offsets.contains(at)) {
            ++z.diff_offsets[at];
        }
    }
    const u32 tag = 0x40000000u | 0x370000u | (i & 0xffffu);
    run.cand_out.effects.push_back({CC::Effect::Other, (u64{tag} << 32) | cand_word});
    run.ref_out.effects.push_back({CC::Effect::Other, (u64{tag} << 32) | ref_word});
}
/// Outcheck, before the first decal's draw: its colour targets and depth stencil view saved
void C8S7OutcheckBegin(C8S7Run& run, const CC::PassIdentity& id) {
    namespace O = Core::Vkb::Stream::Outcheck;
    C8S7State& z = C8S7();
    const u64 seen = z.oc_seen.fetch_add(1, std::memory_order_relaxed);
    static const u64 every = [] { const char* e = std::getenv("TLG_C8_OUTCHECK_EVERY"); return e != nullptr && e[0] != 0 ? std::max<u64>(std::strtoull(e, nullptr, 10), 1) : 8ull; }();
    if (seen >= 8 && seen % every != 0) {
        return;
    }
    static const bool control_on = [] { const char* e = std::getenv("TLG_C8_OUTCHECK_CONTROL"); return e != nullptr && e[0] == '2'; }();
    Core::C8::SetOutcheckReport(&O::Report);
    std::array<O::Target, 9> targets{};
    u32 n = 0;
    for (u32 i = 0; i < run.targets && i < 8; ++i) {
        if (run.rtv[i] != 0) {
            targets[n++] = O::Target{.view_id = R<u64>(run.rtv[i] + 0x10)};
        }
    }
    if (run.dsv != 0) {
        targets[n++] = O::Target{.view_id = R<u64>(run.dsv + 0x10), .depth = true};
    }
    run.oc_control = control_on && z.oc_begun.load(std::memory_order_relaxed) % 4 == 3;
    const O::Meta meta{.frame = Core::DebugServer::PresentCount(), .view = C8S7View, .seq = id.frame, .control = run.oc_control};
    const char* why = nullptr;
    run.oc = O::Begin(std::span<const O::Target>{targets.data(), n}, meta, why);
    if (run.oc != nullptr) {
        z.oc_begun.fetch_add(1, std::memory_order_relaxed);
        z.oc_controls.fetch_add(run.oc_control ? 1 : 0, std::memory_order_relaxed);
    }
}
/// After the pass: the outcheck's native replay, the verify records submitted, the counts
void C8S7End(C8S7Run& run, u32 decals) {
    namespace O = Core::Vkb::Stream::Outcheck;
    C8S7State& z = C8S7();
    z.decals.fetch_add(decals, std::memory_order_relaxed);
    if (run.role == 1) {
        const u64 native = run.descs.size();
        CC::NoteAdapter(CC::Pass::DeferredDecal, CC::AdapterKind::CtxSetter, decals);
        CC::NoteAdapter(CC::Pass::DeferredDecal, CC::AdapterKind::UpdateSubresource, decals);
        z.adapter_binds.fetch_add(decals, std::memory_order_relaxed);
        z.adapter_updates.fetch_add(decals, std::memory_order_relaxed);
        if (native != 0) {
            CC::Count(CC::Pass::DeferredDecal, CC::Counter::ViewsEligible);
            CC::Count(CC::Pass::DeferredDecal, CC::Counter::DrawsNative, native);
            if (native == decals) {
                CC::Count(CC::Pass::DeferredDecal, CC::Counter::ViewsExecutedNative);
            }
        } else {
            CC::Fallback(CC::Pass::DeferredDecal, "vkb_refused_at_draw");
        }
        CC::NoteCoverage(CC::Pass::DeferredDecal, 0, decals, native != 0, native);
        return;
    }
    if (run.oc != nullptr) {
        O::Reference(run.oc);
        bool ok = true;
        u32 emitted = 0;
        if (!run.oc_control && run.described_all) { // (the positive control: the replay left out)
            for (const CG::DrawDesc& d : run.descs) {
                if (!CG::DrawNative(d, CG::Site{.ghidra = DeferredDecalsEnd, .family = static_cast<u8>(CC::Pass::DeferredDecal)}) ||
                    CG::LastDrawResult().outcome == CG::DrawOutcome::Dropped) {
                    ok = false;
                    break;
                }
                ++emitted;
            }
        }
        if (!ok || !run.described_all) {
            z.oc_aborted.fetch_add(1, std::memory_order_relaxed);
            O::Abort(run.oc, emitted == 0 ? "native_refused_at_draw" : "native_failed");
        } else {
            z.oc_native.fetch_add(1, std::memory_order_relaxed);
            O::Finish(run.oc);
        }
        run.oc = nullptr;
    }
    z.ref_draws.fetch_add(run.issued, std::memory_order_relaxed);
    z.ref_captured.fetch_add(run.captured, std::memory_order_relaxed);
    CC::Count(CC::Pass::DeferredDecal, CC::Counter::DrawsReference, run.issued);
    if (run.captured != run.ref.draws.size()) {
        run.unresolved = true;
    }
    run.ref_out.unresolved = run.unresolved;
    run.cand_out.unresolved = run.unresolved;
    const bool described_all = run.described_all;
    const u32 issued = run.issued;
    if (described_all) { // (a refused description: the instance is the fallback; its records are not compared, so its boundary entries are not either)
        CC::Submit(CC::Side::Reference, std::move(run.ref_out));
        CC::Submit(CC::Side::Candidate, std::move(run.cand_out));
    } else {
        z.not_submitted.fetch_add(1, std::memory_order_relaxed);
    }
    if (described_all) {
        CC::Count(CC::Pass::DeferredDecal, CC::Counter::ViewsEligible);
        CC::Count(CC::Pass::DeferredDecal, CC::Counter::DrawsNative, issued);
    } else {
        CC::Fallback(CC::Pass::DeferredDecal, "vkb_describe_refused");
    }
    CC::NoteCoverage(CC::Pass::DeferredDecal, 0, decals, described_all, described_all ? issued : 0);
}

/// C8k: the family's report (/render_scene s7_deferred_decals.c8)
nlohmann::json C8S7Report() {
    C8S7State& z = C8S7();
    const auto v = [](const std::atomic<u64>& a) { return a.load(std::memory_order_relaxed); };
    nlohmann::json refusals = nlohmann::json::object(), describe_refusals = nlohmann::json::object(), offsets = nlohmann::json::object();
    for (u32 w = 0; w < z.refusals.size(); ++w) {
        if (const u64 n = v(z.refusals[w]); n != 0) {
            refusals[C8S7Why(static_cast<CG::NativeWhy>(w))] = n;
        }
        if (const u64 n = v(z.describe_refusals[w]); n != 0) {
            describe_refusals[C8S7Why(static_cast<CG::NativeWhy>(w))] = n;
        }
    }
    if (const u64 n = v(z.describe_fixed_null); n != 0) {
        describe_refusals["fixed_state_null"] = n;
    }
    {
        std::scoped_lock lock{z.mutex};
        for (const auto& [at, n] : z.diff_offsets) {
            offsets[fmt::format("{:#x}", at)] = n;
        }
    }
    return {{"passes", v(z.passes)}, {"decals", v(z.decals)}, {"native_draws", v(z.native_draws)}, {"legacy_draws", v(z.legacy_draws)},
            {"submit_failed", v(z.submit_failed)}, {"fixed_state_null", v(z.fixed_null)}, {"refusals", refusals},
            {"adapters", {{"texture_bind", v(z.adapter_binds)}, {"update_subresource", v(z.adapter_updates)}}}, {"owned_blocks", v(z.owned_blocks)},
            {"verify", {{"reference_draws", v(z.ref_draws)}, {"reference_captured", v(z.ref_captured)}, {"described", v(z.described)},
                        {"describe_refused", v(z.describe_refused)}, {"unresolved", v(z.unresolved)}, {"boundary_draws", v(z.boundary_draws)},
                        {"boundary_differs", v(z.boundary_differs)}, {"boundary_diff_offsets", offsets}, {"describe_refusals", describe_refusals},
                        {"instances_not_compared", v(z.not_submitted)}}},
            {"outcheck", {{"seen", v(z.oc_seen)}, {"begun", v(z.oc_begun)}, {"native", v(z.oc_native)}, {"aborted", v(z.oc_aborted)}, {"controls", v(z.oc_controls)}}}};
}
} // namespace

u64 PS4_SYSV_ABI DeferredDecals(GuestHooks::MidContext* c) {
    if (LegacyOn("DeferredDecals")) {
        return 0;
    }
    const u64 view = c->rbx, rd = c->r13, sp = c->rsp;
    const u32 decals = R<u32>(view + 0x6a8);
    if (decals != 0) {
        s7_frames_with.fetch_add(1, std::memory_order_relaxed);
        const u64 env_texture = reinterpret_cast<Call2>(Global(DefaultEnvTexture))(rd, R<u64>(view + 0x290));
        const u64 env = R<u64>(env_texture);
        const u32 targets = R<u32>(env + 0x80);
        if (targets >= 9) {
            return 0; // the engine's assert path (OMSetRenderTargets)
        }
        const u32 first = R<u32>(rd + 0x3ff0);
        if (R<u8>(Global(CubeGuard)) == 0 && reinterpret_cast<s32(PS4_SYSV_ABI*)(u64)>(Global(GuardAcquire))(Global(CubeGuard)) != 0) {
            std::memcpy(reinterpret_cast<void*>(Global(CubeCorners)), reinterpret_cast<const void*>(Global(CubeCornerSource)), 0x80);
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(GuardRelease))(Global(CubeGuard));
        }
        const s32 mapped = reinterpret_cast<MapFn>(Global(0x0247f990))(R<u64>(rd + 0x2d8), R<u64>(rd + 0x3ff8), 0, first != 0 ? 5 : 4, 0, 0, sp + 0x860);
        if (mapped >= 0) {
            const u64 out = R<u64>(sp + 0x860) + 16ull * first;
            if (out != 0) {
                for (u32 k = 0; k < 36; ++k) {
                    const s64 index = R<s32>(Global(CubeIndices) + 4ull * k);
                    std::memcpy(reinterpret_cast<void*>(out + 16ull * k), reinterpret_cast<const void*>(Global(CubeCorners) + 16 * index), 0x10);
                }
                W<u32>(rd + 0x3ff0, R<u32>(rd + 0x3ff0) + 0x24);
            }
        }
        u64 ctx = R<u64>(rd + 0x2d8);
        W<u32>(ctx + 0x4484, targets);
        std::memcpy(reinterpret_cast<void*>(ctx + 0x4488), reinterpret_cast<const void*>(env + 0x50), 8ull * targets);
        std::memset(reinterpret_cast<void*>(ctx + 0x4488 + 8ull * targets), 0, 8ull * (8 - targets));
        W<u8>(ctx + 0x44c8, 1);
        W<u64>(ctx + 0x44d0, R<u64>(R<u64>(rd + 0x3a8) + 0x30));
        W<u8>(ctx + 0x44d8, 1);
        if (R<u64>(ctx + 0x46c8) != R<u64>(rd + 0x3bf8)) {
            W<u64>(ctx + 0x46c8, R<u64>(rd + 0x3bf8));
            W<u8>(ctx + 0x46d8, 1);
        }
        SetRasterizer(rd, 0x3c48, 0x20);
        ctx = R<u64>(rd + 0x2d8);
        W<u64>(ctx + 0xa28, R<u64>(R<u64>(R<u64>(rd + 0x3b0) + 0x50) + 0x48));
        W<u64>(ctx + 0x70, R<u64>(rd + 0x3ff8));
        W<u32>(ctx + 0x170, 0x10);
        W<u32>(ctx + 0x1f0, 0);
        W<u64>(ctx + 0x68, R<u64>(rd + 0x3d68));
        if (R<u32>(ctx + 0x4480) != 4) {
            W<u32>(ctx + 0x4480, 4);
            W<u8>(ctx + 0x447c, R<u8>(ctx + 0x447c) | 1);
        }
        SetShader(ctx, 0x4698, R<u64>(rd + 0x7e8), 1);
        // C8k (TLG_C8_PASSES=deferred_decal): the family's run over this pass
        C8S7Run* c8 = nullptr;
        u32 c8_drawn = 0;
        if (CC::PassOn(CC::Pass::DeferredDecal)) {
            C8S7().passes.fetch_add(1, std::memory_order_relaxed);
            CC::Count(CC::Pass::DeferredDecal, CC::Counter::ViewsAttempted);
            if (!CC::Live()) {
                CC::Fallback(CC::Pass::DeferredDecal, "live_off");
                CC::NoteCoverage(CC::Pass::DeferredDecal, 0, decals, false, 0);
            } else {
                c8 = &t_c8_s7;
                C8S7Begin(*c8, CC::PilotOn(CC::Pass::DeferredDecal) ? 1 : 2, rd, env, targets, first);
                if (c8->role == 2) {
                    const CC::PassIdentity id{.pass = CC::Pass::DeferredDecal, .image = 0, .epoch = 0,
                                              .frame = C8S7().seq.fetch_add(1, std::memory_order_relaxed), .view = 0, .pass_index = 0};
                    c8->ref.id = id, c8->ref_out.id = id, c8->cand_out.id = id;
                    CG::SetReferenceSink(&c8->ref);
                    if (CC::OutcheckOn(CC::Pass::DeferredDecal)) {
                        NativeDraw::FlushPendingMaps(); // (the cube's Map: taken before the targets are saved, as the first draw would take it)
                        C8S7OutcheckBegin(*c8, id);
                    }
                }
            }
        }
        u32 blend = 0xffffffffu, pixel = 0xffffffffu;
        for (u32 i = 0; i < R<u32>(view + 0x6a8); ++i) {
            const u64 decal = R<u64>(R<u64>(view + 0x6a0) + 8ull * i);
            const u64 object = reinterpret_cast<u64(PS4_SYSV_ABI*)(u32)>(Global(DecalObject))(R<u32>(decal));
            if (object == 0 || R<u64>(object + 0x38) == 0) {
                s7_no_textures.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            const u32 mode = R<u32>(object + 0x158);
            const u32 b = mode == 2 ? 3 : (mode == 3 ? 4 : 2);
            if (blend != b) {
                blend = b;
                SetBlend(rd, 0x3ca8 + 8ull * b);
            }
            const u32 ps = (R<u32>(object + 0xd4) & 1) + (b == 2 ? 2 : 0) + 0x40;
            if (pixel != ps) {
                SetShader(R<u64>(rd + 0x2d8), 0x4690, R<u64>(rd + 16ull * ps + 0x8e8), 2);
                pixel = ps;
            }
            std::memcpy(reinterpret_cast<void*>(rd + 0x3590), reinterpret_cast<const void*>(decal + 0xc0), 0x40);
            std::memcpy(reinterpret_cast<void*>(rd + 0x3510), reinterpret_cast<const void*>(decal + 0x40), 0x40);
            std::memcpy(reinterpret_cast<void*>(rd + 0x3550), reinterpret_cast<const void*>(decal + 0x80), 0x40);
            std::memcpy(reinterpret_cast<void*>(rd + 0x35d0), reinterpret_cast<const void*>(decal + 0x100), 0x40);
            std::memcpy(reinterpret_cast<void*>(rd + 0x3610), reinterpret_cast<const void*>(decal + 0x10), 0x10);
            std::memcpy(reinterpret_cast<void*>(rd + 0x3620), reinterpret_cast<const void*>(decal + 0x20), 0x10);
            std::memcpy(reinterpret_cast<void*>(rd + 0x3630), reinterpret_cast<const void*>(decal + 0x30), 0x10);
            const u64 dc = R<u64>(rd + 0x2d8);
            ::Core::NativeDraw::UpdateSubresource(dc, R<u64>(rd + 0x3640), rd + 0x3510); // (C8 JS leaves: UpdateSubresource; the switch off: the virtual as before)
            reinterpret_cast<Call2>(Global(DecalTextures))(R<u64>(rd + 0x2d8), object);
            if (c8 != nullptr) {
                C8S7Bind(*c8, object); // (the bind's stores, for the description; the engine's bind above stays: a counted adapter)
                ++c8_drawn;
            }
            if (c8 == nullptr || !C8S7Draw(*c8, R<u64>(rd + 16ull * pixel + 0x8e8), R<u64>(rd + 0x3ca8 + 8ull * blend))) {
                reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32)>(Global(DrawVertices))(R<u64>(rd + 0x2d8), 0x24, first);
                if (c8 != nullptr) {
                    C8S7After(*c8);
                }
            }
            s7_decals.fetch_add(1, std::memory_order_relaxed);
        }
        std::memset(reinterpret_cast<void*>(R<u64>(rd + 0x2d8) + 0x980), 0, 0x400);
        if (c8 != nullptr) {
            if (c8->role == 2) {
                CG::SetReferenceSink(nullptr);
            }
            C8S7End(*c8, c8_drawn);
        }
    }
    c->r9 = view;
    c->r13 = rd;
    s7_frames.fetch_add(1, std::memory_order_relaxed);
    return Global(DeferredDecalsEnd);
}

namespace {
bool S8VerifyOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_RS_VERIFY"); return e != nullptr && std::string{e}.find("s8") != std::string::npos; }();
    return on;
}
struct Mat4 {
    float m[4][4];
};
Mat4 LoadMat(u64 address) {
    Mat4 r;
    std::memcpy(r.m, reinterpret_cast<const void*>(address), sizeof(r.m));
    return r;
}
/// Row-major float product, each dot product summed in k order (the engine's vmulss / vaddss chains).
Mat4 Mul(const Mat4& a, const Mat4& b) {
    Mat4 r;
    for (int i = 0; i < 4; ++i) {
        for (int j = 0; j < 4; ++j) {
            float acc = a.m[i][0] * b.m[0][j];
            acc = acc + a.m[i][1] * b.m[1][j];
            acc = acc + a.m[i][2] * b.m[2][j];
            acc = acc + a.m[i][3] * b.m[3][j];
            r.m[i][j] = acc;
        }
    }
    return r;
}
Mat4 Identity() {
    Mat4 r{};
    for (int i = 0; i < 4; ++i) {
        r.m[i][i] = 1.0f;
    }
    return r;
}
/// The inverse of a rigid row-vector transform (rotation rows 0-2, translation row 3).
Mat4 RigidInverse(const Mat4& v) {
    Mat4 r = Identity();
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) {
            r.m[i][j] = v.m[j][i];
        }
    }
    for (int j = 0; j < 3; ++j) {
        r.m[3][j] = -((v.m[3][0] * v.m[j][0] + v.m[3][1] * v.m[j][1]) + v.m[3][2] * v.m[j][2]);
    }
    return r;
}
/// The general inverse (in double, rounded), identity when |det| <= 1e-5 (the engine's guard 0x024f1528).
Mat4 GuardedInverse(const Mat4& a) {
    Vec4 rows[4];
    for (int i = 0; i < 4; ++i) {
        rows[i] = {a.m[i][0], a.m[i][1], a.m[i][2], a.m[i][3]};
    }
    Mat4 r;
    if (!Inverse(rows, R<float>(Global(Epsilon)), &r.m[0][0])) {
        return Identity();
    }
    return r;
}

/// The block render device + 0x2e20 (0x350 bytes) into `block`; `cascades` from view + 0xa49.
void BuildCascadeBlock(u64 view, u8* block) {
    const u32 cascades = std::min<u32>(R<u8>(view + 0xa49), 4);
    const Mat4 inverse_projection = GuardedInverse(LoadMat(view + 0x80));
    const Mat4 inverse_view = RigidInverse(LoadMat(view));
    for (u32 i = 0; i < cascades; ++i) {
        const u64 cv = R<u64>(view + 0x7a8 + 8ull * i);
        std::memcpy(block + 0x40 * i, reinterpret_cast<const void*>(cv + 0x40), 0x40);
        const Mat4 c0 = LoadMat(cv), pc = LoadMat(cv + 0x80);
        const Mat4 camera_to_cascade = Mul(Mul(inverse_projection, Mul(inverse_view, c0)), pc);
        std::memcpy(block + 0x100 + 0x40 * i, camera_to_cascade.m, 0x40);
        Vec4 rows[4];
        for (int k = 0; k < 4; ++k) {
            rows[k] = {pc.m[k][0], pc.m[k][1], pc.m[k][2], pc.m[k][3]};
        }
        Mat4 inverse_pc;
        const Mat4 back = Inverse(rows, R<float>(Global(Epsilon)), &inverse_pc.m[0][0]) ? Mul(inverse_pc, RigidInverse(c0)) : Identity();
        std::memcpy(block + 0x250 + 0x40 * i, back.m, 0x40);
    }
    const u64 b = reinterpret_cast<u64>(block);
    std::memcpy(block + 0x200, reinterpret_cast<const void*>(view + 0x9d0), 0x10);
    const float lod = R<float>(view + 0x360);
    W<float>(b + 0x210, lod * R<float>(view + 0x9e0));
    W<float>(b + 0x214, lod * R<float>(view + 0x9e4));
    W<float>(b + 0x218, lod * R<float>(view + 0x9e8));
    W<u32>(b + 0x21c, R<u32>(view + 0x9ec));
    std::memcpy(block + 0x220, reinterpret_cast<const void*>(view + 0x9f0), 0x10);
    const float size = static_cast<float>(R<u32>(R<u64>(Global(0x0689eed8)) + 0x4118));
    W<float>(b + 0x230, size);
    W<float>(b + 0x234, R<float>(Global(ShadowClearDepth)) / size);
    W<u32>(b + 0x238, R<u32>(view + 0x364));
    W<u32>(b + 0x23c, 0);
    W<u32>(b + 0x240, R<u8>(view + 0xa49));
    W<u64>(b + 0x244, 0);
    W<u32>(b + 0x24c, 0);
}

std::atomic<u64> s8_frames{0}, s8v_frames{0}, s8v_words{0}, s8v_exact{0}, s8v_close{0}, s8v_differ{0};
std::atomic<u32> s8v_max_error_e9{0};
thread_local u8 t_s8_ours[0x350];
thread_local bool t_s8_armed = false;

bool S8DumpOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_RS_DUMP"); return e != nullptr && std::string{e}.find("s8") != std::string::npos; }();
    return on;
}
struct S8Dump {
    std::vector<u8> sample;
    bool armed{false};
    u32 written{0};
    u64 seen{0};
};
S8Dump t_s8d;
} // namespace

u64 PS4_SYSV_ABI CascadeConstantsStart(GuestHooks::MidContext* c) {
    if (!LegacyOn("CascadeConstantsStart") && !S8DumpOn()) {
        const u64 view = c->r9, rd = c->r13, sp = c->rsp;
        W<u8>(sp + 0x9b, R<u32>(view + 0x4e0) != 0 || R<u32>(view + 0x720) != 0 ? 1 : 0);
        if (S8VerifyOn()) {
            if (R<u8>(view + 0xa49) != 0) {
                std::memset(t_s8_ours, 0, sizeof(t_s8_ours));
                BuildCascadeBlock(view, t_s8_ours);
                t_s8_armed = true;
            }
            return 0;
        }
        if (R<u8>(view + 0xa49) == 0) {
            std::memset(reinterpret_cast<void*>(rd + 0x3060), 0, 0x10);
        } else {
            BuildCascadeBlock(view, reinterpret_cast<u8*>(rd + 0x2e20));
        }
        W<u64>(sp + 0x3c0, view);
        const u64 ctx = R<u64>(rd + 0x2d8);
        ::Core::NativeDraw::UpdateSubresource(ctx, R<u64>(rd + 0x3170), rd + 0x2e20); // (C8 JS leaves: UpdateSubresource; the switch off: the virtual as before)
        c->r13 = rd;
        s8_frames.fetch_add(1, std::memory_order_relaxed);
        return Global(0x01c5fd06);
    }
    if (!S8DumpOn() || t_s8d.written >= 24) {
        return 0;
    }
    const u64 view = c->r9;
    if (++t_s8d.seen % 97 != 0 || R<u8>(view + 0xa49) == 0) {
        return 0;
    }
    auto& v = t_s8d.sample;
    v.assign(0x10 + 0xc00 + 4 * 0x100 + 0x350, 0);
    W<u32>(reinterpret_cast<u64>(v.data()), R<u8>(view + 0xa49));
    W<u32>(reinterpret_cast<u64>(v.data()) + 4, R<u32>(R<u64>(Global(0x0689eed8)) + 0x4118));
    std::memcpy(v.data() + 0x10, reinterpret_cast<const void*>(view), 0xc00);
    for (u32 i = 0; i < 4 && i < R<u8>(view + 0xa49); ++i) {
        std::memcpy(v.data() + 0x10 + 0xc00 + 0x100 * i, reinterpret_cast<const void*>(R<u64>(view + 0x7a8 + 8ull * i)), 0x100);
    }
    t_s8d.armed = true;
    return 0;
}

u64 PS4_SYSV_ABI CascadeConstantsEnd(GuestHooks::MidContext* c) {
    if (t_s8_armed) {
        t_s8_armed = false;
        const u8* engine = reinterpret_cast<const u8*>(c->r13 + 0x2e20);
        const u32 cascades = std::min<u32>(R<u8>(R<u64>(c->rsp + 0x3c0) + 0xa49), 4);
        s8v_frames.fetch_add(1, std::memory_order_relaxed);
        for (u32 w = 0; w < 0x350; w += 4) {
            const u32 region = w < 0x100 ? w / 0x40 : (w < 0x200 ? (w - 0x100) / 0x40 : (w < 0x250 ? 0 : (w - 0x250) / 0x40));
            if (w < 0x200 || w >= 0x250 ? region >= cascades : false) {
                continue; // matrices of cascades that do not exist: old contents
            }
            s8v_words.fetch_add(1, std::memory_order_relaxed);
            u32 a, b;
            std::memcpy(&a, engine + w, 4);
            std::memcpy(&b, t_s8_ours + w, 4);
            if (a == b) {
                s8v_exact.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            float fa, fb;
            std::memcpy(&fa, &a, 4);
            std::memcpy(&fb, &b, 4);
            const double error = std::fabs(static_cast<double>(fa) - fb) / std::max(1.0, std::fabs(static_cast<double>(fa)));
            u32 e9 = static_cast<u32>(std::min(4.0e9, error * 1e9));
            u32 seen = s8v_max_error_e9.load();
            while (e9 > seen && !s8v_max_error_e9.compare_exchange_weak(seen, e9)) {
            }
            (error <= 1e-5 ? s8v_close : s8v_differ).fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (!t_s8d.armed) {
        return 0;
    }
    t_s8d.armed = false;
    auto& v = t_s8d.sample;
    std::memcpy(v.data() + 0x10 + 0xc00 + 0x400, reinterpret_cast<const void*>(c->r13 + 0x2e20), 0x350);
    if (FILE* f = std::fopen("log/s8_dump.bin", t_s8d.written == 0 ? "wb" : "ab")) {
        std::fwrite(v.data(), 1, v.size(), f);
        std::fclose(f);
        ++t_s8d.written;
    }
    return 0;
}

u64 PS4_SYSV_ABI AsyncLabel(GuestHooks::MidContext* c) {
    CascadeConstantsEnd(c); // S8's verify / study end sits at this address
    if (LegacyOn("AsyncLabel") || !Core::Vkb::On()) {
        return 0; // the PS4 path needs the engine's EOP packet
    }
    const u64 rd = c->r13, sp = c->rsp;
    const u64 async_ctx = R<u64>(sp + 0xd8);
    const u64 wait = R<u64>(R<u64>(async_ctx) + 0xb0);
    const u64 label = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64)>(Global(0x02476350))(R<u64>(R<u64>(Global(0x06b03558)) + 0x10238), 8, 0x40);
    W<u64>(label, 0x11);
    NativeDraw::GraphicsLabelFence(label & 0xfffffffff8ull);
    W<u64>(sp + 0x3c8, rd);
    reinterpret_cast<Call2>(wait)(async_ctx, label);
    c->r13 = async_ctx;
    s9_frames.fetch_add(1, std::memory_order_relaxed);
    return Global(0x01c5fde0);
}

namespace {
using Update7 = void(PS4_SYSV_ABI*)(u64, u64, u32, u64, u64, u32, u32);
/// The draw context's UpdateSubresource (virtual + 0xd0) of a whole buffer from `source`.
void UpdateBuffer(u64 ctx, u64 buffer, u64 source) {
    ::Core::NativeDraw::UpdateSubresource(ctx, buffer, source); // (C8 JS leaves: UpdateSubresource; the switch off: the virtual as before)
}
u64 Virtual(u64 object, u64 offset) {
    return R<u64>(R<u64>(object) + offset);
}
/// An engine growable array {ptr, u32 count, u32 capacity, u32 allocator id} of 8-byte items: append `value` with the engine's growth (count + count / 2 + 1, the step at
/// most 0x80000, at most 0x1fffffff items) through its allocator table 0x069ac2c0 (virtual + 0x20 alloc, + 0x28 realloc; a block's allocator id at block - 0x10 >> 16).
void EngineArrayPush(u64 array, u64 value) {
    const u32 count = R<u32>(array + 8), capacity = R<u32>(array + 0xc);
    const u32 wanted = count + 1;
    W<u32>(array + 8, wanted);
    u64 items = R<u64>(array);
    if (wanted > capacity) {
        u32 step = (wanted >> 1) + 1;
        step = step >= 0x80000 ? 0x80000 : step;
        u32 grown = step + wanted;
        grown = grown >= 0x1fffffff ? 0x1fffffff : grown;
        W<u32>(array + 0xc, grown);
        if (items == 0) {
            const u64 allocator = R<u64>(Global(0x069ac2c0) + 8ull * R<u32>(array + 0x10));
            items = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u32)>(Virtual(allocator, 0x20))(allocator, static_cast<u64>(grown) << 3, 8, 1);
        } else {
            const u32 header = R<u32>(items - 0x10);
            const u64 allocator = (header & 0xff) == 10 ? R<u64>(Global(0x069ac2c0) + 8ull * (header >> 16)) : 0;
            items = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u32)>(Virtual(allocator, 0x28))(allocator, items, static_cast<u64>(grown) << 3, 8, 1);
        }
        W<u64>(array, items);
    }
    W<u64>(items + 8ull * count, value);
}
} // namespace

u64 PS4_SYSV_ABI ParticleSetup(GuestHooks::MidContext* c) {
    if (LegacyOn("ParticleSetup")) {
        return 0;
    }
    const u64 sp = c->rsp, async_ctx = c->r13;
    const u64 frame = R<u64>(sp + 0xc8), rd = R<u64>(sp + 0x3c8), view = R<u64>(sp + 0x3c0);
    if (R<u64>(view + 0x298) == 0) {
        return 0; // the engine reads the camera object without a check
    }
    const auto skip = [&] {
        c->r13 = async_ctx;
        s10a_frames.fetch_add(1, std::memory_order_relaxed);
        return Global(0x01c60c79);
    };
    const bool no_sim = t_extra_image && Core::TestDelay::ExtraS10() == 2; // extra frames: the uploads and bindings, no simulation step
    if (t_extra_image && Core::TestDelay::ExtraS10() == 0) { // decoupling stage 1: the particles are simulated once a tick (by its first image)
        c_s10_extra_skipped.fetch_add(1, std::memory_order_relaxed);
        return skip();
    }
    const u64 buffers = R<u64>(frame + 0x29de8);
    if (buffers == 0) {
        return skip();
    }
    u64 texture = R<u64>(buffers + 0x38);
    if (texture == 0) {
        texture = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64)>(Global(0x024bd918))(0x28);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(0x01c80b60))(texture);
        W<u64>(texture, Global(0x026e6e48));
        W<u64>(texture + 0x20, 0);
        reinterpret_cast<Call2>(Global(0x01c45ba0))(texture, buffers);
        W<u64>(buffers + 0x38, texture);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u32)>(Global(0x01c45fb0))(texture, R<u64>(rd + 0x2d8), buffers, 0);
    }
    u64 index = 0;
    const u64 index_buffer = R<u64>(frame + 0x31ed0);
    if (index_buffer != 0) {
        index = R<u64>(index_buffer + 0x38);
        if (index == 0) {
            index = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64)>(Global(0x024bd918))(0x48);
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(0x01c80b60))(index);
            W<u64>(index, Global(0x026e6e28));
            std::memset(reinterpret_cast<void*>(index + 0x20), 0, 0x20);
            W<u32>(index + 0x40, 0);
            if (reinterpret_cast<s32(PS4_SYSV_ABI*)(u64, u64, u32, u32, u32, u32)>(Global(0x01c45170))(index, index_buffer, 8, 1, 0, 0) == 0) {
                reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Virtual(index, 8))(index);
                index = 0;
            } else {
                W<u64>(index_buffer + 0x38, index);
            }
        }
    }
    if (texture == 0) {
        return skip();
    }
    const u64 work = R<u64>(texture + 0x20);
    if (R<u64>(work + 0x50) != 0) {
        return skip();
    }
    const u64 none = R<u64>(R<u64>(Global(EngineCore)) + 0x38) + 0x20;
    const auto entry = [&](u32 k) {
        const u64 e = R<u64>(R<u64>(work + 0x60) + 8ull * k);
        return R<u64>((e != R<u64>(none) ? e : 0) + 0x38);
    };
    for (u32 k = 5; k <= 9; ++k) {
        W<u64>(sp + 0x860 + 8ull * (k - 5), R<u64>(entry(k) + 0x30));
    }
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, u64, u64)>(Virtual(async_ctx, 0x48))(async_ctx, 0, 5, sp + 0x860, 0);
    for (u32 k = 0; k < 5; ++k) {
        W<u64>(sp + 0x7c0 + 8ull * k, R<u64>(entry(k) + 0x28));
    }
    W<u64>(sp + 0x7e8, index != 0 ? R<u64>(index + 0x28) : 0);
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, u64)>(Virtual(async_ctx, 0x40))(async_ctx, 0, 6, sp + 0x7c0);
    W<u64>(sp + 0x888, R<u64>(R<u64>(R<u64>(work + 0x48) + 0x38) + 0x30));
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, u64, u64)>(Virtual(async_ctx, 0x48))(async_ctx, 0, 6, sp + 0x860, 0);
    const auto bind_globals = [&] {
        W<u64>(sp + 0x820, R<u64>(rd + 0x3980));
        W<u64>(sp + 0x828, R<u64>(rd + 0x3b80));
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, u64)>(Virtual(async_ctx, 0x28))(async_ctx, 0xc, 2, sp + 0x820);
    };
    if (R<s32>(view + 0xa4c) == -1) {
        if (const u32 count = R<u32>(frame + 0x29df8); count != 0) {
            bind_globals();
            W<u32>(rd + 0x3b30, count);
            W<u64>(rd + 0x3b34, 0);
            W<u32>(rd + 0x3b3c, 0);
            UpdateBuffer(async_ctx, R<u64>(rd + 0x3b80), rd + 0x3990);
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u32)>(Virtual(async_ctx, 0x38))(async_ctx, R<u64>(R<u64>(Global(0x0689eed8)) + 0x1838), 0, 0);
            if (!no_sim) {
                reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, u32)>(Virtual(async_ctx, 0x58))(async_ctx, (count + 0x3f) >> 6, 1, 1);
            }
            s10a_simulations.fetch_add(1, std::memory_order_relaxed);
        }
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Virtual(async_ctx, 0x78))(async_ctx);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u32)>(Virtual(async_ctx, 0x38))(async_ctx, 0, 0, 0);
    }
    {
        const u64 camera = R<u64>(view + 0x298);
        if (R<u32>(camera + 8) != 0xdeadc0deu) {
            std::atomic_ref<u32>(*reinterpret_cast<u32*>(camera + 8)).fetch_add(1);
        }
        const float near_plane = R<float>(camera + 0x1f8), far_plane = R<float>(camera + 0x1fc);
        for (u32 row = 0; row < 3; ++row) {
            W<u64>(rd + 0x39f0 + 0x10 * row, R<u64>(camera + 0x10 + 0x10 * row));
            W<u32>(rd + 0x39f8 + 0x10 * row, R<u32>(camera + 0x18 + 0x10 * row));
            W<u32>(rd + 0x39fc + 0x10 * row, 0x3f800000);
        }
        W<float>(rd + 0x3a20, near_plane);
        W<float>(rd + 0x3a24, far_plane);
        W<float>(rd + 0x3a28, R<float>(Global(ShadowClearDepth)) / near_plane);
        W<float>(rd + 0x3a2c, (near_plane - far_plane) / (far_plane * near_plane));
        std::memcpy(reinterpret_cast<void*>(rd + 0x3b40), reinterpret_cast<const void*>(view + 0x210), 0x40);
        ReleaseRef32(camera);
    }
    bind_globals();
    const u64 groups = R<u64>(frame + 0x29df0);
    W<u64>(sp + 0x3b0, groups);
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(0x019efc40))(groups);
    for (u32 i = 0; i < R<u32>(groups + 8); ++i) {
        const u64 emitter = R<u64>(R<u64>(R<u64>(groups) + 0x18ull * i) + 0x5b0);
        if (R<s32>(view + 0xa4c) != -1) {
            W<u32>(emitter + 0x84, 0);
        }
        const u32 indices = index_buffer != 0 ? R<u32>(index_buffer + 0x48) : 0;
        UpdateBuffer(async_ctx, R<u64>(emitter + 0x70), emitter + 0x10);
        W<u32>(emitter + 0x200, 0);
        UpdateBuffer(async_ctx, R<u64>(emitter + 0x110), emitter + 0x80);
        W<u32>(emitter + 0x204, 0);
        if ((R<u32>(emitter + 8) & 1) != 0) {
            W<float>(emitter + 0x13c, static_cast<float>(indices));
            UpdateBuffer(async_ctx, R<u64>(emitter + 0x150), emitter + 0x120);
            W<u32>(emitter + 0x208, 0);
        }
        if ((R<u32>(emitter + 8) & 8) != 0) {
            UpdateBuffer(async_ctx, R<u64>(emitter + 0x1b0), emitter + 0x160);
            W<u32>(emitter + 0x20c, 0);
        }
        if ((R<u32>(emitter + 8) & 0x10) != 0) {
            UpdateBuffer(async_ctx, R<u64>(emitter + 0x1f0), emitter + 0x1c0);
            W<u32>(emitter + 0x20c, 0); // the engine's word (not + 0x210)
        }
        s10a_emitters.fetch_add(1, std::memory_order_relaxed);
    }
    // the simulation of each group with particles, its compute shader from the variant cache (render device globals + 0x1990, keyed by the emitter flags)
    for (u32 i = 0; i < R<u32>(groups + 8); ++i) {
        const u64 slot = R<u64>(groups) + 0x18ull * i;
        const s32 count = R<s32>(slot + 8);
        if (static_cast<u32>(count + 1) < 2) {
            continue;
        }
        const u64 group = R<u64>(slot), emitter = R<u64>(group + 0x5b0);
        const u32 alive = R<u32>(R<u32>(group + 0x2c4) != 0 ? group + 0x2c0 : group + 0x2b4);
        const float radius = R<float>(group + 0xa4);
        W<u32>(rd + 0x3a40, R<u32>(group + 0x2c8));
        W<float>(rd + 0x3a44, static_cast<float>(alive));
        W<float>(rd + 0x3a48, radius * radius);
        W<u32>(rd + 0x3a4c, R<u32>(group + 0x5bc));
        std::memcpy(reinterpret_cast<void*>(rd + 0x3a50), reinterpret_cast<const void*>(group + 0x540), 0x10);
        W<u32>(rd + 0x3a60, R<u32>(group + 0x5c0));
        W<u32>(rd + 0x3a64, R<u32>(group + 0x5c4));
        W<u64>(rd + 0x3a68, 0);
        std::memcpy(reinterpret_cast<void*>(rd + 0x3a90), reinterpret_cast<const void*>(group + 0x2d0), 0x40);
        W<s32>(rd + 0x3b30, count);
        W<u32>(rd + 0x3b34, alive);
        W<u32>(rd + 0x3b38, R<u32>(slot + 0xc));
        W<u32>(rd + 0x3b3c, 0);
        UpdateBuffer(async_ctx, R<u64>(rd + 0x3b80), rd + 0x3990);
        std::memset(reinterpret_cast<void*>(sp + 0x820), 0, 0x20);
        W<u64>(sp + 0x820, R<u64>(emitter + 0x70));
        W<u64>(sp + 0x828, R<u64>(emitter + 0x110));
        W<u64>(sp + 0x830, R<u64>(emitter + 0x150));
        if ((R<u32>(emitter + 8) & 8) != 0) {
            W<u64>(sp + 0x838, R<u64>(emitter + 0x1b0));
        } else if ((R<u32>(emitter + 8) & 0x10) != 0) {
            W<u64>(sp + 0x838, R<u64>(emitter + 0x1f0));
        }
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, u64)>(Virtual(async_ctx, 0x28))(async_ctx, 1, 4, sp + 0x820);
        const u32 flags = R<u32>(emitter + 8);
        W<u64>(sp + 0x840, Global(0x01c90b70));
        W<u32>(sp + 0x848, flags);
        W<u32>(sp + 0x84c, 0);
        const u64 globals = R<u64>(Global(0x0689eed8));
        const auto default_shader = [&] { return R<u64>(globals + 0x1008 + 0x10ull * R<u32>(globals + 0x19a8)); };
        u64 shader = 0;
        bool found = false;
        for (u32 k = 0; k < R<u32>(globals + 0x1998); ++k) {
            const u64 cached = R<u64>(R<u64>(globals + 0x1990) + 8ull * k);
            if (R<u32>(cached + 0x40) == flags) {
                shader = R<u32>(cached + 0x30) == 0 ? R<u64>(cached + 0x28) : default_shader();
                found = true;
                break;
            }
        }
        if (!found) {
            const u64 entry = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64)>(Global(0x024bd918))(0x48);
            std::memset(reinterpret_cast<void*>(entry), 0, 0x48);
            W<u64>(entry + 0x38, Global(0x01c905d0));
            const s32 queued = reinterpret_cast<s32(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Global(0x01c8fa50))(R<u64>(globals + 0x1980), R<u64>(globals + 0x1988),
                                                                                                         sp + 0x840, entry);
            if (queued == 0) {
                for (const u64 field : {u64{0x28}, u64{0x18}, u64{0x08}}) {
                    const u64 object = R<u64>(entry + field);
                    if (object == 0) {
                        continue;
                    }
                    if (std::atomic_ref<u64>(*reinterpret_cast<u64*>(object + 8)).fetch_sub(1) == 1) {
                        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Virtual(object, 0x10))(object);
                    }
                    if (field != 0x08) {
                        W<u64>(entry + field, 0);
                    }
                }
                reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(0x024bd8a8))(entry);
                shader = default_shader();
            } else {
                W<u32>(entry + 0x30, 0);
                std::memcpy(reinterpret_cast<void*>(entry + 0x38), reinterpret_cast<const void*>(sp + 0x840), 0x10);
                EngineArrayPush(globals + 0x1990, entry);
                shader = R<u64>(entry + 0x28);
            }
        }
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u32)>(Virtual(async_ctx, 0x38))(async_ctx, shader, 0, 0);
        if (!no_sim) {
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, u32)>(Virtual(async_ctx, 0x58))(async_ctx, static_cast<u32>(count + 0x3f) >> 6, 1, 1);
        }
        std::memset(reinterpret_cast<void*>(sp + 0x820), 0, 0x20);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, u64)>(Virtual(async_ctx, 0x28))(async_ctx, 1, 4, sp + 0x820);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u32)>(Virtual(async_ctx, 0x38))(async_ctx, 0, 0, 0);
        s10_group_dispatches.fetch_add(1, std::memory_order_relaxed);
    }
    {
        u32 expected = 1;
        std::atomic_ref<u32>(*reinterpret_cast<u32*>(groups + 0x14)).compare_exchange_strong(expected, 0); // the list's lock
    }
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Virtual(async_ctx, 0x78))(async_ctx);
    std::memset(reinterpret_cast<void*>(sp + 0x860), 0, 0x40);
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, u64, u64)>(Virtual(async_ctx, 0x48))(async_ctx, 0, 6, sp + 0x860, 0);
    std::memset(reinterpret_cast<void*>(sp + 0x7c0), 0, 0x40);
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, u64)>(Virtual(async_ctx, 0x40))(async_ctx, 0, 6, sp + 0x7c0);
    c->r13 = async_ctx;
    s10a_frames.fetch_add(1, std::memory_order_relaxed);
    return Global(0x01c60c79);
}

u64 PS4_SYSV_ABI ShadowMasks(GuestHooks::MidContext* c) {
    if (LegacyOn("ShadowMasks")) {
        return 0;
    }
    const u64 sp = c->rsp, async_ctx = c->r13;
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Virtual(async_ctx, 0x78))(async_ctx);
    W<u64>(sp + 0xd8, async_ctx);
    const u64 rd = R<u64>(sp + 0x3c8), view = R<u64>(sp + 0x3c0);
    reinterpret_cast<Call2>(Global(EnvFinish))(R<u64>(rd + 0x3a8), R<u64>(rd + 0x2d8));
    const u64 previous = R<u64>(rd + 0x3a8);
    const u64 depth = R<u64>(previous + 0x48), depth_view = R<u64>(R<u64>(previous + 0x50) + 0x48);
    const u64 env_texture = reinterpret_cast<Call2>(Global(DefaultEnvTexture))(rd, R<u64>(view + 0x290));
    if (R<u64>(rd + 0x8930) != 0) {
        const float bias = R<u32>(Global(ProFrameParity)) != 0 ? R<float>(Global(0x024f1530)) : R<float>(Global(0x024f152c));
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float)>(Global(ProLodBias))(R<u64>(rd + 0x2d8), bias);
    }
    std::memset(reinterpret_cast<void*>(sp + 0x860), 0, 0x10); // the clear color: zero, as the engine writes it right before
    const bool graph=Core::LightingOwn::GraphOn() && !Core::GeometryCapture::On();
    const bool native=graph && Core::LightingOwn::BeginMask(rd,view,env_texture,depth,depth_view);
    if (!native) Clear(rd, R<u64>(R<u64>(env_texture + 0x20) + 0x50), sp + 0x860);
    const u64 mask = R<u64>(env_texture + 0x20);
    if (Core::GeometryCapture::On()) [[unlikely]] {
        Core::Vkb::Graphics::FlushBatch();
        Core::GeometryCapture::MaskBoundary(view, depth ? R<u64>(depth + 0x10) : 0, true);
        const auto target=R<u64>(mask+0x50);
        Core::GeometryCapture::MaskStep(view,target?R<u64>(target+0x10):0,depth?R<u64>(depth+0x10):0,~0u,false);
    }
    if (R<u8>(view + 0xa49) != 0) {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(Global(0x01c6eaa0))(rd, mask, depth, depth_view, view); // 5 arguments: r8 = the view (the engine loads it right before)
    }
    if (!native) for (u32 i = 0; i < R<u32>(rd + 0x4400); ++i) {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64, u32, u32)>(Global(0x01c6ed40))(rd, view, mask, depth, depth_view, R<u32>(rd + 0x43f0 + 4ull * i), 0);
        s11_spot_boxes.fetch_add(1, std::memory_order_relaxed);
    }
    if (graph) Core::LightingOwn::EndMask();
    if (Core::GeometryCapture::On()) [[unlikely]] {
        Core::Vkb::Graphics::FlushBatch();
        const u64 target = R<u64>(mask + 0x50);
        Core::GeometryCapture::MaskBoundary(view, target ? R<u64>(target + 0x10) : 0, false);
    }
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(ProOff))(rd);
    {
        const u64 ctx = R<u64>(rd + 0x2d8);
        std::memset(reinterpret_cast<void*>(ctx + 0x4484), 0, 0x44);
        W<u8>(ctx + 0x44c8, 1);
        W<u64>(ctx + 0x44d0, 0);
        W<u8>(ctx + 0x44d8, 1);
    }
    c->rcx = view;
    c->r13 = rd;
    c->r14 = depth; // the engine's registers at 0x01c60de3 (read there when the engine runs the stages after this one)
    c->r15 = mask;
    c->rbx = R<u32>(rd + 0x4400);
    s11_frames.fetch_add(1, std::memory_order_relaxed);
    return Global(0x01c60de3);
}

namespace {
u64 GpuView(u64 rd, u64 texture) {
    const u64 gpu = reinterpret_cast<Call2>(Global(GetGpuTexture))(rd, texture);
    return gpu != 0 ? R<u64>(gpu + 0x48) : 0;
}
float ClampCloudScale(float x) {
    const float low = R<float>(Global(0x024f1534)), one = R<float>(Global(ShadowClearDepth));
    if (low > x) {
        return low;
    }
    return one > x ? x : one;
}
void Atmosphere(u64 rd, u64 view, u64 sp) {
    const u64 scene = R<u64>(view + 0x448);
    const u64 S = R<u64>(scene + 0x2b8), E = R<u64>(scene + 0x2b0);
    const u64 env_texture = reinterpret_cast<Call2>(Global(DefaultEnvTexture))(rd, R<u64>(view + 0x290));
    const u64 env = R<u64>(env_texture), env2 = R<u64>(env_texture + 8);
    W<u32>(sp + 0x860, 0x3f800000);
    const float scale = ClampCloudScale(R<float>(S + 0x12c));
    const s64 w = static_cast<s64>(scale * static_cast<float>(R<u32>(env2 + 0x84)));
    const s64 h = static_cast<s64>(scale * static_cast<float>(R<u32>(env2 + 0x88)));
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, s64, s64, u32)>(Global(0x01c7fc90))(rd, w, h, R<u32>(R<u64>(env + 0x20) + 0x3c));
    s12_atmosphere.fetch_add(1, std::memory_order_relaxed);
    if (R<u64>(rd + 0x4040) == 0 || R<u64>(rd + 0x4050) == 0) {
        return;
    }
    {
        const u64 ctx = R<u64>(rd + 0x2d8);
        W<u32>(ctx + 0x4484, 1);
        W<u64>(ctx + 0x4488, R<u64>(R<u64>(rd + 0x4050) + 0x60));
        std::memset(reinterpret_cast<void*>(ctx + 0x4490), 0, 0x38);
        W<u8>(ctx + 0x44c8, 1);
        W<u64>(ctx + 0x44d0, 0);
        W<u8>(ctx + 0x44d8, 1);
        const u64 target = R<u64>(rd + 0x4050);
        W<u32>(ctx + 0x44e8, 1);
        W<u32>(ctx + 0x44ec, 0);
        W<u32>(ctx + 0x44f0, 0);
        W<float>(ctx + 0x44f4, static_cast<float>(R<u32>(target + 0x2c)));
        W<float>(ctx + 0x44f8, static_cast<float>(R<u32>(target + 0x30)));
        W<u32>(ctx + 0x44fc, 0);
        W<u32>(ctx + 0x4500, 0x3f800000);
        W<u8>(ctx + 0x466c, 1);
    }
    BuildAtmosphereBlock(view, reinterpret_cast<u8*>(rd + 0x3810));
    {
        const u64 ctx = R<u64>(rd + 0x2d8);
        UpdateBuffer(ctx, R<u64>(rd + 0x38d0), rd + 0x3810);
        W<u64>(ctx + 0x2e0, R<u64>(rd + 0x38d0));
        W<u64>(ctx + 0x360, R<u64>(rd + 0x38d0));
    }
    SetDefaultDepthStencil(rd);
    SetBlend(rd, 0x3ca8);
    SetRasterizer(rd, 0x3c40, 0);
    u64 ctx = R<u64>(rd + 0x2d8);
    W<u64>(ctx + 0x68, R<u64>(rd + 0x3d90));
    if (R<u32>(ctx + 0x4480) != 4) {
        W<u32>(ctx + 0x4480, 4);
        W<u8>(ctx + 0x447c, R<u8>(ctx + 0x447c) | 1);
    }
    SetShader(ctx, 0x4698, R<u64>(rd + 0x818), 1);
    SetShader(ctx, 0x4690, R<u64>(rd + 0xd68), 2);
    u64 views[11];
    for (u32 k = 0; k < 6; ++k) {
        views[k] = GpuView(rd, R<u64>(S + 0x28 + 8ull * k));
    }
    views[6] = GpuView(rd, R<u64>(E + 0x140));
    views[7] = GpuView(rd, R<u64>(E + 0x148));
    views[8] = GpuView(rd, R<u64>(S + 0x58));
    views[9] = GpuView(rd, R<u64>(S + 0x60));
    ctx = R<u64>(rd + 0x2d8);
    for (u32 k = 0; k < 10; ++k) {
        W<u64>(ctx + 0x988 + 8ull * k, views[k]);
    }
    // the cloud dome
    u64 dome_texture = 0;
    if (const u64 dome = R<u64>(rd + 0x4048); dome != 0) {
        dome_texture = R<u64>(dome + 0x38);
        if (dome_texture == 0) {
            dome_texture = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64)>(Global(0x024bd918))(0x28);
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(0x01c80b60))(dome_texture);
            W<u64>(dome_texture, Global(0x026e6e48));
            W<u64>(dome_texture + 0x20, 0);
            reinterpret_cast<Call2>(Global(0x01c45ba0))(dome_texture, dome);
            W<u64>(dome + 0x38, dome_texture);
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u32)>(Global(0x01c45fb0))(dome_texture, R<u64>(rd + 0x2d8), dome, 0);
        }
    }
    if (dome_texture != 0) {
        const u64 work = R<u64>(dome_texture + 0x20);
        const u64 vertex_view = R<u64>(R<u64>(work + 0x48) + 0x38);
        const u64 index_object = R<u64>(work + 0x50);
        const u64 index_view = index_object != 0 ? R<u64>(index_object + 0x38) : 0;
        ctx = R<u64>(rd + 0x2d8);
        W<u64>(ctx + 0x70, R<u64>(vertex_view + 0x20));
        W<u32>(ctx + 0x170, R<u32>(vertex_view + 0x40));
        W<u32>(ctx + 0x1f0, 0);
        W<u64>(ctx + 0x58, index_view != 0 ? R<u64>(index_view + 0x20) : 0);
        W<u64>(ctx + 0x60, 0x39);
        const u64 none = R<u64>(R<u64>(R<u64>(Global(EngineCore)) + 0x38) + 0x20);
        const u64 e = R<u64>(R<u64>(work + 0x60) + 0x30);
        W<u64>(R<u64>(rd + 0x2d8) + 0x580, R<u64>(R<u64>((e != none ? e : 0) + 0x38) + 0x28));
        SetBlend(rd, 0x3cb0);
        const u64 mesh = R<u64>(R<u64>(rd + 0x4048) + 0x50);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, u32, u32)>(Global(0x0248e080))(R<u64>(rd + 0x2d8), static_cast<u32>(static_cast<u64>(R<u32>(mesh + 0x58)) / R<u32>(mesh + 0x44)), 0, 0, 1);
        W<u64>(R<u64>(rd + 0x2d8) + 0x580, 0);
    }
    // the composite
    ctx = R<u64>(rd + 0x2d8);
    W<u32>(ctx + 0x44e8, 1);
    W<u32>(ctx + 0x44ec, 0);
    W<u32>(ctx + 0x44f0, 0);
    W<float>(ctx + 0x44f4, static_cast<float>(R<u32>(env2 + 0x84)));
    W<float>(ctx + 0x44f8, static_cast<float>(R<u32>(env2 + 0x88)));
    W<u32>(ctx + 0x44fc, 0);
    W<u32>(ctx + 0x4500, 0x3f800000);
    W<u8>(ctx + 0x466c, 1);
    W<u64>(R<u64>(rd + 0x2d8) + 0x68, 0);
    ctx = R<u64>(rd + 0x2d8);
    W<u32>(ctx + 0x4484, 3);
    W<u64>(ctx + 0x4488, R<u64>(env2 + 0x50));
    W<u64>(ctx + 0x4490, R<u64>(env + 0x50));
    W<u64>(ctx + 0x4498, R<u64>(R<u64>(rd + 0x8920 + 8ull * R<u32>(rd + 0x8918)) + 0x60));
    std::memset(reinterpret_cast<void*>(ctx + 0x44a0), 0, 0x28);
    W<u8>(ctx + 0x44c8, 1);
    W<u64>(ctx + 0x44d0, R<u64>(R<u64>(rd + 0x3a8) + 0x30));
    W<u8>(ctx + 0x44d8, 1);
    SetRasterizer(rd, 0x3c40, 0);
    SetBlend(rd, 0x3ca8);
    ctx = R<u64>(rd + 0x2d8);
    SetShader(ctx, 0x4698, R<u64>(rd + 0x808), 1);
    SetShader(ctx, 0x4690, R<u64>(rd + 0xd58), 2);
    W<u64>(ctx + 0x980, R<u64>(R<u64>(rd + 0x4050) + 0x48));
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(ProOn))(rd);
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32)>(Global(DrawVertices))(R<u64>(rd + 0x2d8), 3, 0);
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(ProOff))(rd);
    std::memset(reinterpret_cast<void*>(R<u64>(rd + 0x2d8) + 0x980), 0, 0x400);
    s12_clouds.fetch_add(1, std::memory_order_relaxed);
}
} // namespace

u64 PS4_SYSV_ABI SkyEnd(GuestHooks::MidContext* c) {
    if (!t_s12_armed) {
        return 0;
    }
    t_s12_armed = false;
    const u8* engine = reinterpret_cast<const u8*>(c->rbx + 0x3810);
    s12v_frames.fetch_add(1, std::memory_order_relaxed);
    for (u32 w = 0; w < 0xc0; w += 4) {
        if (std::memcmp(engine + w, t_s12_ours + w, 4) == 0) {
            s12v_exact.fetch_add(1, std::memory_order_relaxed);
        } else {
            s12v_differ.fetch_add(1, std::memory_order_relaxed);
            u32 expected = 0xffffffffu;
            static std::atomic<u32> logged{0};
            if (logged.fetch_add(1) < 12) {
                u32 a, b;
                std::memcpy(&a, engine + w, 4);
                std::memcpy(&b, t_s12_ours + w, 4);
                LOG_WARNING(Render, "S12 verify: frame {} + {:#x}: engine {:#x}, ours {:#x}", s12v_frames.load(), w, a, b);
            }
            if (s12v_first_offset.compare_exchange_strong(expected, w)) {
                u32 a, b;
                std::memcpy(&a, engine + w, 4);
                std::memcpy(&b, t_s12_ours + w, 4);
                LOG_WARNING(Render, "S12 verify: atmosphere block + {:#x}: engine {:#x}, ours {:#x}", w, a, b);
            }
        }
    }
    return 0;
}

u64 PS4_SYSV_ABI Sky(GuestHooks::MidContext* c) {
    if (LegacyOn("Sky")) {
        return 0;
    }
    const u64 view = c->rcx, rd = c->r13, sp = c->rsp;
    if (R<u64>(view + 0x410) == 0) {
        std::memcpy(reinterpret_cast<void*>(sp + 0x4f0), reinterpret_cast<const void*>(Global(0x02523960)), 0x10);
        reinterpret_cast<ClearRtvFn>(Global(ClearRtv))(R<u64>(rd + 0x2d8), R<u64>(R<u64>(sp + 0xb8) + 0x50), sp + 0x4f0);
        s12_no_sky.fetch_add(1, std::memory_order_relaxed);
    } else {
        if (R<u32>(R<u64>(R<u64>(view + 0x448) + 0x2b8) + 0xd0) != 0) {
            if (S12VerifyOn()) {
                BuildAtmosphereBlock(view, t_s12_ours);
                t_s12_armed = R<u64>(rd + 0x4040) != 0 && R<u64>(rd + 0x4050) != 0; // the engine writes the block only with the cloud targets
                s12_atmosphere_engine.fetch_add(1, std::memory_order_relaxed);
                return 0;
            }
            Atmosphere(rd, view, sp);
            c->r9 = view;
            c->rbx = rd;
            s12_frames.fetch_add(1, std::memory_order_relaxed);
            return Global(0x01c61ebb);
        }
        const u64 env_texture = reinterpret_cast<Call2>(Global(DefaultEnvTexture))(rd, R<u64>(view + 0x290));
        const u64 env = R<u64>(env_texture), env2 = R<u64>(env_texture + 8);
        {
            const u64 ctx = R<u64>(rd + 0x2d8);
            W<u32>(ctx + 0x4484, 3);
            W<u64>(ctx + 0x4488, R<u64>(env2 + 0x50));
            W<u64>(ctx + 0x4490, R<u64>(env + 0x50));
            W<u64>(ctx + 0x4498, R<u64>(R<u64>(rd + 0x8920 + 8ull * R<u32>(rd + 0x8918)) + 0x60));
            std::memset(reinterpret_cast<void*>(ctx + 0x44a0), 0, 0x28);
            W<u8>(ctx + 0x44c8, 1);
            W<u64>(ctx + 0x44d0, R<u64>(R<u64>(rd + 0x3a8) + 0x30));
            W<u8>(ctx + 0x44d8, 1);
        }
        if (const u64 sky = R<u64>(view + 0x410); sky != 0) {
            const bool small = R<u32>(sky + 0x4c) == 3;
            const u32 indices = small ? 0x24 : 0x8e8;
            const u64 vertices = R<u64>(rd + (small ? 0x4020 : 0x4030)), index_buffer = R<u64>(rd + (small ? 0x4028 : 0x4038));
            const u64 vs = R<u64>(rd + (small ? 0x7f8 : 0x828)), ps = R<u64>(rd + (small ? 0xd48 : 0xd78));
            SetDefaultDepthStencil(rd);
            SetBlend(rd, 0x3ca8);
            SetRasterizer(rd, 0x3c40, 0);
            u64 ctx = R<u64>(rd + 0x2d8);
            W<u64>(ctx + 0x70, vertices);
            W<u32>(ctx + 0x170, 0x10);
            W<u32>(ctx + 0x1f0, 0);
            W<u64>(ctx + 0x58, index_buffer);
            W<u64>(ctx + 0x60, 0x39);
            W<u64>(ctx + 0x68, R<u64>(rd + 0x3d68));
            if (R<u32>(ctx + 0x4480) != 4) {
                W<u32>(ctx + 0x4480, 4);
                W<u8>(ctx + 0x447c, R<u8>(ctx + 0x447c) | 1);
            }
            SetShader(ctx, 0x4698, vs, 1);
            SetShader(ctx, 0x4690, ps, 2);
            const u64 gpu = reinterpret_cast<Call2>(Global(GetGpuTexture))(rd, sky);
            W<u64>(R<u64>(rd + 0x2d8) + 0x980, gpu != 0 ? R<u64>(gpu + 0x48) : 0);
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(ProOn))(rd);
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, u32, u32)>(Global(0x0248e080))(R<u64>(rd + 0x2d8), indices, 0, 0, 1);
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(ProOff))(rd);
            s12_mesh.fetch_add(1, std::memory_order_relaxed);
        }
    }
    c->r9 = view;
    c->rbx = rd;
    s12_frames.fetch_add(1, std::memory_order_relaxed);
    return Global(0x01c61ebb);
}

namespace {
/// DrawZPass with a pass record at rsp + 0x860: bytes + 0x0d and + 0x14 as given, mode 3.
void ZPassRecord(u64 rd, u64 sp, u64 list, u8 b0d, u8 b14) {
    const u64 pass = sp + 0x860;
    W<u64>(pass + 0x00, list);
    W<u32>(pass + 0x08, 0);
    W<u8>(pass + 0x0c, 0);
    W<u8>(pass + 0x0d, b0d);
    W<u32>(pass + 0x10, 0);
    W<u8>(pass + 0x14, b14);
    W<u32>(pass + 0x18, 0);
    W<u8>(pass + 0x1c, 0);
    W<u8>(pass + 0x1d, 0);
    W<u32>(pass + 0x20, 3);
    W<u64>(pass + 0x28, 0);
    reinterpret_cast<Call2>(Global(DrawZPass))(rd, pass);
}
void UnbindTargets(u64 rd, u64 depth) {
    const u64 ctx = R<u64>(rd + 0x2d8);
    std::memset(reinterpret_cast<void*>(ctx + 0x4484), 0, 0x44);
    W<u8>(ctx + 0x44c8, 1);
    W<u64>(ctx + 0x44d0, depth);
    W<u8>(ctx + 0x44d8, 1);
}
void DepthOnlyTarget(u64 rd, u64 depth) {
    const u64 ctx = R<u64>(rd + 0x2d8);
    W<u32>(ctx + 0x4484, 5);
    std::memset(reinterpret_cast<void*>(ctx + 0x4488), 0, 0x40);
    W<u8>(ctx + 0x44c8, 1);
    W<u64>(ctx + 0x44d0, depth);
    W<u8>(ctx + 0x44d8, 1);
}
void Viewport(u64 rd, u32 w, u32 h) {
    const u64 ctx = R<u64>(rd + 0x2d8);
    W<u32>(ctx + 0x44e8, 1);
    W<u32>(ctx + 0x44ec, 0);
    W<u32>(ctx + 0x44f0, 0);
    W<float>(ctx + 0x44f4, static_cast<float>(w));
    W<float>(ctx + 0x44f8, static_cast<float>(h));
    W<u32>(ctx + 0x44fc, 0);
    W<u32>(ctx + 0x4500, 0x3f800000);
    W<u8>(ctx + 0x466c, 1);
}
void Topology(u64 rd, u32 topology) {
    const u64 ctx = R<u64>(rd + 0x2d8);
    if (R<u32>(ctx + 0x4480) != topology) {
        W<u32>(ctx + 0x4480, topology);
        W<u8>(ctx + 0x447c, R<u8>(ctx + 0x447c) | 1);
    }
}
/// The engine's graphics -> async label (S9's idiom): label 0x11 from the label pool, the backend fence for 0x10 at the graphics end of pipe, handed to the async context.
void AsyncLabelFor(u64 async_ctx) {
    const u64 wait = R<u64>(R<u64>(async_ctx) + 0xb0);
    const u64 label = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64)>(Global(0x02476350))(R<u64>(R<u64>(Global(0x06b03558)) + 0x10238), 8, 0x40);
    W<u64>(label, 0x11);
    NativeDraw::GraphicsLabelFence(label & 0xfffffffff8ull);
    reinterpret_cast<Call2>(wait)(async_ctx, label);
}
} // namespace

// ------------------------------------------------------------------------------------------------------------------------------- C8o: the item callbacks
// C8o (native plan/c8/c8o-item-callbacks-contract.md). The view's custom render items (view + 0x430, count + 0x438; flags + 0x238) get their virtual + 0x50
// (item, view) in S13 (bit 0) and + 0x58 (item, kind, E, view) in S19 (bit 2, kind 4) and S21 (bit 3 kind 8, bit 4 kind 0x10); S19 also runs the engine core's
// GPU jobs (+ 0xf8 -> + 0x138 list, state + 0x74 == 2: virtual + 0x30 (entry, async context, FrameData)).
// The item class read from the binary: vtable 0x026e8910 (14 slots, the next vtable's offset-to-top / RTTI zeros at 0x026e8970): + 0x50 = 0x01cf0490
// (Sim_DbufRbufWbufEbufCompute: the GPU particle simulation, one compute dispatch) and + 0x58 = 0x01cf2140 (Sim_DrawParticles: one point-list DrawAuto; the
// kind argument is not read).
//   TLG_C8_ITEM_CENSUS=1   per call site and (vtable, virtual): calls, captured legacy draws, context words changed (first offset); GPU jobs by (vtable,
//                          virtual) and state. Report "c8o_item_callbacks".
//   TLG_C8_ITEM_PORT=1     0x01cf2140 is the port's (ParticlesState + the draw through the C8 Post family, effect C8PostParticles); other classes: engine.
//   TLG_C8_ITEM_PORT=verify the engine's 0x01cf2140 runs (the reference); before it the port's state over a copy of the context. After: the copy (with the
//                          draw's context effects and the SRV clear) against the live context, every byte of 0x13100; with TLG_C8_PASSES=post in verify
//                          mode, the engine draw's record (reference sink) against the port's description at its draw (identity view = 2 | 0x100).
// Not ported: + 0x50 (0x01cf0490, ~7 KB: CPU particle init with rand(), four engine buffers created on first use, ~300 lines of AVX float constants on
// which Ghidra's float lanes are wrong; no behaviour-confirmed lift) and the GPU jobs (class not identified statically; async context).
namespace {
constexpr u64 ItemParticleVtable = 0x026e8910, ItemParticleDraw = 0x01cf2140, ItemParticleDrawSite = 0x01cf22d2, ItemParticleBlendFactors = 0x02525270;
constexpr u64 RenderDeviceGlobal = 0x0689eed8;
constexpr u32 ItemCtxBytes = 0x13100;
u64 GhidraOf(u64 runtime) {
    return runtime - NativeDraw::ImageBase() + 0x1000000;
}
int ItemPortMode() { // 0 off, 1 port, 2 verify
    static const int mode = [] {
        const char* e = std::getenv("TLG_C8_ITEM_PORT");
        if (e == nullptr || e[0] == 0 || e[0] == '0') {
            return 0;
        }
        return std::string{e} == "verify" ? 2 : 1;
    }();
    return mode;
}
bool ItemCensusOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_C8_ITEM_CENSUS"); return e != nullptr && e[0] == '1'; }();
    return on;
}
struct ItemCensusRow {
    u64 calls{0}, captured_draws{0}, ctx_words_changed{0}, ctx_first_offset{~0ull};
    u32 flags_or{0}; // (item sites: the OR of the item's + 0x238 flags seen; C8o diagnostic: which of the S13 / S19 / S21 loops the class is in)
};
struct ItemStats {
    std::mutex mutex;
    std::map<std::string, ItemCensusRow> census; // "<site>:<vtable>:<virtual>" (GPU jobs: "s19_gpu_job:<vtable>:<virtual>")
    std::atomic<u64> port_draws{0}, port_empty{0}, other_class{0};
    std::atomic<u64> verify_calls{0}, verify_ctx_differs{0}, verify_first_offset{~0ull};
    std::map<u32, u64> verify_offsets; // (mutex) first differing offset -> calls (at most 32)
};
ItemStats& Items() {
    static ItemStats stats;
    return stats;
}
/// 0x01cf2140's context writes (read off the binary) up to its draw, into the context image `ctx` (live: the shader slots' reference counts as the engine
/// swaps them; a copy: the pointers and the dirty bits only). Returns the draw's vertex count (0: the function returns without touching the context).
u32 ParticlesState(u64 ctx, u64 rd, u64 sim, bool live) {
    const u64 buffer = R<u64>(sim + 0x250);
    const u32 count = R<u32>(buffer + 0x48);
    if (count == 0) {
        return 0;
    }
    W<u64>(ctx + 0x70, R<u64>(R<u64>(R<u64>(sim + 0x360)) + 0x20)); // VB 0 = the render buffer (holder [0] + 0x20), stride the element size, offset 0
    W<u32>(ctx + 0x170, R<u32>(buffer + 0x44));
    W<u32>(ctx + 0x1f0, 0);
    if (R<u32>(ctx + 0x4480) != 2) { // point list
        W<u32>(ctx + 0x4480, 2);
        W<u8>(ctx + 0x447c, R<u8>(ctx + 0x447c) | 1);
    }
    W<u64>(ctx + 0x46f0, R<u64>(rd + 0x3cb0));
    std::memcpy(reinterpret_cast<void*>(ctx + 0x46f8), reinterpret_cast<const void*>(Global(ItemParticleBlendFactors)), 0x10);
    W<u32>(ctx + 0x4708, 0xffffffffu);
    W<u8>(ctx + 0x470c, 1);
    W<u64>(ctx + 0x68, R<u64>(rd + 0x3d70)); // input layout
    W<u64>(ctx + 0x980, GpuView(rd, R<u64>(sim + 0x268))); // PS SRV 0 (the engine's RenderDev_GetGpuTexture)
    const u64 vs = R<u64>(rd + 0x768), ps = R<u64>(rd + 0xba8);
    if (live) {
        SetShader(ctx, 0x4698, vs, 1);
        SetShader(ctx, 0x4690, ps, 2);
    } else {
        if (R<u64>(ctx + 0x4698) != vs) {
            W<u64>(ctx + 0x4698, vs);
            W<u8>(ctx + 0x46a0, R<u8>(ctx + 0x46a0) | 1);
        }
        if (R<u64>(ctx + 0x4690) != ps) {
            W<u64>(ctx + 0x4690, ps);
            W<u8>(ctx + 0x46a0, R<u8>(ctx + 0x46a0) | 2);
        }
    }
    return count;
}
/// The port of 0x01cf2140 (TLG_C8_ITEM_PORT=1)
void ParticlesPort(u64 sim) {
    namespace Z = Core::NativeZPassGen;
    const u64 rd = R<u64>(Global(RenderDeviceGlobal));
    const u64 ctx = R<u64>(rd + 0x2d8);
    if (R<u32>(R<u64>(sim + 0x250) + 0x48) == 0) {
        Items().port_empty.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const bool c8 = Z::C8PostBegin(Z::C8PostParticles); // (the draw below through the Post family when it is selected)
    const u32 count = ParticlesState(ctx, rd, sim, true);
    if (c8) {
        Z::C8PostAdapter(3); // (the texture lookup RenderDev_GetGpuTexture)
    }
    Z::C8PostDraw(ctx, count, 0, ItemParticleDrawSite, Global(DrawVertices));
    Z::C8PostEnd();
    W<u64>(ctx + 0x980, 0);
    Items().port_draws.fetch_add(1, std::memory_order_relaxed);
}
/// TLG_C8_ITEM_PORT=verify: the engine's 0x01cf2140 is the reference, the port's state over a copy is compared with it
void ParticlesVerify(u64 item, u32 kind, u64 e, u64 view) {
    ItemStats& st = Items();
    const u64 rd = R<u64>(Global(RenderDeviceGlobal));
    const u64 ctx = R<u64>(rd + 0x2d8);
    thread_local std::vector<u8> cand, at_draw;
    cand.assign(reinterpret_cast<const u8*>(ctx), reinterpret_cast<const u8*>(ctx) + ItemCtxBytes);
    const u32 count = ParticlesState(reinterpret_cast<u64>(cand.data()), rd, item, false);
    struct A {
        u64 item, e, view;
        u32 kind;
    } a{item, e, view, kind};
    const auto engine = [](void* p) {
        const A& a = *static_cast<const A*>(p);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u64, u64)>(Virtual(a.item, 0x58))(a.item, a.kind, a.e, a.view);
    };
    if (count != 0) {
        at_draw = cand;
        NativeDraw::DrawContextEffects(reinterpret_cast<u64>(cand.data()), 1, count, 0, 0, false); // (what the captured auto draw leaves)
        W<u64>(reinterpret_cast<u64>(cand.data()) + 0x980, 0);
        Core::NativeZPassGen::C8ItemVerifyAutoDraw(Core::NativeZPassGen::C8PostParticles, at_draw.data(), count, ItemParticleDrawSite, engine, &a);
    } else {
        engine(&a);
    }
    st.verify_calls.fetch_add(1, std::memory_order_relaxed);
    const u8* live = reinterpret_cast<const u8*>(ctx);
    if (std::memcmp(live, cand.data(), ItemCtxBytes) != 0) {
        u32 at = 0;
        while (at + 4 <= ItemCtxBytes && std::memcmp(live + at, cand.data() + at, 4) == 0) {
            at += 4;
        }
        st.verify_ctx_differs.fetch_add(1, std::memory_order_relaxed);
        u64 first = st.verify_first_offset.load(std::memory_order_relaxed);
        while (at < first && !st.verify_first_offset.compare_exchange_weak(first, at)) {
        }
        std::scoped_lock lock{st.mutex};
        if (st.verify_offsets.size() < 32 || st.verify_offsets.contains(at)) {
            ++st.verify_offsets[at];
        }
    }
}
/// The census around one item or job call (TLG_C8_ITEM_CENSUS=1): `call` runs it
template <class F>
void ItemCensus(const char* site, u64 object, u64 slot, bool graphics_ctx, F&& call) {
    if (!ItemCensusOn()) {
        call();
        return;
    }
    thread_local std::vector<u8> before;
    const u64 ctx = graphics_ctx ? R<u64>(R<u64>(Global(RenderDeviceGlobal)) + 0x2d8) : 0;
    if (ctx != 0) {
        before.assign(reinterpret_cast<const u8*>(ctx), reinterpret_cast<const u8*>(ctx) + ItemCtxBytes);
    }
    const u64 captured_before = NativeDraw::ThreadCapturedDraws();
    call();
    const u64 captured = NativeDraw::ThreadCapturedDraws() - captured_before;
    u64 changed = 0, first = ~0ull;
    if (ctx != 0) {
        const u8* now = reinterpret_cast<const u8*>(ctx);
        for (u32 at = 0; at + 4 <= ItemCtxBytes; at += 4) {
            if (std::memcmp(now + at, before.data() + at, 4) != 0) {
                ++changed;
                first = std::min<u64>(first, at);
            }
        }
    }
    const std::string key = fmt::format("{}:{:08x}:{:08x}", site, GhidraOf(R<u64>(object)), GhidraOf(Virtual(object, slot)));
    ItemStats& st = Items();
    std::scoped_lock lock{st.mutex};
    if (st.census.size() >= 256 && !st.census.contains(key)) {
        return;
    }
    ItemCensusRow& row = st.census[key];
    ++row.calls;
    if (graphics_ctx) {
        row.flags_or |= R<u32>(object + 0x238);
    }
    row.captured_draws += captured;
    row.ctx_words_changed += changed;
    row.ctx_first_offset = std::min(row.ctx_first_offset, first);
}
/// An item's virtual + 0x58 (S19 / S21): the port's for the particle class when TLG_C8_ITEM_PORT is set, else the engine's
void ItemDraw58(const char* site, u64 item, u32 kind, u64 e, u64 view) {
    ItemCensus(site, item, 0x58, true, [&] {
        const int mode = ItemPortMode();
        if (mode != 0 && GhidraOf(R<u64>(item)) == ItemParticleVtable && GhidraOf(Virtual(item, 0x58)) == ItemParticleDraw) {
            if (mode == 1) {
                ParticlesPort(item);
            } else {
                ParticlesVerify(item, kind, e, view);
            }
            return;
        }
        if (mode != 0) {
            Items().other_class.fetch_add(1, std::memory_order_relaxed);
        }
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u64, u64)>(Virtual(item, 0x58))(item, kind, e, view);
    });
}
nlohmann::json ItemReport() {
    ItemStats& st = Items();
    nlohmann::json census = nlohmann::json::object(), offsets = nlohmann::json::object();
    {
        std::scoped_lock lock{st.mutex};
        for (const auto& [key, row] : st.census) {
            census[key] = {{"calls", row.calls}, {"captured_draws", row.captured_draws}, {"ctx_words_changed", row.ctx_words_changed},
                           {"item_flags_or", fmt::format("{:#x}", row.flags_or)},
                           {"ctx_first_offset", row.ctx_first_offset == ~0ull ? std::string{"none"} : fmt::format("{:#x}", row.ctx_first_offset)}};
        }
        for (const auto& [at, n] : st.verify_offsets) {
            offsets[fmt::format("{:#x}", at)] = n;
        }
    }
    const u64 first = st.verify_first_offset.load();
    return {{"census_on", ItemCensusOn()}, {"port_mode", ItemPortMode()}, {"census", census},
            {"particles_port", {{"draws", st.port_draws.load()}, {"empty", st.port_empty.load()}, {"other_class_engine", st.other_class.load()}}},
            {"particles_verify", {{"calls", st.verify_calls.load()}, {"ctx_differs", st.verify_ctx_differs.load()},
                                  {"first_offset", first == ~0ull ? std::string{"none"} : fmt::format("{:#x}", first)}, {"first_offsets", offsets}}}};
}
} // namespace

// ------------------------------------------------------------------------------------------------------------------------------- C8p: the particle simulation's tail
// C8p (native plan/c8/c8p-particle-sim-tail-contract.md; TLG_C8_PASSES=particles with TLG_C8_MODE=verify|outcheck|pilot; default off, not in `all`). The
// item virtual + 0x50 of the particle class (0x01cf0490, S13) stays the engine's up to 0x01cf1e37 (the CPU state machine: rand() seeding, its buffers made
// or remade, the constants S + 0x280 .. 0x35f with AVX float math). Its tail, read off the binary (0x01cf1e30 .. 0x01cf1f41; r15 = S, rax = the render
// device rd; H = S + 0x360, the 0x38 byte holder):
//   UpdateSubresource(ctx, H[6] (+ 0x30), 0, null, H[4] (+ 0x20), 0, 0); RenderDev_UpdateDynamicResource 0x01c458b0 (H[2], ctx, S + 0x258 WBuf, 0) and
//   (H[3], ctx, S + 0x260 EBuf, 0); then CS CB 1 (ctx + 0x508) = H[6], CS SRV 1 / 2 / 3 (+ 0x1988 / 0x1990 / 0x1998) = H[2] + 0x28, H[3] + 0x28, rd + 0x41b0
//   (the cascade shadow array), CS UAV 0 / 1 (+ 0x2098 / 0x20a0) = H[0] + 0x30, H[1] + 0x30, CS ctx + 0x4670 = rd + 0x1738; JsDeviceContext_Dispatch
//   0x0247e340 (ctx, ([S + 0x248] + 0x48 + 0xff) >> 8, 1, 1); CB 1, SRV 1 .. 3 and UAV 0 / 1 cleared (the shader stays).
// The family takes it with a mid hook at 0x01cf1e37 ("particle_sim_tail"; displaced: mov r14, [r15 + 0x360]) and continues at 0x01cf1f41 (the stack check).
// With the family off (or not under TLG_VKB) the handler returns 0 and the engine's tail runs.
//   tail         ParticleTail: the same calls in port code (the three engine updates stay: counted adapters update_subresource 3; the slot words are the
//                port's), the dispatch through the family.
//   description  at the dispatch, from the tail's inputs (the shader, the group count, CB 1 as the engine buffer it renamed, SRV 1 .. 3, UAV 0 / 1) and
//                the context's other compute slots and their initial counts as they are; GDS base ctx + 0x130b8.
//   pilot        CanDispatchNative first (a refusal: the legacy dispatch); FlushPendingMaps, DispatchNative, DispatchContextEffects (the captured dispatch's
//                context and object writes). A Submit failure switches the family off.
//   verify       the legacy dispatch with the compute reference sink; before it the candidate's effects over a copy of the context (object writes noted);
//                after it DescribeNative and the pair, the boundary (the copy against the live context, every byte of 0x13100; the noted object words).
//   outcheck     a sampled verify instance: the buffers behind UAV 0 / 1 (DBuf: read-modify-write particle state; RBuf: the render buffer) saved before the
//                reference; after it R, the buffers back, the native dispatch (A/A, TLG_C8_OUTCHECK_CONTROL=aa: the legacy dispatch again), N. Run A/A
//                first. Meta.view 0x7f00 (A/A 0x7faa).
namespace {
namespace CP = Core::Vkb::Compute;
constexpr u64 ParticleTailResume = 0x01cf1f41, ParticleTailSite = 0x01cf1f17, JsDispatch = 0x0247e340, UpdateDynamicResource = 0x01c458b0;
constexpr u32 PsCtxBytes = 0x13100;
constexpr u64 PsView = 0x7f00, PsViewAA = 0x7faa;
CG::ObjectRef PsRef(u64 object) {
    if (object == 0) {
        return {};
    }
    return {.object = object, .id = R<u64>(object + 0x10), .pointer_gen = Core::Vkb::ObjectPointerGen(object)};
}
const char* PsWhy(CP::NativeWhy why) {
    static constexpr const char* names[] = {"vkb_not_ready", "vkb_no_shader", "vkb_variant_missing", "vkb_slot_missing", "vkb_flat_unresolved",
                                            "vkb_unsupported", "vkb_hand_over", "vkb_object_stale", "vkb_queue_mismatch", "vkb_zero_groups"};
    const u32 i = static_cast<u32>(why);
    return i < std::size(names) ? names[i] : "vkb_unknown";
}
CC::SideEffect PsEffect(u32 tag, const void* bytes, u32 size) {
    u32 low = 0;
    if (size <= 4) {
        std::memcpy(&low, bytes, size);
    } else {
        low = static_cast<u32>(CC::Hash64(bytes, size));
    }
    return {CC::Effect::Other, (u64{tag} << 32) | low};
}
struct PsState {
    std::atomic<u64> seq{0};
    std::atomic<bool> disabled{false};
    std::atomic<u64> tails{0}, engine_tails{0}, native{0}, legacy_refused{0}, submit_failed{0}, adapter_updates{0};
    std::atomic<u64> ref_issued{0}, ref_captured{0}, described{0}, describe_refused{0}, variant_missing{0}, unresolved{0};
    std::atomic<u64> boundary_differs{0}, object_words_differ{0};
    std::atomic<u64> oc_seen{0}, oc_sampled{0}, oc_native{0}, oc_aa{0}, oc_aborted{0};
    std::array<std::atomic<u64>, static_cast<size_t>(CP::NativeWhy::Count)> refusals{};
    std::mutex mutex;
    std::map<u32, u64> diff_offsets;
};
PsState& Ps() {
    static PsState state;
    return state;
}
struct PsOutcheckConfig {
    u64 every{32};
    bool aa{false};
};
const PsOutcheckConfig& PsOC() {
    static const PsOutcheckConfig cfg = [] {
        PsOutcheckConfig c;
        if (const char* e = std::getenv("TLG_C8_OUTCHECK_EVERY"); e != nullptr && e[0] != 0) {
            c.every = std::max<u64>(std::strtoull(e, nullptr, 10), 1);
        }
        const std::string k = [] { const char* e = std::getenv("TLG_C8_OUTCHECK_CONTROL"); return e != nullptr ? std::string{e} : std::string{}; }();
        c.aa = k == "aa"; // (the A/A control; the positive controls of the other families are not wired here)
        CC::SetOutcheckReport(&Core::Vkb::Stream::Outcheck::Report);
        return c;
    }();
    return cfg;
}
/// The dispatch's description at the dispatch (the tail's slot words written)
void PsBuild(CP::DispatchDesc& d, u64 ctx, u64 rd, u64 sim, u32 x) {
    const u64 h = R<u64>(sim + 0x360);
    d.Clear();
    d.queue = CP::DispatchDesc::Queue::Graphics;
    d.x = x, d.y = 1, d.z = 1;
    d.cs = PsRef(R<u64>(rd + 0x1738));
    d.gds_base = R<u32>(ctx + 0x130b8);
    const std::array<u64, 3> srv = {R<u64>(R<u64>(h + 0x10) + 0x28), R<u64>(R<u64>(h + 0x18) + 0x28), R<u64>(rd + 0x41b0)};
    for (u32 s = 0; s < 128; ++s) { // 1: shader resource views (1 .. 3 the tail's)
        if (const u64 object = s >= 1 && s <= 3 ? srv[s - 1] : R<u64>(ctx + 0x1980 + s * 8); object != 0) {
            d.slots.push_back({.kind = 1, .slot = static_cast<u8>(s), .object = PsRef(object)});
        }
    }
    for (u32 s = 0; s < 16; ++s) { // 2: samplers (the context's)
        if (const u64 object = R<u64>(ctx + 0x2000 + s * 8); object != 0) {
            d.slots.push_back({.kind = 2, .slot = static_cast<u8>(s), .object = PsRef(object)});
        }
    }
    for (u32 s = 0; s < 16; ++s) { // 3: constant buffers (1 the tail's, renamed by its UpdateSubresource; the engine's buffer objects)
        if (const u64 object = s == 1 ? R<u64>(h + 0x30) : R<u64>(ctx + 0x500 + s * 8); object != 0) {
            d.slots.push_back({.kind = 3, .slot = static_cast<u8>(s), .cb = {.kind = CG::ConstRange::Kind::Engine, .buffer = PsRef(object)}});
        }
    }
    const std::array<u64, 2> uav = {R<u64>(R<u64>(h) + 0x30), R<u64>(R<u64>(h + 8) + 0x30)};
    for (u32 s = 0; s < 8; ++s) { // 4: unordered access views (0 / 1 the tail's; initial counts as the context holds them: the tail sets none)
        if (const u64 object = s < 2 ? uav[s] : R<u64>(ctx + 0x2098 + s * 8); object != 0) {
            d.slots.push_back({.kind = 4, .slot = static_cast<u8>(s), .object = PsRef(object), .initial_count = R<u32>(ctx + 0x20d8 + 4 * s)});
        }
    }
}
/// Outcheck, before the reference: the buffers behind UAV 0 / 1 saved. Null: not checked.
Core::Vkb::Stream::Outcheck::Check* PsOutcheckBegin(const CP::DispatchDesc& d, u64 sim, u64 seq, bool aa) {
    namespace O = Core::Vkb::Stream::Outcheck;
    PsState& z = Ps();
    const PsOutcheckConfig& cfg = PsOC();
    const u64 seen = z.oc_seen.fetch_add(1, std::memory_order_relaxed);
    if (seen >= 8 && seen % cfg.every != 0) {
        return nullptr;
    }
    if (!aa) {
        CP::NativeWhy w{};
        if (!CP::CanDispatchNative(d, &w)) {
            O::Skip(PsWhy(w));
            return nullptr;
        }
    }
    const u64 h = R<u64>(sim + 0x360);
    std::array<O::Target, 2> targets{};
    u32 n = 0;
    for (const u64 view : {R<u64>(R<u64>(h) + 0x30), R<u64>(R<u64>(h + 8) + 0x30)}) {
        if (view == 0) {
            continue;
        }
        O::Target t{};
        t.label = n;
        if (R<u32>(view + 0x44) == 1) {
            const u64 buffer = R<u64>(view + 0x30);
            const u64 bytes = buffer != 0 ? R<u32>(buffer + 0x180) : 0;
            u64 offset = 0, size = bytes;
            Core::Vkb::ViewRange(view, false, buffer, bytes, offset, size);
            if (buffer == 0 || size == 0) {
                O::Skip("uav_buffer_unknown");
                return nullptr;
            }
            t.buffer = buffer, t.offset = offset, t.size = size & ~u64{3};
        } else {
            t.view_id = R<u64>(view + 0x10);
        }
        if (n == 1 && targets[0].buffer == t.buffer && targets[0].view_id == t.view_id && targets[0].offset == t.offset) {
            continue;
        }
        targets[n++] = t;
    }
    if (n == 0) {
        O::Skip("no_targets");
        return nullptr;
    }
    z.oc_sampled.fetch_add(1, std::memory_order_relaxed);
    const O::Meta meta{.frame = Core::DebugServer::PresentCount(), .view = aa ? PsViewAA : PsView, .seq = seq, .control = false};
    const char* why = nullptr;
    return O::Begin(std::span<const O::Target>{targets.data(), n}, meta, why);
}
/// The tail in port code (see the section's head). `family`: the dispatch goes through the family (pilot / verify / outcheck); else legacy.
void ParticleTail(u64 sim, u64 rd, bool family) {
    PsState& z = Ps();
    const u64 ctx = R<u64>(rd + 0x2d8);
    const u64 h = R<u64>(sim + 0x360);
    UpdateBuffer(ctx, R<u64>(h + 0x30), R<u64>(h + 0x20));
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Global(UpdateDynamicResource))(R<u64>(h + 0x10), ctx, R<u64>(sim + 0x258), 0);
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Global(UpdateDynamicResource))(R<u64>(h + 0x18), ctx, R<u64>(sim + 0x260), 0);
    W<u64>(ctx + 0x508, R<u64>(h + 0x30));
    W<u64>(ctx + 0x1988, R<u64>(R<u64>(h + 0x10) + 0x28));
    W<u64>(ctx + 0x1990, R<u64>(R<u64>(h + 0x18) + 0x28));
    W<u64>(ctx + 0x1998, R<u64>(rd + 0x41b0));
    W<u64>(ctx + 0x2098, R<u64>(R<u64>(h) + 0x30));
    W<u64>(ctx + 0x20a0, R<u64>(R<u64>(h + 8) + 0x30));
    W<u64>(ctx + 0x4670, R<u64>(rd + 0x1738));
    const u32 x = (R<u32>(R<u64>(sim + 0x248) + 0x48) + 0xffu) >> 8;
    const auto legacy = [&] { reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, u32)>(Global(JsDispatch))(ctx, x, 1, 1); };
    if (!family) {
        legacy();
    } else {
        z.tails.fetch_add(1, std::memory_order_relaxed);
        CC::Count(CC::Pass::Particles, CC::Counter::ViewsAttempted);
        CC::NoteAdapter(CC::Pass::Particles, CC::AdapterKind::UpdateSubresource, 3); // (the constant block and the two dynamic buffers: the engine's)
        z.adapter_updates.fetch_add(3, std::memory_order_relaxed);
        thread_local CP::DispatchDesc d;
        PsBuild(d, ctx, rd, sim, x);
        if (CC::PilotOn(CC::Pass::Particles)) {
            CP::NativeWhy w{};
            bool done = false;
            if (!CP::CanDispatchNative(d, &w)) {
                z.refusals[static_cast<u32>(w)].fetch_add(1, std::memory_order_relaxed);
                CC::Fallback(CC::Pass::Particles, PsWhy(w));
            } else {
                Core::NativeDraw::FlushPendingMaps();
                done = CP::DispatchNative(d, CG::Site{.ghidra = ParticleTailSite, .family = static_cast<u8>(CC::Pass::Particles)});
                if (!done) {
                    CC::Fallback(CC::Pass::Particles, CP::CanDispatchNative(d, &w) ? "vkb_refused_at_dispatch" : PsWhy(w));
                } else if ((CP::LastDispatchResult().outcome == Core::Vkb::Graphics::DrawOutcome::Dropped)) {
                    z.submit_failed.fetch_add(1, std::memory_order_relaxed);
                    z.disabled.store(true, std::memory_order_relaxed); // (dropped while resolved, as a captured dispatch would be)
                }
            }
            if (done) {
                Core::NativeDraw::DispatchContextEffects(ctx, x, 1, 1, false, true);
                z.native.fetch_add(1, std::memory_order_relaxed);
                CC::Count(CC::Pass::Particles, CC::Counter::ViewsEligible);
                CC::Count(CC::Pass::Particles, CC::Counter::ViewsExecutedNative);
                CC::Count(CC::Pass::Particles, CC::Counter::DrawsNative, 1);
                CC::NoteCoverage(CC::Pass::Particles, 0, 1, true, 1);
            } else {
                z.legacy_refused.fetch_add(1, std::memory_order_relaxed);
                CC::NoteCoverage(CC::Pass::Particles, 0, 1, false, 0);
                legacy();
            }
        } else {
            // verify (outcheck included)
            const CC::PassIdentity id{.pass = CC::Pass::Particles, .image = 0, .epoch = 0, .frame = z.seq.fetch_add(1, std::memory_order_relaxed), .view = 0,
                                      .pass_index = 0};
            CC::PassRecord ref, ref_out, cand_out;
            ref.id = ref_out.id = cand_out.id = id;
            thread_local std::vector<u8> scratch;
            thread_local std::vector<std::pair<u64, u32>> writes;
            scratch.assign(reinterpret_cast<const u8*>(ctx), reinterpret_cast<const u8*>(ctx) + PsCtxBytes);
            writes.clear();
            Core::NativeDraw::DispatchContextEffects(reinterpret_cast<u64>(scratch.data()), x, 1, 1, false, false, &writes);
            const bool aa = PsOC().aa;
            Core::Vkb::Stream::Outcheck::Check* const oc = CC::OutcheckOn(CC::Pass::Particles) ? PsOutcheckBegin(d, sim, id.frame, aa) : nullptr;
            {
                struct SinkScope {
                    explicit SinkScope(CC::PassRecord* r) { CP::SetReferenceSink(r); }
                    ~SinkScope() { CP::SetReferenceSink(nullptr); }
                } sink_scope{&ref};
                legacy();
            }
            if (oc != nullptr) {
                namespace O = Core::Vkb::Stream::Outcheck;
                O::Reference(oc);
                if (aa) {
                    legacy(); // (the A/A control: the legacy dispatch again, outside the sink; its context counters count twice)
                    z.oc_aa.fetch_add(1, std::memory_order_relaxed);
                    O::Finish(oc);
                } else {
                    Core::NativeDraw::FlushPendingMaps();
                    if (CP::DispatchNative(d, CG::Site{.ghidra = ParticleTailSite, .family = static_cast<u8>(CC::Pass::Particles)}) &&
                        !(CP::LastDispatchResult().outcome == Core::Vkb::Graphics::DrawOutcome::Dropped)) {
                        z.oc_native.fetch_add(1, std::memory_order_relaxed);
                        O::Finish(oc);
                    } else {
                        z.oc_aborted.fetch_add(1, std::memory_order_relaxed);
                        O::Abort(oc, "native_failed");
                    }
                }
            }
            z.ref_issued.fetch_add(1, std::memory_order_relaxed);
            const bool captured = ref.draws.size() == 1;
            z.ref_captured.fetch_add(captured ? 1 : 0, std::memory_order_relaxed);
            CC::Count(CC::Pass::Particles, CC::Counter::DrawsReference, 1);
            thread_local CC::DrawRecord described;
            described = CC::DrawRecord{};
            bool have = CP::DescribeNative(d, described), placeholder = false; // (after the reference: it compiled the variant if the module had none)
            (have ? z.described : z.describe_refused).fetch_add(1, std::memory_order_relaxed);
            if (!have) {
                CP::NativeWhy w{};
                if (!CP::CanDispatchNative(d, &w) && w == CP::NativeWhy::VariantMissing && captured) {
                    described = CC::DrawRecord{};
                    const std::array<u32, 8> words = {0x10u, d.x, d.y, d.z, 0u, 0u, 0xffffffffu, 0xffffffffu};
                    described.SetState(words.data(), static_cast<u32>(words.size()));
                    described.args = {d.x, d.y, 0, d.z, CC::ArgsKind::Dispatch};
                    placeholder = true;
                    z.variant_missing.fetch_add(1, std::memory_order_relaxed);
                }
            }
            const auto put = [](CC::PassRecord& out, const CC::DrawRecord& src) {
                CC::DrawRecord& r = out.draws.emplace_back(src);
                r.epoch = out.id.epoch;
                r.frame = out.id.frame;
                r.view = out.id.view;
                r.pass_index = out.id.pass_index;
                r.ordinal = static_cast<u32>(out.draws.size() - 1);
            };
            const bool paired = captured && (have || placeholder);
            if (paired) {
                put(ref_out, ref.draws[0]);
                put(cand_out, described);
            } else {
                z.unresolved.fetch_add(1, std::memory_order_relaxed);
            }
            // the boundary: the candidate's effects over the copy against the legacy dispatch's context, every byte; the engine objects' words
            const u8* live = reinterpret_cast<const u8*>(ctx);
            u32 cand_word = 0, ref_word = 0;
            if (std::memcmp(live, scratch.data(), PsCtxBytes) != 0) {
                u32 at = 0;
                while (at + 4 <= PsCtxBytes && std::memcmp(live + at, scratch.data() + at, 4) == 0) {
                    at += 4;
                }
                std::memcpy(&cand_word, scratch.data() + at, 4);
                std::memcpy(&ref_word, live + at, 4);
                cand_word ^= 0x80000000u | at;
                ref_word ^= 0x80000000u | at;
                z.boundary_differs.fetch_add(1, std::memory_order_relaxed);
                std::scoped_lock lock{z.mutex};
                if (z.diff_offsets.size() < 64 || z.diff_offsets.contains(at)) {
                    ++z.diff_offsets[at];
                }
            }
            cand_out.effects.push_back(PsEffect(0x40000000u | 0x3c0000u, &cand_word, 4));
            ref_out.effects.push_back(PsEffect(0x40000000u | 0x3c0000u, &ref_word, 4));
            thread_local std::vector<u64> cand_words, ref_words;
            cand_words.clear(), ref_words.clear();
            for (const auto& [address, value] : writes) {
                cand_words.insert(cand_words.end(), {address, u64{value}});
                ref_words.insert(ref_words.end(), {address, u64{R<u32>(address)}});
            }
            if (cand_words != ref_words) {
                z.object_words_differ.fetch_add(1, std::memory_order_relaxed);
            }
            cand_out.effects.push_back(PsEffect(0x40000000u | 0x3d0000u, cand_words.data(), static_cast<u32>(cand_words.size() * 8)));
            ref_out.effects.push_back(PsEffect(0x40000000u | 0x3d0000u, ref_words.data(), static_cast<u32>(ref_words.size() * 8)));
            ref_out.unresolved = cand_out.unresolved = !paired;
            CC::Submit(CC::Side::Reference, std::move(ref_out));
            CC::Submit(CC::Side::Candidate, std::move(cand_out));
            if (have) {
                CC::Count(CC::Pass::Particles, CC::Counter::ViewsEligible);
                CC::Count(CC::Pass::Particles, CC::Counter::DrawsNative, 1);
                CC::NoteCoverage(CC::Pass::Particles, 0, 1, true, 1);
            } else {
                CC::Fallback(CC::Pass::Particles, "vkb_describe_refused"); // (the reference ran: it was the fallback)
                CC::NoteCoverage(CC::Pass::Particles, 0, 1, false, 0);
            }
        }
    }
    W<u64>(ctx + 0x508, 0);
    W<u64>(ctx + 0x1988, 0);
    W<u64>(ctx + 0x1990, 0);
    W<u64>(ctx + 0x1998, 0);
    W<u64>(ctx + 0x2098, 0);
    W<u64>(ctx + 0x20a0, 0);
}
nlohmann::json ParticleTailReport() {
    PsState& z = Ps();
    const auto v = [](const std::atomic<u64>& a) { return a.load(std::memory_order_relaxed); };
    nlohmann::json refusals = nlohmann::json::object(), offsets = nlohmann::json::object();
    for (u32 w = 0; w < z.refusals.size(); ++w) {
        if (const u64 n = v(z.refusals[w]); n != 0) {
            refusals[PsWhy(static_cast<CP::NativeWhy>(w))] = n;
        }
    }
    {
        std::scoped_lock lock{z.mutex};
        for (const auto& [at, n] : z.diff_offsets) {
            offsets[fmt::format("{:#x}", at)] = n;
        }
    }
    return {{"disabled_by_submit_failure", z.disabled.load()}, {"tails_by_family", v(z.tails)}, {"tails_engine", v(z.engine_tails)},
            {"adapter_update_calls", v(z.adapter_updates)},
            {"pilot", {{"dispatches_native", v(z.native)}, {"legacy_refused", v(z.legacy_refused)}, {"submit_failed", v(z.submit_failed)}, {"refusals", refusals}}},
            {"verify", {{"reference_issued", v(z.ref_issued)}, {"reference_captured", v(z.ref_captured)}, {"candidate_described", v(z.described)},
                        {"candidate_refused", v(z.describe_refused)}, {"candidate_variant_missing_as_mismatch", v(z.variant_missing)},
                        {"unresolved", v(z.unresolved)}, {"boundary_context_differs", v(z.boundary_differs)}, {"boundary_first_differing_offsets", offsets},
                        {"boundary_object_words_differ", v(z.object_words_differ)}}},
            {"outcheck", {{"seen", v(z.oc_seen)}, {"sampled", v(z.oc_sampled)}, {"native", v(z.oc_native)}, {"aa_control", v(z.oc_aa)}, {"aborted", v(z.oc_aborted)}}}};
}
} // namespace

u64 PS4_SYSV_ABI ParticleSimTail(GuestHooks::MidContext* c) {
    if (!Core::Vkb::On() || !CC::PassOn(CC::Pass::Particles)) {
        return 0; // (the engine's tail: the displaced instruction runs)
    }
    PsState& z = Ps();
    const u64 sim = c->r15, rd = c->rax;
    if (rd != R<u64>(Global(RenderDeviceGlobal)) || R<u64>(sim + 0x360) == 0) {
        z.engine_tails.fetch_add(1, std::memory_order_relaxed);
        return 0; // (not the shape read off the binary)
    }
    const bool family = !z.disabled.load(std::memory_order_relaxed) && CC::Live();
    if (!family) {
        CC::Fallback(CC::Pass::Particles, z.disabled.load() ? "family_disabled" : "live_off");
    }
    ParticleTail(sim, rd, family);
    return Global(ParticleTailResume);
}

// ------------------------------------------------------------------------------------------------------------------------------- C8o-b: the electricity tail
// C8o-b (native plan/c8/c8o-item-callbacks-contract.md, addendum). The S19 item ElectricityEffectManager (vtable 0x026d9ab0) + 0x58 = 0x018acc10 keeps its
// CPU part (the beam polylines with rand() / sin / pow, the ribbon quads into the shared dynamic vertex buffer E + 0x2c0, the draw records E + 0x2d8) as engine
// code. Its GPU tail, read off the binary (0x018ae46c .. 0x018ae90a; at 0x018ae473: rax = the render device, r12 = E, [rbp - 0x2d0] -> the target set T):
//   the targets: the six views ctx + 0x4488 .. 0x44a8 and 0x44d0 each get + 1 on their reference count (+ 8, 64 bit); the old slot 1 is counted and dropped
//   (the engine's quirk, kept); count 5, slots 0 / 2 / 3 / 4 kept, slot 1 = [T] + 0x68, 0x44b0 .. 0x44c7 = 0, 0x44c8 = 1, depth kept, 0x44d8 = 1;
//   VS rd + 0x758 / PS rd + 0xb98 (swapped with references, dirty 1 / 2); the vertex buffer's holder (E + 0x2c0 -> + 0x38; made on first use: operator new
//   0x28, 0x01c80b60, vtable 0x026e6e48, + 0x20 = 0, 0x01c45ba0 (holder, vb), stored, 0x01c45fb0 (holder, ctx, vb, 0)) updated 0x01c45fb0 (holder, ctx, vb, 0);
//   VB 0 = holder + 0x20 -> + 0x48 -> + 0x38 -> + 0x20 (stride + 0x40, offset 0), index ctx + 0x58 = (+ 0x50 -> + 0x38) -> + 0x20 or 0 with 0x60 = 0x39;
//   topology 4; input layout rd + 0x3d70; blend E + 0x2f0 (factors 0x025195b0, mask -1); CB 12 of both stages = E + 0x270. Per record {first, count,
//   material m} (E + 0x2d8, count E + 0x2e0, 16 bytes each): E + 0x240 = {r, g, b, a} = bytes m + 0x66 / 0x65 / 0x64 / 0x67 as floats times {c m[0x68]
//   (three lanes), c} (c = [0x024ef7f0]), E + 0x250 = [0x024ef7f4] * m[0xe0], + 0x254 .. 0x25f = 0, + 0x260 = m + 0x110 (16 bytes);
//   UpdateSubresource(E + 0x270 <- E + 0x240); ctx + 0x980 = the view of m + 0x120 (or E + 0x2c8) by 0x01c59060; DrawAuto(ctx, count, first).
// Then the engine's own end: ctx + 0x360 = 0, ctx + 0x980 .. 0xd7f zeroed, the stack check (0x018ae90a, r12 = ctx).
//   TLG_C8_ITEM_PORT=1       the mid hook at 0x018ae473 makes the tail in port code (the draws through the C8 Post family, effect C8PostElectricity; the
//                            holder calls, the constant updates and the texture lookups are the engine's: counted adapters), continues at 0x018ae90a.
//   TLG_C8_ITEM_PORT=verify  the engine's tail runs (the reference): at 0x018ae473 the context and the six views' reference counts are saved (and, with the
//                            Post family in verify mode, the graphics reference sink set); at 0x018ae911 (before the engine's end) the port's tail is
//                            made over the saved copy (per draw the image at the draw; its constant block computed), and compared: the copy against the
//                            live context (0x13100 bytes), the last block against E + 0x240 .. 0x26f, the views' reference count deltas against the
//                            port's (+ 1 per slot, the quirk); with the Post family in verify mode the engine's draws (the sink) against the port's
//                            descriptions per draw (identity view 4 | 0x100), the compares as boundary entries.
namespace {
constexpr u64 ElecVtable = 0x026d9ab0, ElecTailResume = 0x018ae90a, ElecDrawSite = 0x018ae8f9, ElecHolderVtable = 0x026e6e48;
constexpr u64 ElecOperatorNew = 0x024bd918, ElecHolderCtor = 0x01c80b60, ElecHolderInit = 0x01c45ba0, ElecHolderUpdate = 0x01c45fb0;
constexpr u64 ElecBlendFactors = 0x025195b0, ElecColourMask = 0x025195c0, ElecColourScale = 0x024ef7f0, ElecSizeScale = 0x024ef7f4;
constexpr std::array<u32, 6> ElecTargetSlots = {0x4488, 0x4490, 0x4498, 0x44a0, 0x44a8, 0x44d0};
struct ElecStats {
    std::atomic<u64> port_tails{0}, port_draws{0}, holders_made{0}, other_shape{0};
    std::atomic<u64> verify_tails{0}, verify_draws{0}, verify_ctx_differs{0}, verify_block_differs{0}, verify_refs_differ{0}, verify_first_offset{~0ull};
};
ElecStats& Elec() {
    static ElecStats stats;
    return stats;
}
/// The constant block E + 0x240 .. 0x26f of one record's material (the engine's float operations, lane by lane)
void ElecBlock(u64 m, std::array<u8, 0x30>& out) {
    const float c = R<float>(Global(ElecColourScale));
    const float v = c * R<float>(m + 0x68);
    const u32 word = R<u32>(m + 0x64);
    const std::array<u32, 4> lanes = {u32{R<u8>(m + 0x66)} & R<u32>(Global(ElecColourMask)), u32{R<u8>(m + 0x65)} & R<u32>(Global(ElecColourMask) + 4),
                                      word & R<u32>(Global(ElecColourMask) + 8), (word >> 24) & R<u32>(Global(ElecColourMask) + 12)};
    const std::array<float, 4> scale = {v, v, v, c};
    for (u32 i = 0; i < 4; ++i) {
        const float x = scale[i] * static_cast<float>(static_cast<s32>(lanes[i]));
        std::memcpy(out.data() + i * 4, &x, 4);
    }
    const float size = R<float>(Global(ElecSizeScale)) * R<float>(m + 0xe0);
    std::memcpy(out.data() + 0x10, &size, 4);
    std::memset(out.data() + 0x14, 0, 0xc);
    std::memcpy(out.data() + 0x20, reinterpret_cast<const void*>(m + 0x110), 0x10);
}
/// The tail's first context writes, into the image `ctx` (live: the views' + 1 and the shader swaps with references; a copy: the words only): the targets
/// and the shaders (before the engine's holder calls)
void ElecTargets(u64 ctx, u64 rd, u64 slot1, bool live) {
    std::array<u64, 6> views{};
    for (u32 i = 0; i < 6; ++i) {
        views[i] = R<u64>(ctx + ElecTargetSlots[i]);
        if (live && views[i] != 0) {
            std::atomic_ref<u64>(*reinterpret_cast<u64*>(views[i] + 8)).fetch_add(1); // (the engine's + 1; slot 1's is never given back)
        }
    }
    W<u32>(ctx + 0x4484, 5);
    W<u64>(ctx + 0x4488, views[0]);
    W<u64>(ctx + 0x4490, slot1);
    W<u64>(ctx + 0x4498, views[2]);
    W<u64>(ctx + 0x44a0, views[3]);
    W<u64>(ctx + 0x44a8, views[4]);
    std::memset(reinterpret_cast<void*>(ctx + 0x44b0), 0, 0x18);
    W<u8>(ctx + 0x44c8, 1);
    W<u64>(ctx + 0x44d0, views[5]);
    W<u8>(ctx + 0x44d8, 1);
    const u64 vs = R<u64>(rd + 0x758), ps = R<u64>(rd + 0xb98);
    if (live) {
        SetShader(ctx, 0x4698, vs, 1);
        SetShader(ctx, 0x4690, ps, 2);
    } else {
        if (R<u64>(ctx + 0x4698) != vs) {
            W<u64>(ctx + 0x4698, vs);
            W<u8>(ctx + 0x46a0, R<u8>(ctx + 0x46a0) | 1);
        }
        if (R<u64>(ctx + 0x4690) != ps) {
            W<u64>(ctx + 0x4690, ps);
            W<u8>(ctx + 0x46a0, R<u8>(ctx + 0x46a0) | 2);
        }
    }
}
/// The rest of the tail's writes before its draws (after the holder calls): the vertex and index buffers, topology, input layout, blend, CB 12
void ElecSlots(u64 ctx, u64 rd, u64 e, u64 holder) {
    const u64 a = R<u64>(holder + 0x20);
    const u64 vb = R<u64>(R<u64>(a + 0x48) + 0x38);
    const u64 ib_view = R<u64>(a + 0x50);
    const u64 ib = ib_view != 0 ? R<u64>(ib_view + 0x38) : 0;
    W<u64>(ctx + 0x70, R<u64>(vb + 0x20));
    W<u32>(ctx + 0x170, R<u32>(vb + 0x40));
    W<u32>(ctx + 0x1f0, 0);
    W<u64>(ctx + 0x58, ib != 0 ? R<u64>(ib + 0x20) : 0);
    W<u64>(ctx + 0x60, 0x39);
    if (R<u32>(ctx + 0x4480) != 4) {
        W<u32>(ctx + 0x4480, 4);
        W<u8>(ctx + 0x447c, R<u8>(ctx + 0x447c) | 1);
    }
    W<u64>(ctx + 0x68, R<u64>(rd + 0x3d70));
    W<u64>(ctx + 0x46f0, R<u64>(e + 0x2f0));
    std::memcpy(reinterpret_cast<void*>(ctx + 0x46f8), reinterpret_cast<const void*>(Global(ElecBlendFactors)), 0x10);
    W<u32>(ctx + 0x4708, 0xffffffffu);
    W<u8>(ctx + 0x470c, 1);
    const u64 cb = R<u64>(e + 0x270);
    W<u64>(ctx + 0x2e0, cb);
    W<u64>(ctx + 0x360, cb);
}
/// TLG_C8_ITEM_PORT=1: the tail in port code
void ElectricityPort(u64 e, u64 rd, u64 slot1) {
    namespace Z = Core::NativeZPassGen;
    ElecStats& st = Elec();
    const u64 ctx = R<u64>(rd + 0x2d8);
    const bool c8 = Z::C8PostBegin(Z::C8PostElectricity);
    ElecTargets(ctx, rd, slot1, true);
    // the holder (the engine's calls; first use: made and updated twice, as the engine does)
    const u64 vb_object = R<u64>(e + 0x2c0);
    u64 holder = R<u64>(vb_object + 0x38);
    u32 updates = 1;
    if (holder == 0) {
        holder = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64)>(Global(ElecOperatorNew))(0x28);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(ElecHolderCtor))(holder);
        W<u64>(holder, Global(ElecHolderVtable));
        W<u64>(holder + 0x20, 0);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Global(ElecHolderInit))(holder, vb_object);
        W<u64>(vb_object + 0x38, holder);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u32)>(Global(ElecHolderUpdate))(holder, R<u64>(rd + 0x2d8), vb_object, 0);
        st.holders_made.fetch_add(1, std::memory_order_relaxed);
        updates = 2;
    }
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u32)>(Global(ElecHolderUpdate))(holder, ctx, R<u64>(e + 0x2c0), 0);
    ElecSlots(ctx, rd, e, holder);
    const u32 n = R<u32>(e + 0x2e0);
    const u64 records = R<u64>(e + 0x2d8);
    std::array<u8, 0x30> block{};
    for (u32 i = 0; i < n; ++i) {
        const u64 word = R<u64>(records + 16ull * i);
        const u64 m = R<u64>(records + 16ull * i + 8);
        ElecBlock(m, block);
        std::memcpy(reinterpret_cast<void*>(e + 0x240), block.data(), block.size());
        UpdateBuffer(ctx, R<u64>(e + 0x270), e + 0x240);
        const u64 texture = R<u64>(m + 0x120) != 0 ? R<u64>(m + 0x120) : R<u64>(e + 0x2c8);
        W<u64>(ctx + 0x980, GpuView(rd, texture));
        Z::C8PostDraw(ctx, static_cast<u32>(word >> 32), static_cast<u32>(word), ElecDrawSite, Global(DrawVertices));
    }
    if (c8) {
        Z::C8PostAdapter(1, n + updates); // (the per-draw constant updates and the vertex buffer's dynamic update: the engine's)
        Z::C8PostAdapter(3, n);           // (the texture lookups)
    }
    Z::C8PostEnd();
    st.port_tails.fetch_add(1, std::memory_order_relaxed);
    st.port_draws.fetch_add(n, std::memory_order_relaxed);
}
/// TLG_C8_ITEM_PORT=verify: the state saved at the tail's start (0x018ae473), used at its end (0x018ae911)
struct ElecVerify {
    bool active{false}, records{false};
    u64 e{}, rd{}, ctx{}, slot1{};
    std::vector<u8> before;
    std::array<u64, 6> views{};
    std::array<u64, 6> counts{};
    Core::C8::PassRecord ref;
};
thread_local ElecVerify t_elec;
void ElectricityVerifyBegin(u64 e, u64 rd, u64 slot1) {
    ElecVerify& v = t_elec;
    v.active = true;
    v.e = e, v.rd = rd, v.ctx = R<u64>(rd + 0x2d8), v.slot1 = slot1;
    v.before.assign(reinterpret_cast<const u8*>(v.ctx), reinterpret_cast<const u8*>(v.ctx) + ItemCtxBytes);
    for (u32 i = 0; i < 6; ++i) {
        v.views[i] = R<u64>(v.ctx + ElecTargetSlots[i]);
        v.counts[i] = v.views[i] != 0 ? R<u64>(v.views[i] + 8) : 0;
    }
    v.ref = Core::C8::PassRecord{};
    v.records = Core::NativeZPassGen::C8ItemVerifyRecordsOn();
    if (v.records) {
        CG::SetReferenceSink(&v.ref); // (the engine's draws of this tail; taken off at its end)
    }
}
void ElectricityVerifyEnd() {
    namespace Z = Core::NativeZPassGen;
    ElecVerify& v = t_elec;
    v.active = false;
    if (v.records) {
        CG::SetReferenceSink(nullptr);
    }
    ElecStats& st = Elec();
    st.verify_tails.fetch_add(1, std::memory_order_relaxed);
    const u64 e = v.e, rd = v.rd, ctx = v.ctx;
    // the port's tail over the saved context (the holder as the engine left it: made and updated)
    thread_local std::vector<u8> cand;
    thread_local std::vector<std::vector<u8>> images;
    thread_local std::vector<std::array<u8, 0x100>> cbs;
    cand = v.before;
    const u64 c = reinterpret_cast<u64>(cand.data());
    const u64 holder = R<u64>(R<u64>(e + 0x2c0) + 0x38);
    ElecTargets(c, rd, v.slot1, false);
    ElecSlots(c, rd, e, holder);
    const u32 n = R<u32>(e + 0x2e0);
    const u64 records = R<u64>(e + 0x2d8);
    const u64 cb_object = R<u64>(e + 0x270);
    const u32 cb_size = std::min<u32>(cb_object != 0 ? R<u32>(cb_object + 0x180) : 0, 0x100);
    images.resize(std::max<size_t>(images.size(), n));
    cbs.resize(std::max<size_t>(cbs.size(), n));
    std::vector<Z::C8ItemDraw> draws;
    draws.reserve(n);
    std::array<u8, 0x30> block{};
    for (u32 i = 0; i < n; ++i) {
        const u64 word = R<u64>(records + 16ull * i);
        const u64 m = R<u64>(records + 16ull * i + 8);
        ElecBlock(m, block);
        // the bytes the engine's UpdateSubresource took for this draw: the block, then E's own words after it (constant during the tail)
        std::memcpy(cbs[i].data(), reinterpret_cast<const void*>(e + 0x240), cb_size);
        std::memcpy(cbs[i].data(), block.data(), std::min<u32>(cb_size, 0x30));
        const u64 texture = R<u64>(m + 0x120) != 0 ? R<u64>(m + 0x120) : R<u64>(e + 0x2c8);
        // (the engine's lookup made it already: its answer read without a second call, which would run a pending update again; else the lookup)
        const u64 made = texture != 0 && R<s32>(texture + 0x20) == 0 ? R<u64>(texture + 0x38) : 0;
        W<u64>(c + 0x980, made != 0 ? R<u64>(made + 0x48) : GpuView(rd, texture));
        images[i] = cand;
        const u32 count = static_cast<u32>(word >> 32), first = static_cast<u32>(word);
        draws.push_back({.at_draw = images[i].data(), .count = count, .first = first, .cb_object = cb_object, .cb_bytes = cbs[i].data(), .cb_size = cb_size});
        NativeDraw::DrawContextEffects(c, 1, count, first, 0, false); // (what the captured auto draw leaves)
    }
    st.verify_draws.fetch_add(n, std::memory_order_relaxed);
    // the compares (before the engine's end: ctx + 0x360 and the SRV range are still as the loop left them)
    u32 ctx_word = 0, block_word = 0, refs_word = 0;
    const u8* live = reinterpret_cast<const u8*>(ctx);
    if (std::memcmp(live, cand.data(), ItemCtxBytes) != 0) {
        u32 at = 0;
        while (at + 4 <= ItemCtxBytes && std::memcmp(live + at, cand.data() + at, 4) == 0) {
            at += 4;
        }
        ctx_word = 0x80000000u | at;
        st.verify_ctx_differs.fetch_add(1, std::memory_order_relaxed);
        u64 first = st.verify_first_offset.load(std::memory_order_relaxed);
        while (at < first && !st.verify_first_offset.compare_exchange_weak(first, at)) {
        }
    }
    if (n != 0 && std::memcmp(reinterpret_cast<const void*>(e + 0x240), block.data(), block.size()) != 0) {
        block_word = 1;
        st.verify_block_differs.fetch_add(1, std::memory_order_relaxed);
    }
    for (u32 i = 0; i < 6; ++i) { // the quirk: + 1 per slot that held a view (a view in two slots: + 2)
        if (v.views[i] == 0) {
            continue;
        }
        u64 expected = v.counts[i];
        for (u32 k = 0; k < 6; ++k) {
            expected += v.views[k] == v.views[i] ? 1 : 0;
        }
        if (R<u64>(v.views[i] + 8) != expected) {
            refs_word |= 1u << i;
        }
    }
    if (refs_word != 0) {
        st.verify_refs_differ.fetch_add(1, std::memory_order_relaxed);
    }
    if (v.records) {
        const u32 zero = 0;
        const u32 words[3][3] = {{0, ctx_word, zero}, {1, block_word, zero}, {2, refs_word, zero}};
        Z::C8ItemVerifyDraws(Z::C8PostElectricity, v.ref, draws.data(), static_cast<u32>(draws.size()), words, 3);
    }
}
nlohmann::json ElectricityReport() {
    ElecStats& st = Elec();
    const u64 first = st.verify_first_offset.load();
    return {{"port", {{"tails", st.port_tails.load()}, {"draws", st.port_draws.load()}, {"holders_made", st.holders_made.load()}, {"other_shape", st.other_shape.load()}}},
            {"verify", {{"tails", st.verify_tails.load()}, {"draws", st.verify_draws.load()}, {"ctx_differs", st.verify_ctx_differs.load()},
                        {"first_offset", first == ~0ull ? std::string{"none"} : fmt::format("{:#x}", first)},
                        {"last_block_differs", st.verify_block_differs.load()}, {"view_refcounts_differ", st.verify_refs_differ.load()}}}};
}
} // namespace

u64 PS4_SYSV_ABI ElectricityTail(GuestHooks::MidContext* c) {
    const int mode = ItemPortMode();
    if (mode == 0 || !Core::Vkb::On()) {
        return 0; // (the engine's tail: the displaced instruction runs)
    }
    const u64 e = c->r12, rd = c->rax;
    if (rd != R<u64>(Global(RenderDeviceGlobal)) || GhidraOf(R<u64>(e)) != ElecVtable || R<u64>(e + 0x2c0) == 0) {
        Elec().other_shape.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    const u64 slot1 = R<u64>(R<u64>(R<u64>(c->rbp - 0x2d0)) + 0x68);
    if (mode == 2) {
        ElectricityVerifyBegin(e, rd, slot1);
        return 0; // (the engine's tail is the reference; ElectricityTailEnd compares)
    }
    ElectricityPort(e, rd, slot1);
    c->r12 = R<u64>(rd + 0x2d8); // (the engine's end reads the context from r12)
    return Global(ElecTailResume);
}

u64 PS4_SYSV_ABI ElectricityTailEnd(GuestHooks::MidContext*) {
    if (t_elec.active) {
        ElectricityVerifyEnd();
    }
    return 0;
}

u64 PS4_SYSV_ABI LightCull(GuestHooks::MidContext* c) {
    SkyEnd(c); // S12's verify end sits at this address
    if (LegacyOn("LightCull") || !Core::Vkb::On()) {
        return 0; // the PS4 path needs the engine's EOP packet
    }
    const u64 view = c->r9, rd = c->rbx, sp = c->rsp;
    const auto previous_depth = [&] { return R<u64>(R<u64>(rd + 0x3a8) + 0x30); };
    if (R<u8>(sp + 0x9b) != 0) {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(ProOn))(rd);
        UnbindTargets(rd, previous_depth());
        SetRasterizer(rd, 0x3c28, 8);
        if (R<u32>(view + 0x720) != 0) {
            if (const u64 d = previous_depth(); d != 0) {
                DepthOnlyTarget(rd, d);
            }
            SetDefaultDepthStencil(rd);
            SetBlend(rd, 0x3ca8);
            ZPassRecord(rd, sp, view + 0x718, 0, 1);
        }
        if (R<u32>(view + 0x4e0) != 0) {
            if (const u64 d = previous_depth(); d != 0) {
                DepthOnlyTarget(rd, d);
            }
            SetDefaultDepthStencil(rd);
            SetBlend(rd, 0x3ca8);
            ZPassRecord(rd, sp, view + 0x4d8, 0, 1);
        }
        const u64 object = R<u64>(view + 0x290);
        Viewport(rd, R<u32>(object + 0x4c), R<u32>(object + 0x50));
        SetDefaultDepthStencil(rd);
        SetBlend(rd, 0x3d58);
        SetRasterizer(rd, (R<u8>(R<u64>(view + 0x448) + 0x300) & 4) == 0 ? 0x3c48 : 0x3c68, 8);
        {
            const u64 env = R<u64>(sp + 0xa0);
            const u64 ctx = R<u64>(rd + 0x2d8);
            W<u32>(ctx + 0x4484, 2);
            W<u64>(ctx + 0x4488, R<u64>(env + 0x60));
            W<u64>(ctx + 0x4490, R<u64>(env + 0x68));
            std::memset(reinterpret_cast<void*>(ctx + 0x4498), 0, 0x30);
            W<u8>(ctx + 0x44c8, 1);
            W<u64>(ctx + 0x44d0, previous_depth());
            W<u8>(ctx + 0x44d8, 1);
            W<u64>(ctx + 0x68, 0);
        }
        Topology(rd, 5);
        SetShader(R<u64>(rd + 0x2d8), 0x4698, R<u64>(rd + 0x698), 1);
        SetShader(R<u64>(rd + 0x2d8), 0x4690, R<u64>(rd + 0xa68), 2);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32)>(Global(DrawVertices))(R<u64>(rd + 0x2d8), 3, 0);
        UnbindTargets(rd, 0);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(ProOff))(rd);
        UnbindTargets(rd, 0);
        reinterpret_cast<Call2>(Global(EnvFinish))(R<u64>(rd + 0x3a8), R<u64>(rd + 0x2d8));
        s13_depth_flag.fetch_add(1, std::memory_order_relaxed);
    }
    for (u32 i = 0; i < R<u32>(view + 0x438); ++i) {
        const u64 item = R<u64>(R<u64>(view + 0x430) + 8ull * i);
        if ((R<u8>(item + 0x238) & 1) != 0) {
            ItemCensus("s13_item_50", item, 0x50, true, [&] { reinterpret_cast<Call2>(Virtual(item, 0x50))(item, view); });
            s13_callbacks.fetch_add(1, std::memory_order_relaxed);
        }
    }
    const u64 env_texture = R<u64>(sp + 0xd0);
    const u64 current_depth = R<u64>(R<u64>(R<u64>(rd + 0x3b0) + 0x50) + 0x48), prior_depth = R<u64>(R<u64>(R<u64>(rd + 0x3a8) + 0x50) + 0x48);
    UnbindTargets(rd, 0);
    if (Core::LightingOwn::GraphOn()) Core::LightingOwn::StartTiles(rd,view,env_texture);
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64, u64, u64)>(Global(0x01c98c50))(R<u64>(env_texture + 0x38), R<u64>(rd + 0x2d8), current_depth, prior_depth,
                                                                                         R<u64>(R<u64>(R<u64>(sp + 0xa0) + 0x38) + 0x48), R<u64>(sp + 0x60), view);
    if (Core::LightingOwn::GraphOn()) Core::LightingOwn::FinishTiles();
    {
        const u64 object = R<u64>(sp + 0x68);
        Viewport(rd, R<u32>(object + 0x4c), R<u32>(object + 0x50));
    }
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(0x0247e510))(R<u64>(rd + 0x2d8));
    AsyncLabelFor(R<u64>(sp + 0xd8));
    c->r12 = view;
    c->r13 = rd;
    s13_frames.fetch_add(1, std::memory_order_relaxed);
    return Global(0x01c626e4);
}

namespace {
/// The lighting target set L as the engine's OMSetRenderTargets (count at L + 0x80, at most 8) with `depth`; false when the count is over 8 (the engine's assert).
bool SetTargetList(u64 rd, u64 set, u64 depth) {
    const u32 count = R<u32>(set + 0x80);
    if (count >= 9) {
        return false;
    }
    const u64 ctx = R<u64>(rd + 0x2d8);
    W<u32>(ctx + 0x4484, count);
    std::memcpy(reinterpret_cast<void*>(ctx + 0x4488), reinterpret_cast<const void*>(set + 0x50), 8ull * count);
    std::memset(reinterpret_cast<void*>(ctx + 0x4488 + 8ull * count), 0, 8ull * (8 - count));
    W<u8>(ctx + 0x44c8, 1);
    W<u64>(ctx + 0x44d0, depth);
    W<u8>(ctx + 0x44d8, 1);
    return true;
}
} // namespace

u64 PS4_SYSV_ABI DeferredLighting(GuestHooks::MidContext* c) {
    if (LegacyOn("DeferredLighting")) {
        return 0;
    }
    const u64 view = c->r12, rd = c->r13, sp = c->rsp;
    const u64 lights = R<u64>(sp + 0xb8);
    if (R<u32>(lights + 0x80) >= 9) {
        return 0; // the engine's assert path
    }
    const u64 depth = R<u64>(R<u64>(rd + 0x3a8) + 0x48);
    W<u64>(sp + 0x380, lights + 0x50);
    SetTargetList(rd, lights, depth);
    const u64 scene = R<u64>(view + 0x448);
    const u64 t0 = R<u64>(scene + 0x240), t1 = R<u64>(scene + 0x248);
    W<u64>(sp + 0x368, t0);
    const u64 env_texture = reinterpret_cast<Call2>(Global(DefaultEnvTexture))(rd, R<u64>(view + 0x290));
    const u64 env = R<u64>(env_texture);
    W<u64>(sp + 0x3b0, t1);
    SetDefaultDepthStencil(rd);
    SetBlend(rd, 0x3ca8);
    SetRasterizer(rd, 0x3c18, 0);
    W<u64>(R<u64>(rd + 0x2d8) + 0x68, 0);
    Topology(rd, 5);
    const u32 second_list = R<u32>(view + 0x6d8);
    const auto* publishedExit=Core::GeometryOwn::On() ? Core::GeometryOwn::ExitFor(view) : nullptr;
    if (publishedExit ? publishedExit->Lit() : (R<u32>(view + 0x480) | second_list) != 0) {
        s14_lit.fetch_add(1, std::memory_order_relaxed);
        const u32 flags = R<u32>(scene + 0x300);
        const u32 b0 = flags & 1, b1 = flags & 2;
        const u64 current_depth = R<u64>(R<u64>(R<u64>(rd + 0x3b0) + 0x50) + 0x48);
        const bool compute = R<u32>(R<u64>(scene + 0x2c8) + 0x24) == 1;
        const auto gbuffer = [&](u32 k) { return R<u64>(R<u64>(env + 0x20 + 8ull * k) + 0x48); };
        const u64 holder7 = R<u64>(env_texture + 0x38);
        if (b1 == 0) {
            if (second_list != 0) {
                SetBlend(rd, 0x3cd0);
            }
            const u64 v_t0 = t0 != 0 ? GpuView(rd, t0) : 0, v_t1 = t1 != 0 ? GpuView(rd, t1) : 0;
            const u64 inputs[16] = {current_depth, gbuffer(0), gbuffer(1), gbuffer(2), gbuffer(3), 0, v_t0, v_t1,
                                    R<u64>(R<u64>(R<u64>(env_texture + 0x20) + 0x20) + 0x48), R<u64>(rd + 0x4448), R<u64>(rd + 0x4458), R<u64>(holder7 + 0x18),
                                    R<u64>(holder7 + 0x90), 0, 0, R<u64>(rd + 0x4060)};
            if (compute) {
                Core::LightingOwn::Start(rd,view,env_texture);
                const u32 shader = b0 * 2 + (second_list != 0 ? 4 : 0);
                const u64 buffers[10] = {R<u64>(rd + 0x2bc0), R<u64>(rd + 0x2d00), R<u64>(rd + 0x2db0), 0, R<u64>(rd + 0x2e10), R<u64>(rd + 0x3170),
                                         R<u64>(rd + 0x3240), R<u64>(rd + 0x34b0), R<u64>(rd + 0x3500), R<u64>(rd + 0x3640)};
                std::memcpy(reinterpret_cast<void*>(sp + 0x7c0), buffers, sizeof(buffers));
                const u64 ctx = R<u64>(rd + 0x2d8);
                reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, u64)>(Virtual(ctx, 0x28))(ctx, 0, 10, sp + 0x7c0);
                UnbindTargets(rd, 0);
                W<u64>(R<u64>(rd + 0x2d8) + 0x2098, R<u64>(R<u64>(lights + 0x20) + 0x50));
                std::memcpy(reinterpret_cast<void*>(R<u64>(rd + 0x2d8) + 0x1980), inputs, sizeof(inputs));
                W<u64>(R<u64>(rd + 0x2d8) + 0x4670, R<u64>(rd + 0x1008 + 0x10ull * shader));
                reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u32)>(Global(0x0248dec0))(R<u64>(rd + 0x2d8), R<u64>(holder7 + 0x78), 0xc);
                W<u64>(R<u64>(rd + 0x2d8) + 0x4670, R<u64>(rd + 0x1008 + 0x10ull * (shader + 1)));
                reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u32)>(Global(0x0248dec0))(R<u64>(rd + 0x2d8), R<u64>(holder7 + 0x78), 0);
                reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(0x0247e510))(R<u64>(rd + 0x2d8));
                W<u64>(R<u64>(rd + 0x2d8) + 0x2098, 0);
                SetTargetList(rd, lights, R<u64>(R<u64>(rd + 0x3a8) + 0x48));
                s14_first_compute.fetch_add(1, std::memory_order_relaxed);
            } else {
                SetShader(R<u64>(rd + 0x2d8), 0x4698, R<u64>(rd + 0x698), 1);
                SetShader(R<u64>(rd + 0x2d8), 0x4690, R<u64>(rd + 0x8e8 + 0x10ull * (b0 + 0x15)), 2);
                std::memcpy(reinterpret_cast<void*>(R<u64>(rd + 0x2d8) + 0x980), inputs, sizeof(inputs));
                reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32)>(Global(DrawVertices))(R<u64>(rd + 0x2d8), 3, 0);
                s14_first_pixel.fetch_add(1, std::memory_order_relaxed);
            }
            std::memset(reinterpret_cast<void*>(R<u64>(rd + 0x2d8) + 0x980), 0, 0x80);
            std::memset(reinterpret_cast<void*>(R<u64>(rd + 0x2d8) + 0x1980), 0, 0x80);
            SetBlend(rd, 0x3cd0);
        }
        // the second set
        const u64 v_t1 = t1 != 0 ? GpuView(rd, t1) : 0;
        // slots 0..20 (ctx + 0x1980 / + 0x980 .. + 0xa27): 7..16 are zero
        const u64 inputs[21] = {current_depth, gbuffer(0), gbuffer(1), gbuffer(2), gbuffer(3), 0, v_t1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
                                R<u64>(rd + 0x87e8), R<u64>(rd + 0x4460), R<u64>(holder7 + 0x38), R<u64>(rd + 0x4060)}; // slot 19: env set + 0x38 -> + 0x38 (one load, 0x01c632ca)
        u32 cs = 8, ps = 0x19;
        u64 special_views[10] = {};
        bool special = false;
        if ((b1 | b0) != 0) {
            const u64 object = R<u64>(view + 0x458);
            if (object != 0 && R<u32>(object + 0x270) == 3 && R<u32>(object + 0x258) == 7) {
                for (u32 k = 0; k < 7; ++k) {
                    special_views[k] = GpuView(rd, R<u64>(R<u64>(R<u64>(view + 0x458) + 0x250) + 8ull * k));
                }
                for (u32 k = 0; k < 3; ++k) {
                    special_views[7 + k] = GpuView(rd, R<u64>(R<u64>(R<u64>(view + 0x458) + 0x268) + 8ull * k));
                }
                special = true;
                const u64 ctx = R<u64>(rd + 0x2d8);
                if (compute) {
                    std::memcpy(reinterpret_cast<void*>(ctx + 0x1ac0), special_views, sizeof(special_views));
                    cs = 9;
                } else {
                    std::memcpy(reinterpret_cast<void*>(ctx + 0xac0), special_views, sizeof(special_views));
                    const u32 kind = R<u32>(scene + 0x290);
                    ps = kind == 2 ? 0x1c : (kind == 1 ? 0x1b : 0x1a);
                }
                s14_special.fetch_add(1, std::memory_order_relaxed);
            }
        }
        (void)special;
        if (compute) {
            UnbindTargets(rd, 0);
            W<u64>(R<u64>(rd + 0x2d8) + 0x2098, R<u64>(R<u64>(lights + 0x20) + 0x50));
            std::memcpy(reinterpret_cast<void*>(R<u64>(rd + 0x2d8) + 0x1980), inputs, sizeof(inputs));
            W<u64>(R<u64>(rd + 0x2d8) + 0x4670, R<u64>(rd + 0x1008 + 0x10ull * cs));
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, u32)>(Global(0x02479810))(R<u64>(rd + 0x2d8), (R<u32>(lights + 0x84) + 7) >> 3,
                                                                                          (R<u32>(lights + 0x88) + 7) >> 3, 1);
            W<u64>(R<u64>(rd + 0x2d8) + 0x2098, 0);
            SetTargetList(rd, lights, R<u64>(R<u64>(rd + 0x3a8) + 0x48));
            Core::LightingOwn::Finish();
            s14_second_compute.fetch_add(1, std::memory_order_relaxed);
        } else {
            SetShader(R<u64>(rd + 0x2d8), 0x4698, R<u64>(rd + 0x6a8), 1);
            SetShader(R<u64>(rd + 0x2d8), 0x4690, R<u64>(rd + 0x8e8 + 0x10ull * ps), 2);
            std::memcpy(reinterpret_cast<void*>(R<u64>(rd + 0x2d8) + 0x980), inputs, sizeof(inputs));
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32)>(Global(DrawVertices))(R<u64>(rd + 0x2d8), 3, 0);
            s14_second_pixel.fetch_add(1, std::memory_order_relaxed);
        }
        std::memset(reinterpret_cast<void*>(R<u64>(rd + 0x2d8) + 0x980), 0, 0xa8);
        std::memset(reinterpret_cast<void*>(R<u64>(rd + 0x2d8) + 0x1980), 0, 0xa8);
    }
    c->r14 = view;
    c->r13 = rd;
    c->r12 = env_texture;
    c->rdx = env;
    s14_frames.fetch_add(1, std::memory_order_relaxed);
    return Global(0x01c63c52);
}

u64 PS4_SYSV_ABI AmbientOcclusion(GuestHooks::MidContext* c) {
    // Close any abandoned S15 even if the new view has no shadowed volume.
    Core::FogOwn::BeginView();
    if (LegacyOn("AmbientOcclusion") || !Core::Vkb::On()) {
        return 0; // the PS4 path needs the engine's wait packet
    }
    const u64 view = c->r14, rd = c->r13, sp = c->rsp, env_texture = c->r12, env = c->rdx;
    const u64 scene = R<u64>(view + 0x448);
    if (R<u32>(view + 0x6c0) != 0 && (R<u8>(scene + 0x300) & 2) == 0) {
        SetDefaultDepthStencil(rd);
        SetBlend(rd, 0x3cd0);
        SetRasterizer(rd, 0x3c58, 0x10);
        W<u64>(R<u64>(rd + 0x2d8) + 0x68, 0);
        Topology(rd, 5);
        SetShader(R<u64>(rd + 0x2d8), 0x4698, R<u64>(rd + 0x698), 1);
        SetShader(R<u64>(rd + 0x2d8), 0x4690, R<u64>(rd + 0xa58), 2);
        const u64 t0 = R<u64>(sp + 0x368), t1 = R<u64>(sp + 0x3b0);
        const u64 v_t0 = t0 != 0 ? GpuView(rd, t0) : 0, v_t1 = t1 != 0 ? GpuView(rd, t1) : 0;
        const auto gbuffer = [&](u32 k) { return R<u64>(R<u64>(env + 0x20 + 8ull * k) + 0x48); };
        const u64 inputs[16] = {R<u64>(R<u64>(R<u64>(rd + 0x3b0) + 0x50) + 0x48), gbuffer(0), gbuffer(1), gbuffer(2), gbuffer(3), 0, v_t0, v_t1,
                                R<u64>(R<u64>(R<u64>(env_texture + 0x20) + 0x20) + 0x48), R<u64>(rd + 0x4448), R<u64>(rd + 0x4458), R<u64>(R<u64>(env_texture + 0x38) + 0x18),
                                0, 0, 0, R<u64>(rd + 0x4060)};
        std::memcpy(reinterpret_cast<void*>(R<u64>(rd + 0x2d8) + 0x980), inputs, sizeof(inputs));
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32)>(Global(DrawVertices))(R<u64>(rd + 0x2d8), 3, 0);
        std::memset(reinterpret_cast<void*>(R<u64>(rd + 0x2d8) + 0x980), 0, 0x80);
        s15_second_pass.fetch_add(1, std::memory_order_relaxed);
    }
    const u64 async_ctx = R<u64>(sp + 0xd8);
    const auto global_cbs = [&] {
        const u64 buffers[10] = {R<u64>(rd + 0x2bc0), R<u64>(rd + 0x2d00), R<u64>(rd + 0x2db0), 0, R<u64>(rd + 0x2e10), R<u64>(rd + 0x3170),
                                 R<u64>(rd + 0x3240), R<u64>(rd + 0x34b0), R<u64>(rd + 0x3500), R<u64>(rd + 0x3640)};
        std::memcpy(reinterpret_cast<void*>(sp + 0x7c0), buffers, sizeof(buffers));
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, u64)>(Virtual(async_ctx, 0x28))(async_ctx, 0, 10, sp + 0x7c0);
    };
    global_cbs();
    const u64 features = R<u64>(sp + 0xa8);
    if (static_cast<s8>(static_cast<u8>(features)) < 0) {
        reinterpret_cast<Call2>(Global(0x01ee43e0))(async_ctx, view);
        s15_ssao.fetch_add(1, std::memory_order_relaxed);
    }
    W<u32>(sp + 0x370, static_cast<u32>(features) & 0x40);
    // (rest bit 1: between two of its 30 steps a second the volume keeps its place in the history pair, and everything behind reads the last one)
    const auto fog_rests = [&] {
        static u64 last_holder = 0, last_shadowed = 0;
        static bool ran = false;
        static double due = 0;
        static std::chrono::steady_clock::time_point before{};
        const auto now = std::chrono::steady_clock::now();
        const double since = std::chrono::duration<double>(now - before).count();
        before = now;
        const u64 env = reinterpret_cast<Call2>(Global(DefaultEnvTexture))(rd, R<u64>(view + 0x290)), holder = env != 0 ? R<u64>(env + 0x50) : 0, shadowed = R<u64>(rd + 0x4410);
        const bool same = ran && holder == last_holder && shadowed == last_shadowed && R<s32>(view + 0xa4c) == -1;
        last_holder = holder, last_shadowed = shadowed, ran = holder != 0;
        due += since;
        constexpr double Step = 1.0 / 30;
        if ((Core::TestDelay::RestBits() & 1) != 0 && same && since < 0.25 && due < Step) {
            s15_rests.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
        due = std::clamp(due - Step, 0.0, Step);
        return false;
    };
    if ((features & 0x40) != 0 && !fog_rests()) {
        const u64 globals = R<u64>(Global(0x0689eed8));
        const u64 env2_texture = reinterpret_cast<Call2>(Global(DefaultEnvTexture))(rd, R<u64>(view + 0x290));
        const u64 h = R<u64>(env2_texture + 0x50);
        W<u32>(h + 0x14, R<s32>(view + 0xa4c) == -1 ? (R<u32>(h + 0x14) ^ 1) : 0);
        const auto history = [&](u32 index) { return R<u64>(h + 0x18 + 8ull * index); };
        const auto set_uav = [&](u64 value) {
            W<u64>(sp + 0x840, value);
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, u64, u64)>(Virtual(async_ctx, 0x48))(async_ctx, 0, 1, sp + 0x840, 0);
        };
        const auto dispatch = [&](u64 shader) {
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u32)>(Virtual(async_ctx, 0x38))(async_ctx, shader, 0, 0);
            const u64 size = R<u64>(h);
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, u32)>(Virtual(async_ctx, 0x58))(async_ctx, (static_cast<u32>(size) + 7) >> 3,
                                                                                               (static_cast<u32>(size >> 32) + 7) >> 3, 1);
        };
        const u64 shadowed = R<u64>(rd + 0x4410);
        if (shadowed == 0) {
            set_uav(R<u64>(history(R<u32>(h + 0x14)) + 0x50));
            dispatch(R<u64>(globals + 0x10e8));
            set_uav(0);
            s15_ao_plain.fetch_add(1, std::memory_order_relaxed);
        } else {
            for (u32 k = 0; k < 4; ++k) {
                W<u64>(sp + 0x860 + 8ull * k, GpuView(rd, R<u64>(rd + 0x4120 + 8ull * k)));
            }
            for (u32 k = 0; k < 4; ++k) {
                W<u64>(sp + 0x880 + 8ull * k, R<u64>(rd + 0x4188 + 8ull * k));
            }
            W<u64>(sp + 0x8a0, R<u64>(rd + 0x4450));
            W<u64>(sp + 0x8a8, R<u64>(rd + 0x4470));
            W<u64>(sp + 0x8b0, R<u64>(R<u64>(env2_texture + 0x38) + 0x68));
            W<u64>(sp + 0x8b8, 0);
            global_cbs();
            W<u64>(sp + 0x7c0, R<u64>(h + 0x40));
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, u64)>(Virtual(async_ctx, 0x28))(async_ctx, 0xc, 1, sp + 0x7c0);
            if (R<u32>(R<u64>(Global(EngineCore)) + 0x1bc) == 0) {
                if (R<u8>(Global(0x069f5528)) == 0 && reinterpret_cast<s32(PS4_SYSV_ABI*)(u64)>(Global(GuardAcquire))(Global(0x069f5528)) != 0) {
                    // the "_default_env" parameter set's id, looked up once (string 0x0259f7b0), released at exit like the engine's
                    const u32 hash = reinterpret_cast<u32(PS4_SYSV_ABI*)(u64)>(Global(0x01e45080))(Global(0x0259f7b0));
                    const u32 id = reinterpret_cast<u32(PS4_SYSV_ABI*)(u64, u32, u32, u32)>(Global(0x01e45240))(Global(0x0259f7b0), hash, 0xc, 0);
                    W<u32>(Global(0x069f5530), id);
                    reinterpret_cast<s32(PS4_SYSV_ABI*)(u64, u64, u64)>(Global(0x024bd8c8))(Global(0x012086b0), Global(0x069f5530), Global(0x027040d0));
                    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(GuardRelease))(Global(0x069f5528));
                }
                const u64 record = R<u64>(Global(0x02716248) + 32ull * R<u32>(Global(0x069f5530)));
                u64 chosen = (R<u8>(GuestTcb() - 0x38) & 1) != 0 ? record : 0;
                if ((R<u16>(record + 0x16) & 4) != 0) {
                    chosen = record;
                }
                const u64 parameters = R<u64>(chosen + 0x2b0);
                const float amplitude = R<float>(parameters + 0x2cc);
                const float x = static_cast<float>(R<u32>(h + 0x10)) * R<float>(parameters + 0x2d0);
                const float y = x * R<float>(Global(0x024f1544));
                using SinFn = float(PS4_SYSV_ABI*)(float, u32, u32);
                const float half = R<float>(Global(0x024f1530));
                W<float>(h + 0x30, reinterpret_cast<SinFn>(Global(0x024bda08))(x * R<float>(Global(0x024f1548)), 0, 0) * amplitude + half);
                W<float>(h + 0x34, reinterpret_cast<SinFn>(Global(0x024bda08))(half + y, 0, 0) * amplitude + half);
                W<u32>(h + 0x10, R<u32>(h + 0x10) + 1);
                s15_jitter.fetch_add(1, std::memory_order_relaxed);
            }
            UpdateBuffer(async_ctx, R<u64>(h + 0x40), h + 0x30);
            set_uav(R<u64>(history(R<u32>(h + 0x14)) + 0x50));
            W<u64>(sp + 0x8b8, R<u64>(history(R<u32>(h + 0x14) ^ 1) + 0x48));
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, u64)>(Virtual(async_ctx, 0x40))(async_ctx, 0, 12, sp + 0x860);
            u32 shader = 0x13;
            if ((shadowed >> 32) == 0 && static_cast<u32>(shadowed) - 1 < 4) {
                shader = static_cast<u32>(shadowed) + 0xe;
            }
            Core::NativeZPassGen::C8AoEdge(async_ctx, false); // (r3p15) the AO reads slot 0: its order after this frame's slot-0 unit (census / GPU edge)
            if (Core::C8::Verify::DownstreamOn() && Core::C8::Verify::WantConsumer(Core::C8::Verify::Consumer::Ao, 0)) [[unlikely]] {
                // (r3p11, G's r3g7) the S15 shadowed AO as a downstream consumer of the S1 slot: the dispatch as the async context holds it now (SRVs 0..11
                // from sp + 0x860, UAV 0 = the history, CB 12 updated), its shader given explicitly; the dual run goes ahead of the real dispatch
                const u64 size = R<u64>(h);
                Core::NativeZPassGen::C8AoDownstream(async_ctx, R<u64>(globals + 0x1008 + 0x10ull * shader), (static_cast<u32>(size) + 7) >> 3,
                                                     (static_cast<u32>(size >> 32) + 7) >> 3, R<u64>(history(R<u32>(h + 0x14)) + 0x50), R<u64>(rd + 0x4188),
                                                     R<u64>(history(R<u32>(h + 0x14)) + 0x48));
            }
            {   // (M4 fog, TLG_M4_FOG: the shader set as the game sets it, then the volume's dispatch ours or the game's)
                const u64 fog_cs = R<u64>(globals + 0x1008 + 0x10ull * shader);
                reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u32)>(Virtual(async_ctx, 0x38))(async_ctx, fog_cs, 0, 0);
                const u64 size = R<u64>(h);
                const u32 gx = (static_cast<u32>(size) + 7) >> 3, gy = (static_cast<u32>(size >> 32) + 7) >> 3;
                if (!Core::FogOwn::Volume(rd, async_ctx, env2_texture, fog_cs, reinterpret_cast<const u64*>(sp + 0x860), gx, gy)) {
                    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, u32)>(Virtual(async_ctx, 0x58))(async_ctx, gx, gy, 1);
                }
                Core::FogOwn::VolumeDone();
            }
            Core::NativeZPassGen::C8AoEdge(async_ctx, true);
            set_uav(0);
            W<u64>(sp + 0x860, 0);
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, u64)>(Virtual(async_ctx, 0x40))(async_ctx, 0, 1, sp + 0x860);
            s15_ao_shadowed.fetch_add(1, std::memory_order_relaxed);
        }
    }
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Virtual(async_ctx, 0x78))(async_ctx);
    const u64 label = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64)>(Virtual(async_ctx, 0xa8))(async_ctx);
    LabelWait(label);
    c->r13 = rd;
    c->r8 = view;
    s15_frames.fetch_add(1, std::memory_order_relaxed);
    return Global(0x01c64680);
}

u64 PS4_SYSV_ABI ForwardPasses(GuestHooks::MidContext* c) {
    if (LegacyOn("ForwardPasses") || !Core::Vkb::On()) {
        return 0; // the PS4 path needs the engine's EOP packet
    }
    // The stage starts right after the engine's shadow-view compute call: the engine makes that call itself, with its own five
    // arguments (a hand-written copy here dropped the fifth, the view). The engine copies the view from r8 into rbx before the call
    // and keeps it there: r8 is set by the previous stage on our path (its c->r8) or by the engine's own code on its path.
    const u64 rd = c->r13, view = c->rbx, sp = c->rsp;
    const u64 env_texture = R<u64>(sp + 0xd0);
    const auto lod_bias = [&] {
        if (R<u64>(rd + 0x8930) != 0) {
            const float bias = R<u32>(Global(ProFrameParity)) != 0 ? R<float>(Global(0x024f1530)) : R<float>(Global(0x024f152c));
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float)>(Global(ProLodBias))(R<u64>(rd + 0x2d8), bias);
        }
    };
    lod_bias();
    const u64 env = R<u64>(sp + 0xa0);
    const u64 first = R<u64>(R<u64>(sp + 0x380));
    const u64 velocity = R<u64>(R<u64>(rd + 0x8920 + 8ull * R<u32>(rd + 0x8918)) + 0x60);
    SetDefaultDepthStencil(rd);
    SetRasterizer(rd, 0x3c38, 0);
    const auto forward = [&](u64 depth_field, u64 list) {
        SetBlend(rd, 0x3ca8);
        const u64 ctx = R<u64>(rd + 0x2d8);
        W<u32>(ctx + 0x4484, 6);
        W<u64>(ctx + 0x4488, first);
        std::memcpy(reinterpret_cast<void*>(ctx + 0x4490), reinterpret_cast<const void*>(env + 0x50), 0x20);
        W<u64>(ctx + 0x44b0, velocity);
        std::memset(reinterpret_cast<void*>(ctx + 0x44b8), 0, 0x10);
        W<u8>(ctx + 0x44c8, 1);
        W<u64>(ctx + 0x44d0, R<u64>(R<u64>(rd + 0x3b0) + depth_field));
        W<u8>(ctx + 0x44d8, 1);
        const bool capture=Core::GeometryCapture::On();
        if (capture) Core::GeometryCapture::ForwardBoundary(rd,view,depth_field==0x30,false);
        const bool leading=depth_field==0x48 && Core::GeometryOwn::LeadingOn();
        if(leading) Core::GeometryOwn::BeginLeading(rd,view,env_texture);
        const bool checkColour=depth_field==0x30 && Core::GeometryOwn::ForwardColourOn();
        if (!checkColour || !Core::GeometryOwn::BeginForwardColour(rd,view,env_texture)) {
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u64, u32)>(Global(0x01c779a0))(rd, env_texture, view, list, 0);
            if (checkColour) Core::GeometryOwn::EndForwardColour();
            if(leading) Core::GeometryOwn::EndLeading();
        }
        if (capture) Core::GeometryCapture::ForwardBoundary(rd,view,depth_field==0x30,true);
        s16_forward.fetch_add(1, std::memory_order_relaxed);
    };
    if (R<u32>(view + 0x708) != 0) {
        forward(0x48, R<u64>(sp + 0x50));
    }
    if (R<u32>(view + 0x768) != 0) {
        forward(0x30, R<u64>(sp + 0x80));
    }
    W<u64>(sp + 0x3c0, view);
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(ProOff))(rd);
    reinterpret_cast<Call2>(Global(EnvFinish))(R<u64>(rd + 0x3b0), R<u64>(rd + 0x2d8));
    {
        const u64 label = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64)>(Global(0x02476350))(R<u64>(R<u64>(Global(0x06b03558)) + 0x10238), 8, 0x40);
        W<u64>(label, 0x11);
        NativeDraw::GraphicsLabelFence(label & 0xfffffffff8ull);
        W<u64>(sp + 0x3b0, label);
    }
    const u64 current = R<u64>(rd + 0x3b0);
    const u64 depth_view = R<u64>(R<u64>(current + 0x50) + 0x48);
    const u64 features = R<u64>(sp + 0xa8);
    const u32 flags = R<u32>(R<u64>(sp + 0x88) + 0x300);
    W<u32>(sp + 0x368, flags & 2);
    if ((flags & 2) == 0) {
        lod_bias();
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64, u64, u32)>(Global(0x01c782a0))(rd, env_texture, R<u64>(sp + 0xb8), R<u64>(R<u64>(rd + 0x3b0) + 0x48),
                                                                                                  view, depth_view, 0);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(ProOff))(rd);
        s16_fullscreen.fetch_add(1, std::memory_order_relaxed);
    }
    c->r13 = rd;
    c->r14 = depth_view;
    c->rbx = features;
    c->r12 = env_texture;
    c->r15 = view;
    s16_frames.fetch_add(1, std::memory_order_relaxed);
    return Global(0x01c64abc);
}

namespace {
/// The 4 shadow slots' light indices (S17a): -1, then each view light's index on the shadowed slot that holds the same light object.
void FogShadowSlots(u64 rd, u64 view, u64 out) {
    for (u32 k = 0; k < 4; ++k) {
        W<u32>(out + 4ull * k, 0xffffffffu);
    }
    const u32 lights = R<u32>(view + 0x2d0);
    for (u32 i = 0; i < lights; ++i) {
        const u64 slots = R<u64>(rd + 0x4400);
        const u32 count = static_cast<u32>(slots);
        const u64 light = R<u64>(R<u64>(view + 0x2c8) + 0x1d8 + 0x1f0ull * static_cast<s32>(i));
        for (u32 s = 0; s < count; ++s) {
            const u64 record = R<u64>(rd + 0x41f0 + 0x10ull * R<u32>(rd + 0x43f0 + 4ull * s));
            if (light == R<u64>(R<u64>(record + 0x2c8) + 0x1d8)) {
                if (((static_cast<u32>(slots >> 32) >> (s & 31)) & 1) != 0) {
                    W<u32>(out + 4ull * s, i);
                    s17_lit_slots.fetch_add(1, std::memory_order_relaxed);
                }
                break;
            }
        }
    }
}
/// The fog constant block from the frame block and the view settings; `dst` stands for V + 0x310. Returns the sample count.
s32 FogBlock(u64 dst, u64 block, u64 settings, u32 shadowed) {
    const auto at = [&](u32 offset) { return dst + offset - 0x310; };
    std::memcpy(reinterpret_cast<void*>(dst), reinterpret_cast<const void*>(block), 0x1140);
    std::memcpy(reinterpret_cast<void*>(at(0x390)), reinterpret_cast<const void*>(settings + 0x90), 0x10);
    std::memcpy(reinterpret_cast<void*>(at(0x3a0)), reinterpret_cast<const void*>(settings + 0xb0), 0x10);
    W<u32>(at(0x3ac), R<u32>(settings + 0xa0));
    std::memcpy(reinterpret_cast<void*>(at(0x3c0)), reinterpret_cast<const void*>(settings + 0xc0), 0x10);
    {
        const u32 packed = R<u32>(settings + 0xd4);
        const u32 lanes[4] = {R<u8>(settings + 0xd6), R<u8>(settings + 0xd5), packed, packed >> 24};
        for (u32 k = 0; k < 4; ++k) {
            const s32 value = static_cast<s32>(lanes[k] & R<u32>(Global(0x02523970) + 4ull * k));
            W<float>(at(0x3e0) + 4ull * k, static_cast<float>(value) * R<float>(Global(0x02523980) + 4ull * k));
        }
    }
    {
        const float x = R<float>(settings + 0xe0), y = R<float>(settings + 0xe4), z = R<float>(settings + 0xe8);
        const float length = std::sqrt(y * y + x * x + z * z);
        float nx = 0.0f, ny = 0.0f, nz = 0.0f;
        u32 w = 0;
        if (static_cast<double>(length) > R<double>(Global(0x025389a8))) {
            const float inverse = R<float>(Global(0x024f151c)) / length;
            nx = inverse * x;
            ny = inverse * y;
            nz = inverse * z;
            w = R<u32>(settings + 0xec);
        }
        W<float>(at(0x3f0), nx);
        W<float>(at(0x3f4), ny);
        W<float>(at(0x3f8), nz);
        W<u32>(at(0x3fc), w);
    }
    const s32 samples = static_cast<s32>(R<float>(block + 0x9c));
    W<s32>(at(0x3b4), samples);
    W<u32>(at(0x3b8), 0);
    W<u32>(at(0x3bc), R<u32>(settings + 0xd0));
    for (u32 k = 0; k < 4; ++k) {
        const bool on = (shadowed & R<u32>(Global(0x02523990) + 4ull * k)) != 0;
        W<u32>(at(0x3d0) + 4ull * k, on ? R<u32>(Global(0x02523930) + 4ull * k) : 0);
    }
    return samples;
}
bool FogVerifyOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_RS_VERIFY"); return e != nullptr && std::string{e}.find("s17") != std::string::npos; }();
    return on;
}
std::atomic<u64> s17_verify_frames{0}, s17_verify_words{0}, s17_verify_differ{0}, s17_verify_first{0xffffffffull};
} // namespace

u64 PS4_SYSV_ABI FogConstants(GuestHooks::MidContext* c) {
    if (LegacyOn("FogConstants")) {
        return 0;
    }
    const u64 rd = c->r13, sp = c->rsp, features = c->rbx, env_texture = c->r12, depth_view = c->r14;
    const bool debug = R<u32>(sp + 0xb4) != 0;
    if (FogVerifyOn()) {
        // ours from frame N against the engine's V + 0x310 of frame N, read before frame N + 1 writes it
        static std::vector<u8> ours(0x1140);
        static u64 pending = 0;
        if (pending != 0) {
            for (u32 k = 0; k < 0x1140 / 4; ++k) {
                u32 a;
                std::memcpy(&a, ours.data() + 4 * k, 4);
                if (a != R<u32>(pending + 0x310 + 4ull * k)) {
                    s17_verify_differ.fetch_add(1, std::memory_order_relaxed);
                    if (0x310ull + 4 * k < s17_verify_first.load()) {
                        s17_verify_first.store(0x310ull + 4 * k);
                    }
                }
            }
            s17_verify_words.fetch_add(0x1140 / 4, std::memory_order_relaxed);
            s17_verify_frames.fetch_add(1, std::memory_order_relaxed);
            pending = 0;
        }
        if ((features & 1) != 0 && !debug) {
            const u64 dst = reinterpret_cast<u64>(ours.data());
            FogBlock(dst, R<u64>(R<u64>(sp + 0xc8) + 0x31ef0), R<u64>(sp + 0xc0), R<u32>(rd + 0x4404));
            FogShadowSlots(rd, R<u64>(sp + 0x3c0), dst + 0xf0);
            pending = R<u64>(env_texture + 0x48);
        }
        return 0;
    }
    W<u32>(sp + 0x330, static_cast<u32>(features) & 1);
    s17_frames.fetch_add(1, std::memory_order_relaxed);
    if ((features & 1) == 0 || debug) {
        c->rcx = debug ? 1 : 0;
        c->rdx = 0;
        return Global(0x01c65e8e);
    }
    W<u8>(sp + 0x270, 0);
    W<u64>(sp + 0x280, depth_view);
    UnbindTargets(rd, 0);
    const u64 frame = R<u64>(sp + 0xc8);
    FogShadowSlots(rd, R<u64>(sp + 0x3c0), R<u64>(frame + 0x31ef0) + 0xf0);
    {
        const u64 size = R<u64>(R<u64>(rd + 0x3b0) + 0x60);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32)>(Global(0x01c7e430))(rd, static_cast<u32>(size), static_cast<u32>(size >> 32));
        const u64 shadow_size = R<u64>(rd + 0x4090);
        Core::OcclusionOwn::Arm(rd, env_texture); // (M4, TLG_M4_AO: this downsample is the occlusion stage's first command)
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u32, u32)>(Global(0x01c6fd40))(rd, R<u64>(rd + 0x40b8), R<u64>(R<u64>(R<u64>(rd + 0x3b0) + 0x50) + 0x48),
                                                                                         static_cast<u32>(shadow_size), static_cast<u32>(shadow_size >> 32));
        Core::OcclusionOwn::HalfDepthDone();
    }
    const u64 env = R<u64>(env_texture);
    const u64 fog = R<u64>(env_texture + 0x48);
    const u64 settings = R<u64>(sp + 0xc0);
    const u64 ctx = R<u64>(rd + 0x2d8);
    W<u64>(sp + 0x3c8, rd);
    W<u64>(sp + 0x380, R<u64>(rd + 0x40c8));
    W<u64>(sp + 0x2d0, R<u64>(rd + 0x4060));
    W<u64>(sp + 0x340, R<u64>(R<u64>(env + 0x20) + 0x48));
    W<u64>(sp + 0x310, R<u64>(R<u64>(R<u64>(rd + 0x3a8) + 0x50) + 0x48));
    W<u64>(sp + 0x2c0, R<u64>(rd + 0x4448));
    const u32 shadowed = R<u32>(rd + 0x4404);
    W<u32>(sp + 0x320, shadowed);
    W<u64>(sp + 0x2e0, R<u64>(R<u64>(env + 0x38) + 0x48));
    W<u64>(sp + 0x2b0, R<u64>(R<u64>(R<u64>(env_texture + 0x20) + 0x20) + 0x48));
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32)>(Global(0x01c95b90))(fog + 0x300, R<u32>(settings + 0xf0));
    W<u32>(ctx + 0x4484, 1);
    std::memset(reinterpret_cast<void*>(ctx + 0x4488), 0, 0x40);
    W<u8>(ctx + 0x44c8, 1);
    W<u64>(ctx + 0x44d0, 0);
    W<u8>(ctx + 0x44d8, 1);
    W<u64>(sp + 0x2a0, ctx + 0x4490);
    W<u64>(sp + 0x250, ctx + 0x4488);
    const s32 samples = FogBlock(fog + 0x310, R<u64>(frame + 0x31ef0), settings, shadowed);
    W<s32>(sp + 0x260, samples);
    UpdateBuffer(ctx, R<u64>(fog + 0x1450), fog + 0x310);
    c->r13 = ctx;
    c->r14 = fog;
    c->rbx = static_cast<u32>(samples);
    s17_fog.fetch_add(1, std::memory_order_relaxed);
    return FogPasses(c); // 0x01c650a3 takes no hook (a branch at + 2)
}

namespace {
/// Drops a 64-bit counted engine object in `slot` (virtual + 0x10 on the last reference) and clears the slot.
void ReleaseSlot64(u64 slot) {
    const u64 object = R<u64>(slot);
    if (object == 0) {
        return;
    }
    if (__atomic_fetch_sub(reinterpret_cast<u64*>(object + 8), 1ull, __ATOMIC_SEQ_CST) == 1) {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Virtual(object, 0x10))(object);
    }
    W<u64>(slot, 0);
}
/// The fog tile texture (w x h) with its render target view, and the tile buffer with its SRV and UAV.
void FogTileResources(u64 rd, u64 sp, u64 fog, u32 w, u32 h, u32 tiles) {
    const u64 texture = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64)>(Global(0x024bd918))(0x68);
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(0x01c80b60))(texture);
    std::memset(reinterpret_cast<void*>(texture + 0x20), 0, 0x18);
    std::memset(reinterpret_cast<void*>(texture + 0x40), 0, 0x20);
    W<u64>(texture, Global(0x026e74c0));
    W<u64>(texture + 0x60, 0);
    W<u64>(fog + 0x1478, texture);
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, u32, u32, u32, u64, u64, u64, u64, u64, u64, u64)>(Global(0x01c96220))(texture, w, h, 0, 1, 0xa8, 0x3d, 0x3d,
                                                                                                                         0, 1, 1, 0, 0);
    const u64 resource = R<u64>(texture + 0x40);
    const u64 view = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64)>(Global(0x024bd918))(0x98);
    W<u64>(view + 0x08, 1);
    W<u32>(view + 0x18, 0x16);
    W<u64>(view + 0x10, __atomic_fetch_add(reinterpret_cast<u64*>(Global(0x067d6b28)), 1ull, __ATOMIC_SEQ_CST));
    W<u64>(view + 0x20, 0);
    W<u64>(view + 0x28, 0xffffffff00000000ull);
    __atomic_fetch_add(reinterpret_cast<u64*>(R<u64>(Global(0x06b03558)) + 0x10090), 1ull, __ATOMIC_SEQ_CST);
    std::memset(reinterpret_cast<void*>(view + 0x30), 0, 0x10);
    W<u64>(view, Global(0x026fe3b0));
    W<u64>(view + 0x30, resource);
    __atomic_fetch_add(reinterpret_cast<u64*>(resource + 8), 1ull, __ATOMIC_SEQ_CST);
    W<u64>(view + 0x40, 0x40000003dull);
    W<u32>(view + 0x48, 0);
    W<u64>(view + 0x4c, R<u64>(sp + 0x860));
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(0x02491080))(view);
    W<u64>(texture + 0x60, view);
    ReleaseSlot64(fog + 0x1480);
    ReleaseSlot64(fog + 0x1488);
    ReleaseSlot64(fog + 0x1490);
    const u32 bytes = tiles * 0x20;
    W<u32>(sp + 0x820, 0x40);
    W<u32>(sp + 0x824, 1);
    W<u32>(sp + 0x840, 0x40);
    W<u32>(sp + 0x844, 1);
    W<u32>(sp + 0x828, 0);
    W<u32>(sp + 0x848, 0);
    W<u32>(sp + 0x7c0, bytes);
    W<u32>(sp + 0x7d4, 1);
    W<u32>(sp + 0x84c, bytes);
    std::memcpy(reinterpret_cast<void*>(sp + 0x7c4), reinterpret_cast<const void*>(Global(0x025239a0)), 0x10);
    W<u32>(sp + 0x82c, bytes);
    W<u32>(sp + 0x850, 0);
    reinterpret_cast<s32(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Global(0x0246ddd0))(R<u64>(rd + 0x2c8), sp + 0x7c0, 0, fog + 0x1480);
    const auto failed = [&](s32 hr, u32 line) {
        if (hr < 0) {
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u32, s32)>(Global(0x01209040))(sp + 0x860, Global(0x0258eade), Global(0x025909dd), line, hr);
            s17b_errors.fetch_add(1, std::memory_order_relaxed);
        }
    };
    failed(reinterpret_cast<s32(PS4_SYSV_ABI*)(u64, u64, u64)>(Global(0x02493620))(R<u64>(fog + 0x1480), sp + 0x820, fog + 0x1488), 0x209);
    failed(reinterpret_cast<s32(PS4_SYSV_ABI*)(u64, u64, u64)>(Global(0x024999e0))(R<u64>(fog + 0x1480), sp + 0x840, fog + 0x1490), 0x20a);
    s17b_rebuilds.fetch_add(1, std::memory_order_relaxed);
}
} // namespace

u64 PS4_SYSV_ABI FogPasses(GuestHooks::MidContext* c) {
    if (LegacyOn("FogPasses")) {
        Core::OcclusionOwn::Abandon();
        return 0;
    }
    // M4 (TLG_M4_AO, default off): each of the stage's six commands below is ours when the occlusion stage planned the frame (occlusion_live/own.h);
    // the context writes around them stay, so the context is left as the game's own stage leaves it. A refusal hands that command and the rest to the game.
    using OcclusionStep = Core::OcclusionOwn::Step;
    const u64 g = c->r13, fog = c->r14, sp = c->rsp;
    const s32 samples = Core::OcclusionOwn::ReferenceSamples(static_cast<s32>(c->rbx));
    const u64 rd = R<u64>(sp + 0x3c8);
    using Set = void(PS4_SYSV_ABI*)(u64, u32, u32, u64);
    using SetUav = void(PS4_SYSV_ABI*)(u64, u32, u32, u64, u64);
    using SetCs = void(PS4_SYSV_ABI*)(u64, u64, u64, u64);
    using Dispatch = void(PS4_SYSV_ABI*)(u64, u32, u32, u32);
    const auto srvs = [&](u32 count, u64 list) { reinterpret_cast<Set>(Virtual(g, 0x40))(g, 0, count, list); };
    const auto uavs = [&](u32 count, u64 list) { reinterpret_cast<SetUav>(Virtual(g, 0x48))(g, 0, count, list, 0); };
    const auto shader = [&](u64 cs) { reinterpret_cast<SetCs>(Virtual(g, 0x38))(g, cs, 0, 0); };
    const auto dispatch = [&](u32 x, u32 y) { reinterpret_cast<Dispatch>(Virtual(g, 0x50))(g, x, y, 1); };
    if (samples > 0) {
        const u32 screen = R<u32>(Global(0x069b1820));
        const u32 w = (screen >> 1) & 0x7fff, h = screen >> 17;
        const u32 tiles_x = (w + 0x1f) >> 5, tiles_y = (h + 0x1f) >> 5;
        W<u32>(sp + 0x230, tiles_x);
        W<u32>(sp + 0x220, tiles_y);
        const u64 tile = R<u64>(fog + 0x1478);
        if (tile == 0 || R<u32>(tile + 0x2c) != w || R<u32>(tile + 0x30) != h) {
            FogTileResources(rd, sp, fog, w, h, tiles_x * tiles_y);
        }
        Core::OcclusionOwn::Begin(rd, fog, R<u64>(sp + 0xd0), samples, R<u32>(sp + 0x320));
        W<u64>(sp + 0x240, fog + 0x1490);
        W<u64>(sp + 0x290, fog + 0x1488);
        W<u64>(sp + 0x820, R<u64>(fog + 0x1450));
        reinterpret_cast<Set>(Virtual(g, 0x28))(g, 2, 1, sp + 0x820);
        W<u64>(sp + 0x860, R<u64>(sp + 0x380));
        W<u64>(sp + 0x868, R<u64>(sp + 0x340));
        std::memcpy(reinterpret_cast<void*>(sp + 0x870), reinterpret_cast<const void*>(fog + 0x1498), 0x10);
        W<u64>(sp + 0x880, 0);
        srvs(5, sp + 0x860);
        W<u64>(sp + 0x7c0, R<u64>(R<u64>(fog + 0x1478) + 0x50));
        W<u64>(sp + 0x7c8, R<u64>(fog + 0x1490));
        uavs(2, sp + 0x7c0);
        shader(R<u64>(rd + 0x1818));
        if (!Core::OcclusionOwn::Issue(OcclusionStep::TileCull)) {
            dispatch(tiles_x, tiles_y);
        }
        W<u64>(sp + 0x7c8, 0);
        W<u64>(sp + 0x880, R<u64>(fog + 0x1488));
        uavs(2, sp + 0x7c0);
        srvs(5, sp + 0x860);
        shader(R<u64>(rd + 0x1808));
        if (!Core::OcclusionOwn::Issue(OcclusionStep::Capsules)) {
            dispatch((((w + 1) >> 1) + 7) >> 3, (((h + 1) >> 1) + 7) >> 3);
        }
        std::memset(reinterpret_cast<void*>(sp + 0x860), 0, 0x28);
        srvs(5, sp + 0x860);
        std::memset(reinterpret_cast<void*>(sp + 0x7c0), 0, 0x10);
        uavs(2, sp + 0x7c0);
        s17b_march.fetch_add(1, std::memory_order_relaxed);
    }
    Core::OcclusionOwn::Begin(rd, fog, R<u64>(sp + 0xd0), samples, R<u32>(sp + 0x320)); // The zero-sample branch selects pixel program 100 below.
    const auto viewport_of = [&](u64 object) { Viewport(rd, R<u32>(object + 0x2c), R<u32>(object + 0x30)); };
    const auto one_target = [&](u64 target) {
        W<u32>(g + 0x4484, 1);
        W<u64>(g + 0x4488, target);
        std::memset(reinterpret_cast<void*>(g + 0x4490), 0, 0x38);
        W<u8>(g + 0x44c8, 1);
        W<u64>(g + 0x44d0, 0);
        W<u8>(g + 0x44d8, 1);
    };
    const u64 tile_view = R<u64>(fog + 0x1478) != 0 ? R<u64>(R<u64>(fog + 0x1478) + 0x48) : 0;
    // the half-res pass
    W<u64>(g + 0x290, R<u64>(fog + 0x1450));
    W<u64>(g + 0x310, R<u64>(fog + 0x1450));
    viewport_of(R<u64>(fog + 0x1460));
    one_target(R<u64>(R<u64>(fog + 0x1460) + 0x60));
    if (R<u64>(g + 0x46c8) != R<u64>(rd + 0x3bf8)) {
        W<u64>(g + 0x46c8, R<u64>(rd + 0x3bf8));
        W<u8>(g + 0x46d8, 1);
    }
    SetBlend(rd, 0x3ca8);
    SetRasterizer(rd, 0x3c10, 0);
    W<u64>(g + 0x68, 0);
    Topology(rd, 5);
    SetShader(g, 0x4698, R<u64>(rd + 0x838), 1);
    SetShader(g, 0x4690, R<u64>(rd + 0xef8), 2);
    W<u64>(sp + 0x290, tile_view);
    {
        const u64 inputs[9] = {R<u64>(sp + 0x380), R<u64>(sp + 0x340), tile_view, R<u64>(sp + 0x2b0), R<u64>(sp + 0x2e0), R<u64>(sp + 0x2d0), R<u64>(sp + 0x2c0), 0,
                               R<u64>(sp + 0x310)};
        std::memcpy(reinterpret_cast<void*>(g + 0x980), inputs, sizeof(inputs));
    }
    if (!Core::OcclusionOwn::Issue(OcclusionStep::Screen)) {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32)>(Global(DrawVertices))(g, 3, 0);
    }
    W<u32>(g + 0x4484, 1);
    std::memset(reinterpret_cast<void*>(g + 0x4488), 0, 0x40);
    W<u8>(g + 0x44c8, 1);
    W<u64>(g + 0x44d0, 0);
    W<u8>(g + 0x44d8, 1);
    // the two blurs
    {
        const u64 half = R<u64>(fog + 0x1460), blur = R<u64>(fog + 0x1468);
        const u32 x = (R<u32>(half + 0x2c) + 7) >> 3, y = (R<u32>(half + 0x30) + 7) >> 3;
        W<u64>(sp + 0x840, 0);
        uavs(1, sp + 0x840);
        W<u64>(sp + 0x860, R<u64>(half + 0x48));
        W<u64>(sp + 0x868, R<u64>(half + 0x48));
        srvs(2, sp + 0x860);
        W<u64>(sp + 0x840, R<u64>(blur + 0x50));
        uavs(1, sp + 0x840);
        shader(R<u64>(rd + 0x13e8));
        if (!Core::OcclusionOwn::Issue(OcclusionStep::BlurX)) {
            dispatch(x, y);
        }
        W<u64>(sp + 0x840, 0);
        uavs(1, sp + 0x840);
        W<u64>(sp + 0x860, R<u64>(blur + 0x48));
        W<u64>(sp + 0x868, R<u64>(blur + 0x48));
        srvs(2, sp + 0x860);
        W<u64>(sp + 0x840, R<u64>(half + 0x50));
        uavs(1, sp + 0x840);
        shader(R<u64>(rd + 0x13f8));
        if (!Core::OcclusionOwn::Issue(OcclusionStep::BlurY)) {
            dispatch(x, y);
        }
        shader(0);
        W<u64>(sp + 0x840, 0);
        uavs(1, sp + 0x840);
        std::memset(reinterpret_cast<void*>(sp + 0x860), 0, 0x10);
        srvs(2, sp + 0x860);
    }
    // the composite
    viewport_of(R<u64>(fog + 0x1470));
    one_target(R<u64>(R<u64>(fog + 0x1470) + 0x60));
    {
        const u64 inputs[9] = {R<u64>(sp + 0x380), R<u64>(sp + 0x340), tile_view, R<u64>(sp + 0x2b0), R<u64>(sp + 0x2e0), R<u64>(sp + 0x2d0), R<u64>(sp + 0x2c0),
                               R<u64>(R<u64>(fog + 0x1460) + 0x48), R<u64>(sp + 0x310)};
        std::memcpy(reinterpret_cast<void*>(g + 0x980), inputs, sizeof(inputs));
    }
    SetShader(g, 0x4698, R<u64>(rd + 0x838), 1);
    {
        const u32 index = samples > 0 ? (0x62u | (R<u32>(sp + 0x320) != 0 ? 1u : 0u)) : 100u;
        SetShader(g, 0x4690, R<u64>(rd + 0x8e8 + 0x10ull * index), 2);
    }
    if (!Core::OcclusionOwn::Issue(OcclusionStep::Lighting)) {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32)>(Global(DrawVertices))(g, 3, 0);
    }
    std::memset(reinterpret_cast<void*>(g + 0x980), 0, 0x48);
    W<u64>(g + 0x290, R<u64>(rd + 0x2db0));
    W<u64>(g + 0x310, R<u64>(rd + 0x2db0));
    {
        const u64 env = R<u64>(sp + 0xa0);
        Viewport(rd, R<u32>(env + 0x84), R<u32>(env + 0x88));
    }
    c->r13 = rd;
    c->r14 = R<u64>(sp + 0x280);
    c->rbx = R<u64>(sp + 0xa8);
    c->r12 = R<u64>(sp + 0xd0);
    c->rcx = R<u8>(sp + 0x270);
    c->rdx = 1;
    Core::OcclusionOwn::End();
    s17b_frames.fetch_add(1, std::memory_order_relaxed);
    return Global(0x01c65e8e);
}

u64 PS4_SYSV_ABI FogApply(GuestHooks::MidContext* c) {
    if (LegacyOn("FogApply")) {
        return 0;
    }
    const u64 rd = c->r13, sp = c->rsp, e = c->r12, depth_view = c->r14;
    const u32 features = static_cast<u32>(c->rbx);
    const bool debug = static_cast<u8>(c->rcx) != 0;
    W<u32>(sp + 0x340, static_cast<u32>(c->rdx));
    s18a_frames.fetch_add(1, std::memory_order_relaxed);
    if ((features & 0x41) == 0 || debug) {
        reinterpret_cast<Call2>(Global(0x01c7f9c0))(rd, R<u64>(R<u64>(sp + 0xb8) + 0x20));
        return Global(0x01c661f6);
    }
    const u64 ctx = R<u64>(rd + 0x2d8);
    if (R<u64>(ctx + 0x46c8) != R<u64>(rd + 0x3bf8)) {
        W<u64>(ctx + 0x46c8, R<u64>(rd + 0x3bf8));
        W<u8>(ctx + 0x46d8, 1);
    }
    {
        const u64 target = R<u64>(R<u64>(sp + 0xb8) + 0x20);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32)>(Global(0x01c7f790))(rd, R<u32>(target + 0x2c), R<u32>(target + 0x30));
    }
    const auto pair = [&](u64 slot, u64 value) {
        W<u64>(slot, value);
        W<u64>(slot + 8, 0);
    };
    const u64 e1 = R<u64>(R<u64>(R<u64>(e + 0x8) + 0x20) + 0x48);
    pair(sp + 0x2e0, R<u64>(rd + 0x4078));
    pair(sp + 0x2d0, R<u64>(R<u64>(e + 0x10) + 0x50));
    pair(sp + 0x320, R<u64>(R<u64>(R<u64>(sp + 0xa0) + 0x20) + 0x48));
    pair(sp + 0x310, R<u64>(R<u64>(R<u64>(e + 0x40) + 0x90) + 0x48));
    W<u64>(sp + 0x380, e1);
    W<u64>(sp + 0x388, depth_view);
    std::memset(reinterpret_cast<void*>(sp + 0x390), 0, 0x10);
    const u64 settings = R<u64>(sp + 0xc0);
    const u64 v140 = GpuView(rd, R<u64>(settings + 0x140));
    const u64 v148 = GpuView(rd, R<u64>(settings + 0x148));
    const u32 key_bits = R<u32>(sp + 0x4c);
    W<u64>(sp + 0x860, Global(0x01c905e0));
    W<u32>(sp + 0x868, key_bits);
    W<u32>(sp + 0x86c, 1);
    SetBlend(rd, 0x3ca8);
    SetRasterizer(rd, 0x3c18, 0);
    W<u64>(ctx + 0x68, 0);
    Topology(rd, 5);
    W<u32>(ctx + 0x4484, 2);
    W<u64>(ctx + 0x4488, R<u64>(sp + 0x2d0));
    W<u64>(ctx + 0x4490, R<u64>(sp + 0x2e0));
    std::memset(reinterpret_cast<void*>(ctx + 0x4498), 0, 0x30);
    W<u8>(ctx + 0x44c8, 1);
    W<u64>(ctx + 0x44d0, 0);
    W<u8>(ctx + 0x44d8, 1);
    if (R<u64>(ctx + 0x1e50) != R<u64>(rd + 0x3ba0)) {
        W<u64>(ctx + 0x1e50, R<u64>(rd + 0x3ba0));
        W<u8>(ctx + 0x2085, R<u8>(ctx + 0x2085) | 4);
    }
    {
        const u64 fog_view = R<u32>(sp + 0x330) != 0 ? R<u64>(R<u64>(R<u64>(e + 0x48) + 0x1470) + 0x48) : 0;
        const u64 inputs[10] = {e1, depth_view, R<u64>(sp + 0x320), R<u64>(sp + 0x310), v140, v148, R<u64>(R<u64>(R<u64>(rd + 0x3a8) + 0x50) + 0x48), fog_view,
                                R<u64>(rd + 0x4060), R<u64>(R<u64>(R<u64>(e) + 0x38) + 0x48)};
        std::memcpy(reinterpret_cast<void*>(ctx + 0x980), inputs, sizeof(inputs));
    }
    u64 key = sp + 0x860;
    if (R<u8>(rd + 0x18a51) != 0) {
        W<u64>(sp + 0x7c0, Global(0x01c905e0));
        W<u32>(sp + 0x7c8, key_bits | 0x200);
        W<u32>(sp + 0x7cc, 1);
        key = sp + 0x7c0;
    }
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u32, u64)>(Global(0x01c8ffd0))(rd + 0x3e8, ctx, 1, key);
    // The source lighting set changes after this triangle. Sample each
    // side while it still names the image used by this camera.
    if (Core::GeometryCapture::FogDraws())
        Core::GeometryCapture::Late(R<u64>(sp + 0x3c0), "before18a", R<u64>(sp + 0xb8), features, Core::GeometryCapture::Tap::Start, true);
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32)>(Global(DrawVertices))(ctx, 3, 0);
    if (Core::GeometryCapture::FogDraws())
        Core::GeometryCapture::Late(R<u64>(sp + 0x3c0), "after18a", R<u64>(e + 0x10), features, Core::GeometryCapture::Tap::Finish, true);
    std::memset(reinterpret_cast<void*>(ctx + 0x980), 0, 0x50);
    W<u64>(sp + 0xb8, R<u64>(e + 0x10));
    s18a_applied.fetch_add(1, std::memory_order_relaxed);
    return Global(0x01c661f6);
}

u64 PS4_SYSV_ABI LateDecals(GuestHooks::MidContext* c) {
    if (LegacyOn("LateDecals")) {
        return 0;
    }
    const u64 rd = c->r13, sp = c->rsp;
    const u64 view = R<u64>(sp + 0x3c0);
    s18b_frames.fetch_add(1, std::memory_order_relaxed);
    if (Core::GeometryCapture::FogDraws())
        Core::GeometryCapture::Late(view, "before18b", R<u64>(sp + 0xb8), 0, Core::GeometryCapture::Tap::Start, true);
    if (R<u8>(sp + 0x9b) != 0) {
        if (R<u64>(rd + 0x8930) != 0) {
            const float bias = R<u32>(Global(ProFrameParity)) != 0 ? R<float>(Global(0x024f1530)) : R<float>(Global(0x024f152c));
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float)>(Global(ProLodBias))(R<u64>(rd + 0x2d8), bias);
        }
        const u64 d = reinterpret_cast<Call2>(Global(DefaultEnvTexture))(rd, R<u64>(view + 0x290));
        const u64 object = R<u64>(view + 0x290);
        W<u64>(sp + 0x380, d);
        W<u64>(sp + 0x330, object);
        Viewport(rd, R<u32>(object + 0x4c), R<u32>(object + 0x50));
        UnbindTargets(rd, 0);
        std::memcpy(reinterpret_cast<void*>(sp + 0x860), reinterpret_cast<const void*>(Global(0x02523930)), 0x10);
        const u64 d4 = R<u64>(d + 0x20);
        const u64 previous_depth = R<u64>(R<u64>(rd + 0x3a8) + 0x48);
        const u64 previous_depth_view = R<u64>(R<u64>(R<u64>(rd + 0x3a8) + 0x50) + 0x48);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64)>(Global(ClearRtv))(R<u64>(rd + 0x2d8), R<u64>(d4 + 0x50), sp + 0x860);
        if (R<u8>(view + 0xa49) != 0) {
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(Global(0x01c6eaa0))(rd, d4, previous_depth, previous_depth_view, view);
            s18b_shadow_mask.fetch_add(1, std::memory_order_relaxed);
        }
        for (u32 i = 0; i < R<u32>(rd + 0x4400); ++i) {
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64, u32, u64)>(Global(0x01c6ed40))(rd, view, d4, previous_depth, previous_depth_view,
                                                                                                    R<u32>(rd + 0x43f0 + 4ull * i), 1);
            s18b_boxes.fetch_add(1, std::memory_order_relaxed);
        }
        {
            const u64 ctx = R<u64>(rd + 0x2d8);
            W<u32>(ctx + 0x4484, 1);
            W<u64>(ctx + 0x4488, R<u64>(R<u64>(sp + 0xb8) + 0x50));
            std::memset(reinterpret_cast<void*>(ctx + 0x4490), 0, 0x38);
            W<u8>(ctx + 0x44c8, 1);
            W<u64>(ctx + 0x44d0, previous_depth);
            W<u8>(ctx + 0x44d8, 1);
        }
        SetDefaultDepthStencil(rd);
        SetBlend(rd, 0x3ca8);
        if (R<u32>(view + 0x720) != 0 || R<u32>(view + 0x4e0) != 0) {
            const u64 d0 = R<u64>(d);
            W<u64>(sp + 0x310, d0);
            const u64 settings = R<u64>(R<u64>(view + 0x448) + 0x2b0);
            const u64 probe = R<u64>(R<u64>(R<u64>(d + 0x40) + 0x90) + 0x48);
            W<u64>(sp + 0x320, probe);
            const u64 current_depth_view = R<u64>(R<u64>(R<u64>(rd + 0x3b0) + 0x50) + 0x48);
            const u64 v140 = GpuView(rd, R<u64>(settings + 0x140));
            W<u64>(sp + 0x2e0, view + 0x718);
            const u64 v148 = GpuView(rd, R<u64>(settings + 0x148));
            W<u64>(sp + 0x2c0, current_depth_view);
            W<u64>(sp + 0x2d0, v148);
            SetRasterizer(rd, 0x3c40, 0);
            const u64 inputs[5] = {R<u64>(rd + 0x4080), current_depth_view, probe, v140, v148};
            std::memcpy(reinterpret_cast<void*>(R<u64>(rd + 0x2d8) + 0xb10), inputs, sizeof(inputs));
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u64, u32)>(Global(0x01c779a0))(rd, d, view, view + 0x718, 0);
            Viewport(rd, R<u32>(object + 0x4c), R<u32>(object + 0x50));
            {
                const u64 ctx = R<u64>(rd + 0x2d8);
                W<u32>(ctx + 0x4484, 4);
                W<u64>(ctx + 0x4488, R<u64>(R<u64>(sp + 0xb8) + 0x50));
                std::memcpy(reinterpret_cast<void*>(ctx + 0x4490), reinterpret_cast<const void*>(d0 + 0x50), 0x10);
                W<u64>(ctx + 0x44a0, R<u64>(d0 + 0x60));
                std::memset(reinterpret_cast<void*>(ctx + 0x44a8), 0, 0x20);
                W<u8>(ctx + 0x44c8, 1);
                W<u64>(ctx + 0x44d0, R<u64>(R<u64>(rd + 0x3a8) + 0x30));
                W<u8>(ctx + 0x44d8, 1);
                std::memcpy(reinterpret_cast<void*>(ctx + 0xb10), inputs, sizeof(inputs));
            }
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u64, u32)>(Global(0x01c779a0))(rd, d, view, view + 0x4d8, 2);
            std::memset(reinterpret_cast<void*>(R<u64>(rd + 0x2d8) + 0xb10), 0, 0x28);
            s18b_forward.fetch_add(1, std::memory_order_relaxed);
        }
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(ProOff))(rd);
        reinterpret_cast<Call2>(Global(EnvFinish))(R<u64>(rd + 0x3a8), R<u64>(rd + 0x2d8));
        s18b_depth_flag.fetch_add(1, std::memory_order_relaxed);
    }
    if (Core::GeometryCapture::FogDraws())
        Core::GeometryCapture::Late(view, "after18b", R<u64>(sp + 0xb8), 0, Core::GeometryCapture::Tap::Finish, true);
    c->rcx = view;
    c->r12 = R<u64>(sp + 0xc0);
    c->r13 = rd;
    return Global(0x01c6674b);
}

u64 PS4_SYSV_ABI Transparents(GuestHooks::MidContext* c) {
    if (LegacyOn("Transparents") || !Core::Vkb::On()) {
        return 0; // the PS4 path needs the engine's wait packet
    }
    const u64 rd = c->r13, view = c->rcx, sp = c->rsp;
    const u64 lights = R<u64>(sp + 0xb8);
    if (Core::GeometryCapture::GroupsOn() && lights && R<u32>(lights+0x80)<9)
        Core::GeometryCapture::Late(view,"before19",lights,0,Core::GeometryCapture::Tap::Start,true);
    if (R<u32>(view + 0x438) != 0) {
        if (!SetTargetList(rd, lights, R<u64>(R<u64>(rd + 0x3b0) + 0x48))) {
            return 0; // the engine's assert path
        }
        const u64 ctx = R<u64>(rd + 0x2d8);
        if (R<u64>(ctx + 0x46c8) != R<u64>(rd + 0x3bf8)) {
            W<u64>(ctx + 0x46c8, R<u64>(rd + 0x3bf8));
            W<u8>(ctx + 0x46d8, 1);
        }
        SetRasterizer(rd, 0x3c40, 0);
        SetBlend(rd, 0x3d18);
        const u64 env_texture = R<u64>(sp + 0xd0);
        for (u32 i = 0; i < R<u32>(view + 0x438); ++i) {
            const u64 item = R<u64>(R<u64>(view + 0x430) + 8ull * static_cast<s32>(i));
            if ((R<u8>(item + 0x238) & 4) != 0) {
                // The engine's loop passes the view as the fourth argument; effect items read it.
                ItemDraw58("s19_item_58", item, 4, env_texture, view); // (C8o: the engine's virtual, or the port's for the particle class)
                s19_callbacks.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
    W<u64>(rd + 0x2e8, R<u32>(R<u64>(sp + 0xc0) + 0x5c) != 0 ? R<u64>(R<u64>(lights + 0x20) + 0x48) : 0);
    const u64 async_ctx = R<u64>(sp + 0xd8);
    LabelWait(reinterpret_cast<u64(PS4_SYSV_ABI*)(u64)>(Virtual(async_ctx, 0xa8))(async_ctx));
    reinterpret_cast<Call2>(Virtual(async_ctx, 0xb0))(async_ctx, R<u64>(sp + 0x3b0));
    {
        const u64 jobs = R<u64>(R<u64>(Global(EngineCore)) + 0xf8);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(0x01d77ac0))(jobs + 0x138);
        const u32 count = R<u32>(jobs + 0x140);
        for (u32 i = 0; i < count; ++i) {
            const u64 entry = R<u64>(R<u64>(jobs + 0x138) + 8ull * i);
            if (R<u32>(entry + 0x74) == 2) {
                ItemCensus("s19_gpu_job_30", entry, 0x30, false,
                           [&] { reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64)>(Virtual(entry, 0x30))(entry, async_ctx, R<u64>(sp + 0xc8)); });
                s19_gpu_jobs.fetch_add(1, std::memory_order_relaxed);
            }
        }
        u32 expected = 1;
        __atomic_compare_exchange_n(reinterpret_cast<u32*>(jobs + 0x14c), &expected, 0u, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    }
    {
        const u32 flag = R<u32>(sp + 0x528);
        W<u32>(sp + 0x380, flag);
        const u32 bit2 = (R<u32>(R<u64>(view + 0x448) + 0x300) & 4) >> 2;
        const u32 fog_applied = (R<u32>(sp + 0x340) != 0 && bit2 == 0) ? 1 : 0;
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64, u64, u64, u64, u64)>(Global(0x01c72a20))(rd, lights, R<u64>(sp + 0xd0), R<u64>(rd + 0x3b0),
                                                                                                            R<u64>(rd + 0x3a8), view, flag, bit2, fog_applied);
    }
    if (Core::GeometryCapture::GroupsOn())
        Core::GeometryCapture::Late(view,"after19",lights,0,Core::GeometryCapture::Tap::Finish,true);
    c->r13 = rd;
    c->r14 = view;
    c->r12 = R<u64>(sp + 0xd0); // the env set, read again at 0x01c66f1c
    c->r15 = 0;
    s19_frames.fetch_add(1, std::memory_order_relaxed);
    return Global(0x01c66b57);
}

u64 PS4_SYSV_ABI TemporalResolve(GuestHooks::MidContext* c) {
    if (LegacyOn("TemporalResolve")) {
        return 0;
    }
    const u64 rd = c->r13, view = c->r14, sp = c->rsp, e = c->r12;
    const u64 lights = R<u64>(sp + 0xb8);
    const u64 settings = R<u64>(sp + 0xc0);
    if (R<u32>(view + 0x780) != 0) {
        if (R<u32>(lights + 0x80) >= 9) {
            return 0; // the engine's assert path
        }
        SetTargetList(rd, lights, R<u64>(R<u64>(rd + 0x3b0) + 0x48));
        SetBlend(rd, 0x3ca8);
        SetDefaultDepthStencil(rd);
        SetRasterizer(rd, 0x3c40, 0);
        const u64 probe = R<u64>(R<u64>(R<u64>(e + 0x40) + 0x90) + 0x48);
        const u64 v140 = GpuView(rd, R<u64>(settings + 0x140));
        const u64 v148 = GpuView(rd, R<u64>(settings + 0x148));
        const u64 inputs[5] = {0, 0, probe, v140, v148};
        std::memcpy(reinterpret_cast<void*>(R<u64>(rd + 0x2d8) + 0xb10), inputs, sizeof(inputs));
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u64, u32)>(Global(0x01c779a0))(rd, e, view, view + 0x778, 0);
        s20_forward.fetch_add(1, std::memory_order_relaxed);
    }
    if (R<u64>(rd + 0x8930) != 0) {
        const float bias = R<u32>(Global(ProFrameParity)) != 0 ? R<float>(Global(0x024f1530)) : R<float>(Global(0x024f152c));
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float)>(Global(ProLodBias))(R<u64>(rd + 0x2d8), bias);
    }
    const bool resolve = (R<u32>(sp + 0xb4) == 0 && (R<u64>(sp + 0xa8) & 0x88) != 0) || R<float>(settings + 0x268) > 0.0f;
    if (Core::GeometryCapture::GroupsOn())
        Core::GeometryCapture::Late(view,"before20",lights,resolve,Core::GeometryCapture::Tap::Start,true);
    if (resolve) {
        u64 out = R<u64>(e + 0x8);
        if (lights == out) {
            out = R<u64>(e + 0x10);
        }
        W<u64>(sp + 0x3b0, out);
        const u64 ctx = R<u64>(rd + 0x2d8);
        if (R<u64>(ctx + 0x46c8) != R<u64>(rd + 0x3bf8)) {
            W<u64>(ctx + 0x46c8, R<u64>(rd + 0x3bf8));
            W<u8>(ctx + 0x46d8, 1);
        }
        SetBlend(rd, 0x3ca8);
        SetRasterizer(rd, 0x3c18, 0);
        W<u64>(ctx + 0x68, 0);
        Topology(rd, 5);
        const u64 v9 = R<u64>(e + 0x48);
        const u32 index = R<u32>(v9 + 0x1580);
        const u64 current_depth_view = R<u64>(R<u64>(R<u64>(rd + 0x3b0) + 0x50) + 0x48);
        W<u32>(ctx + 0x4484, 2);
        W<u64>(ctx + 0x4488, R<u64>(out + 0x50));
        W<u64>(ctx + 0x4490, R<u64>(v9 + 0x14d0 + 0x28ull * (index ^ 1)));
        std::memset(reinterpret_cast<void*>(ctx + 0x4498), 0, 0x30);
        W<u8>(ctx + 0x44c8, 1);
        W<u64>(ctx + 0x44d0, R<u64>(R<u64>(rd + 0x3a8) + 0x48));
        W<u8>(ctx + 0x44d8, 1);
        W<u64>(sp + 0x340, current_depth_view);
        const u64 e0 = R<u64>(e);
        const u64 lit = R<u64>(R<u64>(lights + 0x20) + 0x48);
        const u64 previous_depth_view = R<u64>(R<u64>(R<u64>(rd + 0x3a8) + 0x50) + 0x48);
        const u64 e0_20 = R<u64>(R<u64>(e0 + 0x20) + 0x48);
        const u64 probe = R<u64>(R<u64>(R<u64>(e + 0x40) + 0x90) + 0x48);
        W<u64>(sp + 0x2d0, lit);
        W<u64>(sp + 0x330, previous_depth_view);
        W<u64>(sp + 0x320, e0_20);
        W<u64>(sp + 0x310, probe);
        const u64 v140 = GpuView(rd, R<u64>(settings + 0x140));
        W<u64>(sp + 0x2e0, v140);
        const u64 v148 = GpuView(rd, R<u64>(settings + 0x148));
        const u64 history = R<u64>(v9 + 0x14c0 + 0x28ull * index);
        const u64 motion = R<u64>(sp + 0x58) != 0 ? GpuView(rd, R<u64>(sp + 0x58)) : 0;
        const u64 inputs[14] = {lit, previous_depth_view, e0_20, probe, v140, v148, current_depth_view, history, R<u64>(R<u64>(e0 + 0x28) + 0x48),
                                R<u64>(R<u64>(e0 + 0x30) + 0x48), motion, R<u64>(rd + 0x87e8), R<u64>(rd + 0x4460), R<u64>(R<u64>(e + 0x38) + 0x38)};
        std::memcpy(reinterpret_cast<void*>(R<u64>(rd + 0x2d8) + 0x980), inputs, sizeof(inputs));
        u64 key = sp + 0x520;
        const bool hdr = R<u8>(rd + 0x18a51) != 0;
        const bool no_jitter = R<u32>(sp + 0x7c) != 0;
        if (hdr || no_jitter) {
            u32 bits = R<u32>(sp + 0x380);
            if (hdr) {
                bits |= 0x200;
            }
            if (no_jitter) {
                bits &= ~0x40u;
            }
            W<u64>(sp + 0x860, Global(0x01c905e0));
            W<u32>(sp + 0x868, bits);
            W<u32>(sp + 0x86c, 1);
            key = sp + 0x860;
        }
        const bool c8 = Core::NativeZPassGen::C8PostBegin(Core::NativeZPassGen::C8PostTemporal); // (C8j: the draw below through the Post family)
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u32, u64)>(Global(0x01c8ffd0))(rd + 0x3e8, R<u64>(rd + 0x2d8), 2, key);
        if (c8) {
            Core::NativeZPassGen::C8PostAdapter(0); // (the engine's variant cache)
        }
        auto original=[&]{Core::NativeZPassGen::C8PostDraw(R<u64>(rd + 0x2d8), 3, 0, 0x01c6723c, Global(DrawVertices));};
        if(!c8 && Core::TemporalOwn::Mode()){
            Core::TemporalOwn::Step step;
            if(!Core::TemporalOwn::Begin(step,rd,ctx,e,lights,v9,index,inputs)){
                original();
                Core::TemporalOwn::Finish(step);
            }
        } else original();
        Core::NativeZPassGen::C8PostEnd();
        std::memset(reinterpret_cast<void*>(R<u64>(rd + 0x2d8) + 0x980), 0, 0x70);
        W<u32>(R<u64>(e + 0x48) + 0x1580, R<u32>(R<u64>(e + 0x48) + 0x1580) ^ 1);
        s20_resolve.fetch_add(1, std::memory_order_relaxed);
    } else {
        W<u64>(sp + 0x3b0, lights);
    }
    if (Core::GeometryCapture::GroupsOn())
        Core::GeometryCapture::Late(view,"after20",R<u64>(sp+0x3b0),resolve,Core::GeometryCapture::Tap::Finish,true);
    c->rcx = view;
    c->r12 = e;
    c->r13 = rd;
    s20_frames.fetch_add(1, std::memory_order_relaxed);
    return Global(0x01c6723c);
}

u64 PS4_SYSV_ABI LateCallbacks(GuestHooks::MidContext* c) {
    if (LegacyOn("LateCallbacks")) {
        return 0;
    }
    const u64 rd = c->r13, view = c->rcx, sp = c->rsp, e = c->r12;
    const u64 out = R<u64>(sp + 0x3b0);
    if (R<u32>(out + 0x80) >= 9 && R<u32>(view + 0x438) != 0) {
        s21_engine_path.fetch_add(1, std::memory_order_relaxed); // (C8o diagnostic: the engine's own S21 loop calls the items, unseen by the census)
        return 0; // the engine's assert path
    }
    // Measure S21 separately from the later bent-normal pass. Snapshot
    // the same output list as after20/before23, even on an empty phase.
    const auto sample=[&](const char* name,u32 kind){
        if(Core::GeometryCapture::EffectsOn())
            Core::GeometryCapture::Late(view,name,out,kind,Core::GeometryCapture::Tap::None,true);
    };
    const auto items = [&](u8 bit, u32 kind) {
        for (u32 i = 0; i < R<u32>(view + 0x438); ++i) {
            const u64 item = R<u64>(R<u64>(view + 0x430) + 8ull * static_cast<s32>(i));
            if ((R<u8>(item + 0x238) & bit) != 0) {
                // The view is the fourth argument, as in the engine's loop (see Transparents).
                ItemDraw58(kind == 8 ? "s21_item_58_bit3" : "s21_item_58_bit4", item, kind, e, view); // (C8o)
                (kind == 8 ? s21_bit3 : s21_bit4).fetch_add(1, std::memory_order_relaxed);
            }
        }
    };
    if (R<u32>(view + 0x438) != 0) {
        SetTargetList(rd, out, R<u64>(R<u64>(rd + 0x3b0) + 0x48));
        const u64 ctx = R<u64>(rd + 0x2d8);
        if (R<u64>(ctx + 0x46c8) != R<u64>(rd + 0x3bf8)) {
            W<u64>(ctx + 0x46c8, R<u64>(rd + 0x3bf8));
            W<u8>(ctx + 0x46d8, 1);
        }
        SetRasterizer(rd, 0x3c40, 0);
        SetBlend(rd, 0x3d18);
        items(8, 8);
    }
    sample("items21",8);
    if (R<u32>(sp + 0x368) == 0) {
        const u64 previous = R<u64>(rd + 0x3a8);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64, u64, u32)>(Global(0x01c782a0))(rd, e, out, R<u64>(previous + 0x48), view,
                                                                                                  R<u64>(R<u64>(previous + 0x50) + 0x48), 1);
        s21_fullscreen.fetch_add(1, std::memory_order_relaxed);
    }
    sample("fullscreen21",1);
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(ProOff))(rd);
    {
        const u32 not_bit2 = ((R<u32>(R<u64>(view + 0x448) + 0x300) >> 2) & 1) ^ 1;
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64, u64, u64, u64, u64)>(Global(0x01c72a20))(rd, out, e, R<u64>(rd + 0x3a8), R<u64>(rd + 0x3a8), view,
                                                                                                            R<u32>(sp + 0x380), not_bit2, 0);
    }
    sample("transparent21",0);
    {
        bool any = false;
        for (u32 i = 0; i < R<u32>(view + 0x438) && !any; ++i) {
            any = (R<u8>(R<u64>(R<u64>(view + 0x430) + 8ull * static_cast<s32>(i)) + 0x238) & 0x10) != 0;
        }
        if (any) {
            reinterpret_cast<Call2>(Global(0x01c7f9c0))(rd, R<u64>(out + 0x20));
            SetTargetList(rd, out, R<u64>(R<u64>(rd + 0x3b0) + 0x48));
            SetRasterizer(rd, 0x3c40, 0);
            const u64 ctx = R<u64>(rd + 0x2d8);
            W<u64>(ctx + 0xb10, R<u64>(rd + 0x4080));
            W<u64>(ctx + 0xb18, R<u64>(R<u64>(R<u64>(rd + 0x3b0) + 0x50) + 0x48));
            items(0x10, 0x10);
        }
    }
    {
        const u64 ctx = R<u64>(rd + 0x2d8);
        if (R<u64>(ctx + 0x46c8) != R<u64>(rd + 0x3bf8)) {
            W<u64>(ctx + 0x46c8, R<u64>(rd + 0x3bf8));
            W<u8>(ctx + 0x46d8, 1);
        }
        SetBlend(rd, 0x3ca8);
        SetRasterizer(rd, 0x3c18, 0);
        W<u64>(R<u64>(rd + 0x2d8) + 0x70, R<u64>(rd + 0x4018));
        W<u32>(R<u64>(rd + 0x2d8) + 0x170, 0x10);
        W<u32>(R<u64>(rd + 0x2d8) + 0x1f0, 0);
        W<u64>(R<u64>(rd + 0x2d8) + 0x68, R<u64>(rd + 0x3d68));
        Topology(rd, 5);
    }
    if (R<u32>(R<u64>(sp + 0xc8) + 0x31ea8) != 0 || R<u32>(R<u64>(Global(EngineCore)) + 0x1bc) != 0) {
        std::memset(reinterpret_cast<void*>(sp + 0x860), 0, 0x10);
        const u64 velocity = R<u64>(R<u64>(rd + 0x8920 + 8ull * R<u32>(rd + 0x8918)) + 0x60);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64)>(Global(ClearRtv))(R<u64>(rd + 0x2d8), velocity, sp + 0x860);
        s21_cuts.fetch_add(1, std::memory_order_relaxed);
    }
    c->r12 = e;
    c->r13 = rd;
    sample("after21",16);
    s21_frames.fetch_add(1, std::memory_order_relaxed);
    return Global(0x01c67866);
}

u64 PS4_SYSV_ABI BentNormals(GuestHooks::MidContext* c) {
    if (LegacyOn("BentNormals")) {
        return 0;
    }
    const u64 rd = c->r13, sp = c->rsp, e = c->r12;
    const u64 a = R<u64>(e + 0x50);
    const bool run = R<u32>(sp + 0x370) != 0 && R<u64>(rd + 0x4410) != 0;
    const auto resize = [&] {
        const u64 previous = R<u64>(rd + 0x3a8);
        W<u32>(a + 0xc, 0);
        const u64 size = R<u64>(previous + 0x60);
        const u64 t = R<u64>(a + 0x28);
        if (R<u32>(t + 0x84) * 2 != static_cast<u32>(size) || R<u32>(t + 0x88) * 2 != static_cast<u32>(size >> 32)) {
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32)>(Global(0x01eeaff0))(a, static_cast<u32>(size) >> 1, static_cast<u32>(size >> 33));
            s22_resized.fetch_add(1, std::memory_order_relaxed);
        }
        return R<u64>(R<u64>(previous + 0x50) + 0x48);
    };
    const auto history = [&] { return R<u64>(R<u64>(a + 0x18 + 8ull * R<u32>(a + 0x14)) + 0x48); };
    if (!run) {
        if (R<u32>(a + 0xc) == 0) {
            const u64 ctx = R<u64>(rd + 0x2d8);
            W<u32>(a + 0xc, 1);
            std::memset(reinterpret_cast<void*>(sp + 0x860), 0, 0x10);
            const u64 t = R<u64>(a + 0x28);
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64)>(Global(ClearRtv))(ctx, R<u64>(t + 0x50), sp + 0x860);
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64)>(Global(ClearRtv))(ctx, R<u64>(R<u64>(a + 0x28) + 0x58), sp + 0x860);
            reinterpret_cast<Call2>(Global(0x02479db0))(ctx, R<u64>(R<u64>(R<u64>(a + 0x28) + 0x20) + 0x40));
            reinterpret_cast<Call2>(Global(0x02479db0))(ctx, R<u64>(R<u64>(R<u64>(a + 0x28) + 0x28) + 0x40));
            s22_cleared.fetch_add(1, std::memory_order_relaxed);
        }
    } else if ((R<u8>(R<u64>(sp + 0xc0) + 0x27c) & 1) == 0) {
        const u64 depth_view = resize();
        const u64 g = R<u64>(rd + 0x2d8);
        const auto target = [&](u64 view) {
            W<u32>(g + 0x4484, 1);
            W<u64>(g + 0x4488, view);
            std::memset(reinterpret_cast<void*>(g + 0x4490), 0, 0x38);
            W<u8>(g + 0x44c8, 1);
            W<u64>(g + 0x44d0, 0);
            W<u8>(g + 0x44d8, 1);
        };
        {
            const u64 t = R<u64>(a + 0x28);
            Viewport(rd, R<u32>(t + 0x84), R<u32>(t + 0x88));
        }
        W<u64>(g + 0x2e0, R<u64>(a + 0x40));
        W<u64>(g + 0x360, R<u64>(a + 0x40));
        target(R<u64>(R<u64>(a + 0x28) + 0x50));
        W<u64>(g + 0x980, 0);
        W<u64>(g + 0x988, depth_view);
        W<u64>(g + 0x990, 0);
        W<u64>(g + 0x998, history());
        SetShader(g, 0x4698, R<u64>(rd + 0x718), 1);
        SetShader(g, 0x4690, R<u64>(rd + 0xb38), 2);
        W<u64>(g + 0x68, 0);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32)>(Global(DrawVertices))(g, 3, 0);
        target(R<u64>(R<u64>(a + 0x28) + 0x58));
        W<u64>(g + 0x980, R<u64>(R<u64>(R<u64>(a + 0x28) + 0x20) + 0x48));
        W<u64>(g + 0x988, depth_view);
        W<u64>(g + 0x990, 0);
        W<u64>(g + 0x998, history());
        SetShader(g, 0x4698, R<u64>(rd + 0x718), 1);
        SetShader(g, 0x4690, R<u64>(rd + 0xb48), 2);
        W<u64>(g + 0x68, 0);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32)>(Global(DrawVertices))(g, 3, 0);
        {
            const u64 out = R<u64>(sp + 0x3b0);
            Viewport(rd, R<u32>(out + 0x84), R<u32>(out + 0x88));
        }
        s22_pixel.fetch_add(1, std::memory_order_relaxed);
    } else {
        const u64 x = R<u64>(sp + 0xd8);
        {
            const u64 buffers[10] = {R<u64>(rd + 0x2bc0), R<u64>(rd + 0x2d00), R<u64>(rd + 0x2db0), 0, R<u64>(rd + 0x2e10), R<u64>(rd + 0x3170),
                                     R<u64>(rd + 0x3240), R<u64>(rd + 0x34b0), R<u64>(rd + 0x3500), R<u64>(rd + 0x3640)};
            std::memcpy(reinterpret_cast<void*>(sp + 0x7c0), buffers, sizeof(buffers));
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, u64)>(Virtual(x, 0x28))(x, 0, 10, sp + 0x7c0);
        }
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, u32)>(Virtual(x, 0xb8))(x, 0x36, 0, 0);
        const u64 holder = R<u64>(R<u64>(e + 0x38) + 0x68);
        W<u64>(sp + 0x380, holder);
        const u64 depth_view = resize();
        const u64 t = R<u64>(a + 0x28);
        const u32 gx = (R<u32>(t + 0x84) + 7) >> 3, gy = (R<u32>(t + 0x88) + 7) >> 3;
        W<u64>(sp + 0x7c0, R<u64>(a + 0x40));
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, u64)>(Virtual(x, 0x28))(x, 0xc, 1, sp + 0x7c0);
        const auto uav = [&](u64 slot, u64 value) {
            W<u64>(slot, value);
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, u64, u64)>(Virtual(x, 0x48))(x, 0, 1, slot, 0);
        };
        const auto srvs = [&](u64 first, u64 third) {
            W<u64>(sp + 0x860, first);
            W<u64>(sp + 0x868, depth_view);
            W<u64>(sp + 0x870, third);
            W<u64>(sp + 0x878, history());
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, u64)>(Virtual(x, 0x40))(x, 0, 4, sp + 0x860);
        };
        const auto dispatch = [&](u64 shader, u32 step) { // (M4 fog, TLG_M4_FOG: step 1 the rasterize, 2 the aberration, ours or the game's)
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Virtual(x, 0x38))(x, shader, 0, 0);
            if (!Core::FogOwn::Follower(step, rd, x, e, shader, depth_view, gx, gy)) {
                reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, u32)>(Virtual(x, 0x50))(x, gx, gy, 1);
            }
        };
        uav(sp + 0x840, R<u64>(R<u64>(t + 0x20) + 0x50));
        srvs(0, 0);
        dispatch(R<u64>(rd + 0x1148), 1);
        uav(sp + 0x840, 0);
        uav(sp + 0x820, R<u64>(R<u64>(R<u64>(a + 0x28) + 0x28) + 0x50));
        srvs(R<u64>(R<u64>(R<u64>(a + 0x28) + 0x20) + 0x48), holder);
        dispatch(R<u64>(rd + 0x1158), 2);
        Core::FogOwn::FollowersDone();
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Virtual(x, 0xa0))(x);
        s22_compute.fetch_add(1, std::memory_order_relaxed);
    }
    c->r12 = e;
    c->r13 = rd;
    s22_frames.fetch_add(1, std::memory_order_relaxed);
    return Global(0x01c68052);
}

u64 PS4_SYSV_ABI PostFilters(GuestHooks::MidContext* c) {
    if (LegacyOn("PostFilters")) {
        return 0;
    }
    const u64 rd = c->r13, sp = c->rsp, e = c->r12;
    const u64 e3 = R<u64>(e + 0x18);
    if (R<u32>(e3 + 0x80) >= 9) {
        return 0; // the engine's assert path
    }
    if (Core::GeometryCapture::GroupsOn())
        Core::GeometryCapture::Late(R<u64>(sp+0x3c0),"before23",R<u64>(sp+0x3b0),R<u32>(sp+0x9c),Core::GeometryCapture::Tap::None,true);
    W<u64>(rd + 0x2e0, R<u64>(R<u64>(R<u64>(sp + 0x3b0) + 0x20) + 0x48));
    if (PostOwn::Mode() && !R<u32>(sp + 0x9c) && !R<u32>(sp + 0xb4))
        PostOwn::Lit(rd, R<u64>(rd + 0x2e0), PostOwn::PublishedDepth(rd, [](u64 address) { return R<u64>(address); }));
    if (R<u32>(sp + 0x9c) != 0 && R<u32>(sp + 0xb4) == 0) {
        UnbindTargets(rd, 0);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64, u32)>(Global(PostFilterDriver))(sp + 0x860, rd, R<u64>(rd + 0x2d8), R<u64>(sp + 0x3c0), 0,
                                                                                                    R<u32>(sp + 0x9c));
        std::memset(reinterpret_cast<void*>(R<u64>(rd + 0x2d8) + 0x980), 0, 0x400);
        s23_filters.fetch_add(1, std::memory_order_relaxed);
    }
    {
        const u32 display = R<u32>(Global(0x069b1824));
        const float w = static_cast<float>(static_cast<s32>(display & 0xffff)), h = static_cast<float>(static_cast<s32>(display >> 16));
        const u64 ctx = R<u64>(rd + 0x2d8);
        W<float>(sp + 0x330, w);
        W<u32>(ctx + 0x44e8, 1);
        W<u32>(ctx + 0x44ec, 0);
        W<u32>(ctx + 0x44f0, 0);
        W<float>(ctx + 0x44f4, w);
        W<float>(ctx + 0x44f8, h);
        W<u32>(ctx + 0x44fc, 0);
        W<u32>(ctx + 0x4500, 0x3f800000);
        W<u8>(ctx + 0x466c, 1);
        W<float>(sp + 0x320, h);
    }
    SetTargetList(rd, e3, R<u64>(R<u64>(rd + 0x3b0) + 0x48));
    Viewport(rd, R<u32>(e3 + 0x84), R<u32>(e3 + 0x88));
    c->r13 = rd;
    s23_frames.fetch_add(1, std::memory_order_relaxed);
    return Global(0x01c6831f);
}

namespace {
std::atomic<u64> s24_planned{}, s24_fallback{};
bool Smaa(u64 rd, u64 sp, u64 e, u64 target, u64 source,u32 mode) {
    const u64 g = R<u64>(rd + 0x2d8);
    const bool c8 = Core::NativeZPassGen::C8PostBegin(Core::NativeZPassGen::C8PostSmaa); // (C8j: the draws below through the Post family)
    const u64 s = R<u64>(e + 0x48);
    const u64 settings = R<u64>(sp + 0xc0);
    const u64 current = R<u64>(rd + 0x3b0);
    const u64 e4 = R<u64>(e + 0x20);
    const u64 weights_view = R<u64>(R<u64>(e4 + 0x20) + 0x48), weights_target = R<u64>(e4 + 0x50);
    const u64 frame = R<u64>(rd + 0x3c0), depth = R<u64>(current + 0x30);
    const u64 velocity = R<u64>(R<u64>(rd + 0x8920 + 8ull * R<u32>(rd + 0x8918)) + 0x48);
    const s32 index = R<s32>(s + 0xa0);
    const s32 k = 1 - index;
    const s64 q = R<s32>(settings + 0x234);
    const u32 kind = R<u32>(settings + 0x230);
    const u64 previous_counter = R<u64>(s + 0x108);
    W<u64>(sp + 0x290, weights_view);
    W<u64>(sp + 0x2d0, weights_target);
    W<u64>(sp + 0x280, previous_counter);
    W<s64>(sp + 0x370, q);
    W<u32>(sp + 0x380, kind);
    std::memset(reinterpret_cast<void*>(sp + 0x860), 0, 0x10);
    if (R<u64>(g + 0x1e50) != R<u64>(rd + 0x3bb0)) {
        W<u64>(g + 0x1e50, R<u64>(rd + 0x3bb0));
        W<u8>(g + 0x2085, R<u8>(g + 0x2085) | 4);
    }
    if (R<u64>(g + 0x1e58) != R<u64>(rd + 0x3ba0)) {
        W<u64>(g + 0x1e58, R<u64>(rd + 0x3ba0));
        W<u8>(g + 0x2085, R<u8>(g + 0x2085) | 8);
    }
    W<u64>(sp + 0x2e0, source);
    W<u64>(sp + 0x2c0, velocity);
    W<u64>(sp + 0x310, target);
    W<u64>(sp + 0x2a0, frame);
    W<u64>(sp + 0x2b0, depth);
    W<u64>(sp + 0x3b0, g + 0x4490);
    W<s64>(sp + 0x270, index);
    W<s64>(sp + 0x340, k);
    const auto edges = [&](s32 n) { return R<u64>(s + 0x90 + 8ll * n); };
    const auto table = [&](u64 base) { return R<u32>(Global(base) + 4ull * q); };
    static const bool choose=[] { const char* p=std::getenv("TLG_M4_SMAA"); return p && p[0]=='1'; }();
    std::array<u64,6> inputs{},outputs{};
    std::array<u64,3> vertex{},pixel{};
    std::optional<frame_passes::Finish> planned;
    // Decide before either clear. Keep the port's context changes, clears,
    // uploads and DrawVertices bridge on both paths.
    const bool observe=PostOwn::WatchDisplay() && !choose;
    if ((choose || observe) && !c8 && mode==2 && kind==2 && (k==0 || k==1) && q>=0 && q<3 &&
        R<u64>(s+0x100)==(320ull | (180ull<<32)) && !Core::Vkb::Aa::WouldClearGameSmaa()) {
        frame_passes::FinishInputs facts{};
        std::array<u64,8> views{};
        auto read=[&] {
            inputs={source,R<u64>(s+0x80),R<u64>(s+0x88),R<u64>(edges(k)+0x48),weights_view,0};
            outputs={0,0,0,R<u64>(edges(k)+0x60),weights_target,target};
            vertex={R<u64>(rd+0x888),R<u64>(rd+0x3f8+0x10ull*table(0x025dd76c)),R<u64>(rd+0x898)};
            pixel={R<u64>(rd+0x8e8+0x10ull*table(0x025dd760)),R<u64>(rd+0x8e8+0x10ull*table(0x025dd778)),R<u64>(rd+0xf48)};
            for (unsigned i=0;i<3;++i) {
                if (vertex[i]) facts.vertex[i]=static_cast<u32>(Core::ShadowCensus::ShaderHash(vertex[i]));
                if (pixel[i]) facts.fragment[i]=static_cast<u32>(Core::ShadowCensus::ShaderHash(pixel[i]));
            }
            for (unsigned i=0;i<8;++i) {
                const u64 object=i<5 ? inputs[i] : outputs[i==5 ? 5 : i-3];
                if (object) views[i]=R<u64>(object+0x10);
            }
        };
        auto prepare=[&]() -> std::optional<frame_passes::Finish> {
            if (!Core::NativeDraw::GuardedCall([](void* p){ (*static_cast<decltype(read)*>(p))(); },&read))return {};
            std::array<frame_passes::Image*,6> images{&facts.scene,&facts.area,&facts.search,&facts.edges,&facts.weights,&facts.target};
            for (unsigned i=0;i<8;++i) {
                Core::Vkb::ViewImage image;
                if (!views[i] || !Core::Vkb::ViewImageFor(views[i],image) || image.samples!=1 ||
                    image.range.levelCount!=1 || image.range.layerCount!=1 || image.format!=image.view_format) return {};
                if (i>=6) {
                    if (image.texture_id!=facts.storage[i-3] || image.range.baseMipLevel || image.range.baseArrayLayer) return {};
                } else {
                    if (image.range.baseMipLevel || image.range.baseArrayLayer) return {};
                    facts.storage[i]=image.texture_id;
                    *images[i]={image.width,image.height,static_cast<u32>(image.format),image.depth};
                }
            }
            return frame_passes::PlanFinish(mode,facts);
        };
        auto available=prepare();
        if (observe && available) PostOwn::WatchAa(rd,R<u64>(sp+0x3c0),g,facts,
            inputs.data(),outputs.data(),vertex.data(),pixel.data());
        if (choose) planned=std::move(available);
    }
    if (choose && !planned) s24_fallback.fetch_add(1,std::memory_order_relaxed);
    using ClearFn = void(PS4_SYSV_ABI*)(u64, u64, u64);
    reinterpret_cast<ClearFn>(Global(ClearRtv))(g, R<u64>(edges(k) + 0x60), sp + 0x860);
    reinterpret_cast<ClearFn>(Global(ClearRtv))(g, weights_target, sp + 0x860);
    if (c8) {
        Core::NativeZPassGen::C8PostAdapter(2, 2); // (the engine's render target clears)
    }
    std::memset(reinterpret_cast<void*>(g + 0x4484), 0, 0x44);
    W<u8>(g + 0x44c8, 1);
    W<u64>(g + 0x44d0, 0);
    W<u8>(g + 0x44d8, 1);
    W<u64>(g + 0x68, 0);
    W<u64>(g + 0x58, 0);
    W<u64>(g + 0x60, 0x39);
    W<u64>(g + 0x46f0, R<u64>(s + 0xe0));
    std::memcpy(reinterpret_cast<void*>(g + 0x46f8), reinterpret_cast<const void*>(Global(0x02523930)), 0x10);
    W<u32>(g + 0x4708, 0xffffffffu);
    W<u8>(g + 0x470c, 1);
    const auto viewport = [&] {
        const u64 size = R<u64>(s + 0x100);
        Viewport(rd, static_cast<u32>(size), static_cast<u32>(size >> 32));
    };
    viewport();
    const u64 cb = R<u64>(s + 0xd0);
    if (planned) {
        std::memcpy(reinterpret_cast<void*>(s+0xb0),planned->constants.data(),sizeof(planned->constants));
    } else if (kind == 3) {
        const bool bit = (R<u32>(sp + 0x368) & 2) != 0;
        const bool flag = bit ? (k != 0) : (k == 0);
        std::memcpy(reinterpret_cast<void*>(s + 0xb0), reinterpret_cast<const void*>(Global(flag ? 0x025239c0 : 0x025239b0)), 0x10);
    } else {
        std::memset(reinterpret_cast<void*>(s + 0xb0), 0, 0x10);
    }
    if (!planned) {
        const u64 size = R<u64>(s + 0x100);
        const float w = static_cast<float>(static_cast<u32>(size)), h = static_cast<float>(static_cast<u32>(size >> 32));
        const float one = R<float>(Global(0x024f151c));
        W<float>(s + 0xc0, one / w);
        W<float>(s + 0xc4, one / h);
        W<float>(s + 0xc8, w);
        W<float>(s + 0xcc, h);
    }
    UpdateBuffer(g, cb, s + 0xb0);
    if (c8) {
        Core::NativeZPassGen::C8PostAdapter(1); // (the constants' UpdateSubresource)
    }
    W<u64>(g + 0x310, cb);
    W<u64>(g + 0x290, cb);
    const auto bind = [&](u64 view) {
        W<u32>(g + 0x4484, 1);
        W<u64>(g + 0x4488, view);
        std::memset(reinterpret_cast<void*>(g + 0x4490), 0, 0x38);
        W<u8>(g + 0x44c8, 1);
        W<u64>(g + 0x44d0, 0);
        W<u8>(g + 0x44d8, 1);
    };
    const auto draw = [&] {
        if (observe) {
            PostOwn::WatchDraw(g,s);
            if (PostOwn::DisplayDraw(g,s,0)) return;
        }
        Core::NativeZPassGen::C8PostDraw(g, 3, 0, 0x01c69359, Global(DrawVertices));
        if (observe) PostOwn::DisplayReferenceDone();
    }; // (C8j; the family off: DrawVertices as before)
    if (planned) {
        for (unsigned i=0;i<planned->draws.size();++i) {
            const auto& step=planned->draws[i];
            bind(outputs[static_cast<unsigned>(step.target)]);
            const bool final=step.target==frame_passes::Surface::Colour;
            if (final) viewport();
            SetShader(g,0x4698,vertex[i],1);
            SetShader(g,0x4690,pixel[i],2);
            for (unsigned j=0;j<step.count;++j) {
                W<u64>(g+0x980+8*frame_passes::ContextSlot(step,j),inputs[static_cast<unsigned>(step.read[j])]);
            }
            if (final) {
                W<u64>(g+0x990,velocity); // preserve the context for the next pass
                W<u64>(g+0x46e0,R<u64>(s+0xe8));
                W<u32>(g+0x46e8,0);
                W<u8>(g+0x46ec,1);
            }
            draw();
        }
        s24_planned.fetch_add(1,std::memory_order_relaxed);
    } else {
        // edges
        bind(R<u64>(edges(k) + 0x60));
        SetShader(g, 0x4698, R<u64>(rd + 0x888), 1);
        SetShader(g, 0x4690, R<u64>(rd + 0x8e8 + 0x10ull * table(0x025dd760)), 2);
        W<u64>(g + 0x980, source);
        draw();
        // blend weights
        bind(weights_target);
        SetShader(g, 0x4698, R<u64>(rd + 0x3f8 + 0x10ull * table(0x025dd76c)), 1);
        SetShader(g, 0x4690, R<u64>(rd + 0x8e8 + 0x10ull * table(0x025dd778)), 2);
        W<u64>(g + 0x980, R<u64>(edges(k) + 0x48));
        std::memcpy(reinterpret_cast<void*>(g + 0x988), reinterpret_cast<const void*>(s + 0x80), 0x10);
        draw();
        // neighbourhood blend
        if (kind == 3) {
            bind(R<u64>(edges(k) + 0x60));
            SetShader(g, 0x4698, R<u64>(rd + 0x898), 1);
            SetShader(g, 0x4690, R<u64>(rd + 0xfb8), 2);
            W<u64>(s + 0x108, frame);
        } else {
            bind(target);
            viewport();
            SetShader(g, 0x4698, R<u64>(rd + 0x898), 1);
            SetShader(g, 0x4690, R<u64>(rd + 0xf48), 2);
        }
        W<u64>(g + 0x980, source);
        W<u64>(g + 0x988, weights_view);
        W<u64>(g + 0x990, velocity);
        W<u64>(g + 0x46e0, R<u64>(s + 0xe8));
        W<u32>(g + 0x46e8, 0);
        W<u8>(g + 0x46ec, 1);
        draw();
        if (kind == 3) {
            bind(target);
            viewport();
            SetShader(g, 0x4698, R<u64>(rd + 0x898), 1);
            SetShader(g, 0x4690, R<u64>(rd + 0xfc8), 2);
            const u64 now = R<u64>(edges(k) + 0x48);
            const u64 before = previous_counter + 1 == frame ? R<u64>(edges(index) + 0x48) : now;
            W<u64>(g + 0x980, now);
            W<u64>(g + 0x988, before);
            W<u64>(g + 0x990, velocity);
            W<u64>(g + 0x46e0, R<u64>(s + 0xe8));
            W<u32>(g + 0x46e8, 0);
            W<u8>(g + 0x46ec, 1);
            draw();
            s24_temporal.fetch_add(1, std::memory_order_relaxed);
        }
    }
    W<u32>(g + 0x4484, 1);
    W<u64>(g + 0x4488, target);
    std::memset(reinterpret_cast<void*>(g + 0x4490), 0, 0x38);
    W<u8>(g + 0x44c8, 1);
    W<u64>(g + 0x44d0, depth);
    W<u8>(g + 0x44d8, 1);
    std::memset(reinterpret_cast<void*>(g + 0x980), 0, 0x18);
    W<s32>(s + 0xa0, 1 - R<s32>(s + 0xa0));
    W<u64>(g + 0x290, R<u64>(rd + 0x2db0));
    W<u64>(g + 0x310, R<u64>(rd + 0x2db0));
    Core::NativeZPassGen::C8PostEnd();
    return planned.has_value();
}
} // namespace

u64 PS4_SYSV_ABI FinalAa(GuestHooks::MidContext* c) {
    if (LegacyOn("FinalAa")) {
        return 0;
    }
    const u64 rd = c->r13, sp = c->rsp;
    const u32 mode = R<u32>(sp + 0x94);
    s24_modes[mode < 5 ? mode : 5].fetch_add(1, std::memory_order_relaxed);
    if (R<u64>(rd + 0x8930) != 0) {
        s24_pro.fetch_add(1, std::memory_order_relaxed);
        return 0; // the Pro checkerboard resolve stays with the engine
    }
    W<u32>(sp + 0x368, R<u32>(R<u64>(sp + 0xc0) + 0x2e8));
    const u64 e = R<u64>(sp + 0xd0);
    const u64 view = R<u64>(sp + 0x3c0);
    u64 slot;
    if ((R<u8>(e + 0x59) & 1) != 0 && R<u32>(sp + 0xb4) == 0) {
        slot = R<u64>(e + 0x48) + 0x1548;
    } else {
        const u32 index = R<u32>(view + 0xa4c);
        slot = R<u64>(e + 0x18) + 0x50 + 8ull * (index != 0xffffffffu ? index : 0);
    }
    const u64 target = R<u64>(slot);
    const u64 source = mode == 4 ? R<u64>(R<u64>(R<u64>(sp + 0x3b0) + 0x20) + 0x48) : R<u64>(R<u64>(e + 0x48) + 0x1510);
    {
        const u64 g = R<u64>(rd + 0x2d8);
        W<u32>(g + 0x4484, 1);
        W<u64>(g + 0x4488, target);
        std::memset(reinterpret_cast<void*>(g + 0x4490), 0, 0x38);
        W<u8>(g + 0x44c8, 1);
        W<u64>(g + 0x44d0, 0);
        W<u8>(g + 0x44d8, 1);
        W<u64>(g + 0x68, 0);
    }
    if (Core::GeometryCapture::GroupsOn())
        Core::GeometryCapture::Late(view,"before24",source,mode,Core::GeometryCapture::Tap::Start);
    bool planned=false;
    if (mode == 2 || mode == 3) {
        planned=Smaa(rd, sp, e, target, source,mode);
        s24_smaa.fetch_add(1, std::memory_order_relaxed);
    } else if (mode <= 4) {
        const u32 shader = mode == 0 ? 0x50 : (mode == 1 ? 0x5f : 0x4e);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u64, u64, u64, u64)>(Global(0x01c71500))(rd, shader, source, 0, 0, 0);
    }
    if (Core::GeometryCapture::GroupsOn())
        Core::GeometryCapture::Late(view,"after24",target,mode,Core::GeometryCapture::Tap::Finish,false,planned);
    c->r10 = view;
    c->r12 = e;
    c->r13 = rd;
    if (PostOwn::Mode()) PostOwn::AntiAlias(rd,source,target,mode);
    s24_frames.fetch_add(1, std::memory_order_relaxed);
    return Global(0x01c69359);
}

u64 PS4_SYSV_ABI FinalCopy(GuestHooks::MidContext* c) {
    if (LegacyOn("FinalCopy") || !Core::Vkb::On()) {
        return 0; // the PS4 path needs the engine's wait packet
    }
    const u64 rd = c->r13, sp = c->rsp, e = c->r12, view = c->r10;
    const u64 settings = R<u64>(sp + 0xc0);
    if ((R<u8>(settings + 0x27c) & 1) != 0) {
        const u64 x = R<u64>(sp + 0xd8);
        LabelWait(reinterpret_cast<u64(PS4_SYSV_ABI*)(u64)>(Virtual(x, 0xa8))(x));
        s25_waits.fetch_add(1, std::memory_order_relaxed);
    }
    if (R<u8>(rd + 0x18a51) != 0 && R<u64>(rd + 0x8930) == 0 && S25PortOn()) {
        // C8n: the HDR branch (0x01c69439-0x01c697e3, not Pro): the view swap of the non-HDR branch with + 0x1520 kept too, PostFilterDriver mode 3, then the
        // final target = the set's + 0x1520 view (4 targets from it at the display viewport), the HDR scene result (S + 0x1510 after the post chain) into
        // rsp + 0x310 for the HDR output tail (after S28), the views restored. Then the shared tail below (0x01c69c57).
        const u64 s = R<u64>(e + 0x48);
        W<u32>(sp + 0x340, 0);
        if (R<u32>(sp + 0xb4) != 0 || R<u32>(sp + 0x94) == 4) {
            W<u64>(sp + 0x310, R<u64>(s + 0x1538)); // (no post chain: the final view is the HDR source)
            s25_hdr_skip.fetch_add(1, std::memory_order_relaxed);
        } else {
            const u64 saved_export = R<u64>(rd + 0x2e0);
            const u64 saved_1510 = R<u64>(s + 0x1510), saved_1518 = R<u64>(s + 0x1518), saved_1520 = R<u64>(s + 0x1520);
            W<u64>(sp + 0x380, saved_export);
            W<u64>(sp + 0x3b0, saved_1510);
            if ((R<u8>(e + 0x59) & 1) != 0) {
                W<u64>(rd + 0x2e0, R<u64>(s + 0x1538));
            } else {
                const u32 index = R<u32>(view + 0xa4c);
                W<u64>(rd + 0x2e0, R<u64>(R<u64>(R<u64>(e + 0x18) + 0x20 + 8ull * (index != 0xffffffffu ? index : 0)) + 0x48));
            }
            UnbindTargets(rd, 0);
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64, u32)>(Global(PostFilterDriver))(sp + 0x860, rd, R<u64>(rd + 0x2d8), view, 3, R<u32>(sp + 0x9c));
            W<u32>(sp + 0x340, 1);
            const u64 g = R<u64>(rd + 0x2d8);
            W<u32>(g + 0x4484, 4);
            W<u64>(g + 0x4488, R<u64>(R<u64>(e + 0x48) + 0x1520));
            std::memset(reinterpret_cast<void*>(g + 0x4490), 0, 0x38);
            W<u8>(g + 0x44c8, 1);
            W<u64>(g + 0x44d0, 0);
            W<u8>(g + 0x44d8, 1);
            W<u32>(g + 0x44e8, 1);
            W<u32>(g + 0x44ec, 0);
            W<u32>(g + 0x44f0, 0);
            W<float>(g + 0x44f4, R<float>(sp + 0x330));
            W<float>(g + 0x44f8, R<float>(sp + 0x320));
            W<u32>(g + 0x44fc, 0);
            W<u32>(g + 0x4500, 0x3f800000);
            W<u8>(g + 0x466c, 1);
            W<u64>(rd + 0x2e0, saved_export);
            W<u64>(sp + 0x310, R<u64>(R<u64>(e + 0x48) + 0x1510)); // (the HDR result, read before the restore)
            W<u64>(R<u64>(e + 0x48) + 0x1510, saved_1510);
            W<u64>(R<u64>(e + 0x48) + 0x1518, saved_1518);
            W<u64>(R<u64>(e + 0x48) + 0x1520, saved_1520);
            s25_hdr_post.fetch_add(1, std::memory_order_relaxed);
        }
        s25_hdr.fetch_add(1, std::memory_order_relaxed);
    } else if (R<u8>(rd + 0x18a51) != 0 || R<u64>(rd + 0x8930) != 0) {
        s25_engine.fetch_add(1, std::memory_order_relaxed);
        if (R<u64>(rd + 0x8930) != 0) {
            s25_pro.fetch_add(1, std::memory_order_relaxed);
        }
        return Global(0x01c6942b); // HDR output / Pro checkerboard: the engine continues after its wait
    } else {
        W<u64>(sp + 0x310, 0);
        W<u32>(sp + 0x340, 0);
        if (R<u32>(sp + 0xb4) == 0 && R<u32>(sp + 0x94) != 4) {
            const u64 s = R<u64>(e + 0x48);
            const u64 saved_export = R<u64>(rd + 0x2e0);
            W<u64>(sp + 0x380, saved_export);
            const u64 saved_1510 = R<u64>(s + 0x1510), saved_1518 = R<u64>(s + 0x1518);
            W<u64>(sp + 0x3b0, saved_1510);
            if ((R<u8>(e + 0x59) & 1) != 0) {
                W<u64>(rd + 0x2e0, R<u64>(s + 0x1538));
            } else {
                const u32 index = R<u32>(view + 0xa4c);
                W<u64>(rd + 0x2e0, R<u64>(R<u64>(R<u64>(e + 0x18) + 0x20 + 8ull * (index != 0xffffffffu ? index : 0)) + 0x48));
            }
            UnbindTargets(rd, 0);
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64, u32)>(Global(PostFilterDriver))(sp + 0x860, rd, R<u64>(rd + 0x2d8), view, 3, R<u32>(sp + 0x9c));
            const u64 g = R<u64>(rd + 0x2d8);
            if (R<u32>(rd + 0x3c8) != 0) {
                W<u32>(sp + 0x340, 1);
                W<u32>(g + 0x4484, 4);
                W<u64>(g + 0x4488, R<u64>(rd + 0x2f8));
                std::memset(reinterpret_cast<void*>(g + 0x4490), 0, 0x38);
                W<u8>(g + 0x44c8, 1);
                W<u64>(g + 0x44d0, 0);
                W<u8>(g + 0x44d8, 1);
                W<u32>(g + 0x44e8, 1);
                W<u32>(g + 0x44ec, 0);
                W<u32>(g + 0x44f0, 0);
                W<float>(g + 0x44f4, R<float>(sp + 0x330));
                W<float>(g + 0x44f8, R<float>(sp + 0x320));
                W<u32>(g + 0x44fc, 0);
                W<u32>(g + 0x4500, 0x3f800000);
                W<u8>(g + 0x466c, 1);
            } else {
                W<u64>(sp + 0x370, saved_1518);
                const u64 e3 = R<u64>(e + 0x18);
                const u64 depth = R<u64>(R<u64>(rd + 0x3b0) + 0x48);
                const u32 index = R<u32>(view + 0xa4c);
                if (index != 0xffffffffu) {
                    W<u32>(g + 0x4484, 1);
                    W<u64>(g + 0x4488, R<u64>(e3 + 0x50 + 8ull * index));
                    std::memset(reinterpret_cast<void*>(g + 0x4490), 0, 0x38);
                    W<u8>(g + 0x44c8, 1);
                    W<u64>(g + 0x44d0, depth);
                    W<u8>(g + 0x44d8, 1);
                } else {
                    W<u64>(sp + 0x368, depth);
                    SetTargetList(rd, e3, depth); // over 8 targets the engine asserts
                }
                W<u32>(sp + 0x340, 0);
                Viewport(rd, R<u32>(e3 + 0x84), R<u32>(e3 + 0x88));
            }
            {
                const float identity[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
                std::memcpy(reinterpret_cast<void*>(sp + 0x780), identity, sizeof(identity));
                std::memset(reinterpret_cast<void*>(sp + 0x4e0), 0, 0x10);
                W<u64>(sp + 0x310, 0);
                reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(Global(0x01c6ffa0))(rd, R<u64>(s + 0x1510), sp + 0x780, sp + 0x4e0, 0);
            }
            W<u64>(rd + 0x2e0, saved_export);
            W<u64>(R<u64>(e + 0x48) + 0x1510, saved_1510);
            W<u64>(R<u64>(e + 0x48) + 0x1518, saved_1518);
            s25_post.fetch_add(1, std::memory_order_relaxed);
        }
    } // (the non-HDR branch)
    if (Core::GeometryCapture::GroupsOn()) {
        const auto ctx=R<u64>(rd+0x2d8);
        Core::GeometryCapture::Late(view,"after25",R<u32>(ctx+0x4484)?R<u64>(ctx+0x4488):0,R<u32>(sp+0x94));
    }
    s25_frames.fetch_add(1, std::memory_order_relaxed);
    const u32 debug_view = R<u32>(R<u64>(sp + 0x88) + 0x304);
    if (debug_view - 1 <= 0x16) {
        s25_debug.fetch_add(1, std::memory_order_relaxed);
        c->r10 = view;
        c->r12 = e;
        c->r13 = rd;
        return Global(0x01c69c57); // the debug view switch stays with the engine
    }
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u32, float)>(Global(0x01c90e20))(R<u64>(sp + 0x70), R<u64>(rd + 0x2d8), view, 1, 0.0f);
    W<u32>(rd + 0x128, debug_view);
    c->r12 = e;
    c->r13 = rd;
    return Global(0x01c6a943);
}

u64 PS4_SYSV_ABI OverlayItems(GuestHooks::MidContext* c) {
    if (LegacyOn("OverlayItems")) {
        return 0;
    }
    const u64 rd = c->r13, sp = c->rsp, e = c->r12;
    const u64 view = R<u64>(sp + 0x3c0);
    if (Core::GeometryCapture::GroupsOn()) {
        const auto ctx=R<u64>(rd+0x2d8);
        Core::GeometryCapture::Late(view,"before26",R<u32>(ctx+0x4484)?R<u64>(ctx+0x4488):0,R<u32>(sp+0x94));
        // S25 restored the view table. The saved source survives until the
        // actual HDR draw, including when S25 itself ran in the game.
        if(Core::GeometryCapture::EffectsOn() && R<u8>(rd+0x18a51) && !R<u64>(rd+0x8930))
            Core::GeometryCapture::Late(view,"hdrScene",R<u64>(sp+0x310),R<u32>(sp+0x94));
    }
    if (PostOwn::WatchDisplay()) PostOwn::WatchOverlays(rd,view);
    s26_frames.fetch_add(1, std::memory_order_relaxed);
    if (R<u32>(view + 0x690) == 0 && R<u32>(view + 0x618) == 0 && R<u32>(view + 0x630) == 0) {
        c->r10 = view;
        c->r12 = e;
        c->r13 = rd;
        return Global(0x01c6b1fd);
    }
    {
        const u64 size = R<u64>(R<u64>(Global(EngineCore)) + 0x1d8);
        const u32 sign = R<u32>(Global(0x02523940));
        const auto neg = [&](float v) {
            u32 bits;
            std::memcpy(&bits, &v, 4);
            bits ^= sign;
            float out;
            std::memcpy(&out, &bits, 4);
            return out;
        };
        const float w = static_cast<float>(static_cast<u32>(size)), h = static_cast<float>(static_cast<u32>(size >> 32));
        const float one = R<float>(Global(0x024f151c));
        const float sx = one / w;
        const float sy = one / neg(h);
        W<float>(rd + 0x34c0, sx + sx);
        std::memset(reinterpret_cast<void*>(rd + 0x34c4), 0, 0x10);
        W<float>(rd + 0x34d4, sy + sy);
        std::memset(reinterpret_cast<void*>(rd + 0x34d8), 0, 0x10);
        W<u32>(rd + 0x34e8, 0xbf800000u);
        W<u32>(rd + 0x34ec, 0);
        W<float>(rd + 0x34f0, neg(w * sx));
        W<float>(rd + 0x34f4, neg(h * sy));
        W<u32>(rd + 0x34f8, 0x80000000u);
        W<u32>(rd + 0x34fc, 0x3f800000u);
        UpdateBuffer(R<u64>(rd + 0x2d8), R<u64>(rd + 0x3500), rd + 0x34c0);
    }
    using SlotPass = void(PS4_SYSV_ABI*)(u64, u64, u32);
    if (R<u32>(view + 0x618) != 0) {
        reinterpret_cast<SlotPass>(Global(0x01c701e0))(rd, view, 0x11);
    }
    if (R<u32>(view + 0x690) != 0) {
        const u64 g = R<u64>(rd + 0x2d8);
        if (R<u64>(g + 0x46c8) != R<u64>(rd + 0x3bf8)) {
            W<u64>(g + 0x46c8, R<u64>(rd + 0x3bf8));
            W<u8>(g + 0x46d8, 1);
        }
        SetBlend(rd, 0x3cb0);
        SetRasterizer(rd, 0x3c18, 0);
        W<u64>(R<u64>(rd + 0x2d8) + 0x68, R<u64>(rd + 0x3d70));
        Topology(rd, 4);
        W<u64>(R<u64>(rd + 0x2d8) + 0x290, R<u64>(rd + 0x2900));
        W<u64>(R<u64>(rd + 0x2d8) + 0x310, R<u64>(rd + 0x2900));
        u32 blend_kind = 0;
        u64 previous_mesh = 0;
        W<u32>(sp + 0x380, 0);
        W<u64>(sp + 0x370, rd + 0x28e0);
        W<u64>(sp + 0x368, rd + 0x28f0);
        W<u64>(sp + 0x3b0, 0);
        for (u32 i = 0; i < R<u32>(view + 0x690); ++i) {
            const u64 item = R<u64>(R<u64>(view + 0x688) + 8ull * static_cast<s32>(i));
            const u64 mesh = R<u64>(item + 0x30);
            const u64 ctx = R<u64>(rd + 0x2d8);
            if (mesh != previous_mesh) {
                if (mesh == 0) {
                    continue;
                }
                u64 holder = R<u64>(mesh + 0x38);
                if (holder == 0) {
                    holder = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64)>(Global(0x024bd918))(0x28);
                    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(0x01c80b60))(holder);
                    W<u64>(holder, Global(0x026e6e48));
                    W<u64>(holder + 0x20, 0);
                    reinterpret_cast<Call2>(Global(0x01c45ba0))(holder, mesh);
                    W<u64>(mesh + 0x38, holder);
                    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u32)>(Global(0x01c45fb0))(holder, R<u64>(rd + 0x2d8), mesh, 0);
                    s26_holders.fetch_add(1, std::memory_order_relaxed);
                }
                const u64 buffers = R<u64>(holder + 0x20);
                const u64 vertices = R<u64>(R<u64>(buffers + 0x48) + 0x38);
                const u64 index_object = R<u64>(buffers + 0x50);
                const u64 indices = index_object != 0 ? R<u64>(index_object + 0x38) : 0;
                const u64 g2 = R<u64>(rd + 0x2d8);
                W<u64>(g2 + 0x70, R<u64>(vertices + 0x20));
                W<u32>(g2 + 0x170, R<u32>(vertices + 0x40));
                W<u32>(g2 + 0x1f0, 0);
                W<u64>(g2 + 0x58, indices != 0 ? R<u64>(indices + 0x20) : 0);
                W<u64>(g2 + 0x60, 0x39);
                const u64 texture = R<u64>(R<u64>(holder + 0x20) + 0x58);
                if (texture != 0 && R<u64>(texture + 0x38) != 0) {
                    W<u64>(R<u64>(rd + 0x2d8) + 0x580, R<u64>(R<u64>(texture + 0x38) + 0x28));
                }
                previous_mesh = R<u64>(item + 0x30);
                W<u64>(sp + 0x3b0, previous_mesh);
            }
            (void)ctx;
            const u32 kind = R<u32>(item + 0x44);
            if (blend_kind != kind) {
                if (kind == 2) {
                    SetBlend(rd, 0x3cc8);
                } else if (kind == 1) {
                    SetBlend(rd, 0x3cc0);
                } else if (kind == 0) {
                    SetBlend(rd, 0x3cb0);
                }
                blend_kind = kind;
                W<u32>(sp + 0x380, kind);
            }
            {
                const u64 a = GpuView(rd, R<u64>(item + 0x20));
                const u64 b = GpuView(rd, R<u64>(item + 0x20));
                W<u64>(R<u64>(rd + 0x2d8) + 0x980, a);
                W<u64>(R<u64>(rd + 0x2d8) + 0x988, b);
            }
            if (!t_defer_consume) {
                ReleaseRef32(R<u64>(item + 0x20));
                ReleaseRef32(R<u64>(item + 0x28));
            } else {
                c_deferred_releases.fetch_add(2, std::memory_order_relaxed);
                Collect(R<u64>(item + 0x20));
                Collect(R<u64>(item + 0x28));
            }
            const u64 g = R<u64>(rd + 0x2d8);
            if (R<u32>(item + 0x38) == 0) {
                SetShader(g, 0x4698, R<u64>(rd + 0x418), 1);
                SetShader(g, 0x4690, R<u64>(rd + 0x928), 2);
            } else {
                std::memcpy(reinterpret_cast<void*>(rd + 0x28e0), reinterpret_cast<const void*>(item), 0x20);
                UpdateBuffer(g, R<u64>(rd + 0x2900), rd + 0x28e0);
                if (R<u8>(Global(0x0691f168)) == 0 && reinterpret_cast<s32(PS4_SYSV_ABI*)(u64)>(Global(GuardAcquire))(Global(0x0691f168)) != 0) {
                    const u32 hash = reinterpret_cast<u32(PS4_SYSV_ABI*)(u64)>(Global(0x01e45080))(Global(0x025908ce));
                    const u32 id = reinterpret_cast<u32(PS4_SYSV_ABI*)(u64, u32, u32, u32)>(Global(0x01e45240))(Global(0x025908ce), hash, 0xf, 0);
                    W<u32>(Global(0x0691f170), id);
                    reinterpret_cast<s32(PS4_SYSV_ABI*)(u64, u64, u64)>(Global(0x024bd8c8))(Global(0x012086b0), Global(0x0691f170), Global(0x027040d0));
                    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(GuardRelease))(Global(0x0691f168));
                }
                const u64 g3 = R<u64>(rd + 0x2d8);
                if (R<u32>(item + 0x38) == R<u32>(Global(0x0691f170))) {
                    SetShader(g3, 0x4698, R<u64>(rd + 0x8d8), 1);
                    SetShader(g3, 0x4690, R<u64>(rd + 0xfd8), 2);
                } else {
                    SetShader(g3, 0x4698, R<u64>(rd + 0x418), 1);
                    SetShader(g3, 0x4690, R<u64>(rd + 0x928), 2);
                }
            }
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32)>(Global(DrawVertices))(R<u64>(rd + 0x2d8), R<u32>(item + 0x40) * 3, R<u32>(item + 0x3c));
            s26_items.fetch_add(1, std::memory_order_relaxed);
        }
        std::memset(reinterpret_cast<void*>(R<u64>(rd + 0x2d8) + 0x580), 0, 0x10);
        W<u64>(R<u64>(rd + 0x2d8) + 0x290, R<u64>(rd + 0x2db0));
        W<u64>(R<u64>(rd + 0x2d8) + 0x310, R<u64>(rd + 0x2db0));
    }
    if (R<u32>(view + 0x630) != 0) {
        reinterpret_cast<SlotPass>(Global(0x01c701e0))(rd, view, 0x12);
    }
    c->r10 = view;
    c->r12 = R<u64>(sp + 0xd0);
    c->r13 = rd;
    return Global(0x01c6b1fd);
}

u64 PS4_SYSV_ABI OverlayLists(GuestHooks::MidContext* c) {
    if (LegacyOn("OverlayLists")) {
        return 0;
    }
    const u64 rd = c->r13, view = c->r10, e = c->r12;
    struct List {
        u32 count;
        u32 depth_stencil, blend, layout, vs, kind, flag;
    };
    const List lists[3] = {{0x648, 0x3c08, 0x3ca8, 0x3d80, 0x638, 0x13, 1}, {0x5d0, 0x3bf0, 0x3cb0, 0x3d80, 0x628, 0xe, 1}, {0x5e8, 0x3bf0, 0x3cb0, 0x3d78, 0x648, 0xf, 0}};
    for (const List& list : lists) {
        if (R<u32>(view + list.count) == 0) {
            continue;
        }
        const u64 g = R<u64>(rd + 0x2d8);
        if (R<u64>(g + 0x46c8) != R<u64>(rd + list.depth_stencil)) {
            W<u64>(g + 0x46c8, R<u64>(rd + list.depth_stencil));
            W<u8>(g + 0x46d8, 1);
        }
        SetBlend(rd, list.blend);
        SetRasterizer(rd, 0x3c40, 0);
        W<u64>(R<u64>(rd + 0x2d8) + 0x68, R<u64>(rd + list.layout));
        SetShader(R<u64>(rd + 0x2d8), 0x4698, R<u64>(rd + list.vs), 1);
        SetShader(R<u64>(rd + 0x2d8), 0x4690, R<u64>(rd + 0x9e8), 2);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u32, u32)>(Global(0x01c70820))(rd, view, list.kind, list.flag);
        s27_lists.fetch_add(1, std::memory_order_relaxed);
        TLG_C_PATH("a6b_s27_overlay_list", "S27 in-world overlay list + {:#x}: {} entries", list.count, R<u32>(view + list.count));
    }
    c->r10 = view;
    c->r12 = e;
    c->r13 = rd;
    s27_frames.fetch_add(1, std::memory_order_relaxed);
    if (R<u32>(view + 0x3d0) != 0 && (R<u8>(rd + 0x12c) & 0x20) != 0) {
        s27_spheres.fetch_add(1, std::memory_order_relaxed);
        return Global(0x01c6b692); // the probe debug spheres stay with the engine
    }
    return Global(0x01c6bc9e);
}

namespace {
/// The screen-to-clip constants (2 / w, -2 / h, -1, 1 from engine core + 0x1d8) into render device + 0x34c0 and the CB + 0x3500.
void ScreenToClip(u64 rd) {
    const u64 size = R<u64>(R<u64>(Global(EngineCore)) + 0x1d8);
    const u32 sign = R<u32>(Global(0x02523940));
    const auto neg = [&](float v) {
        u32 bits;
        std::memcpy(&bits, &v, 4);
        bits ^= sign;
        float out;
        std::memcpy(&out, &bits, 4);
        return out;
    };
    const float w = static_cast<float>(static_cast<u32>(size)), h = static_cast<float>(static_cast<u32>(size >> 32));
    const float one = R<float>(Global(0x024f151c));
    const float sx = one / w;
    const float sy = one / neg(h);
    W<float>(rd + 0x34c0, sx + sx);
    std::memset(reinterpret_cast<void*>(rd + 0x34c4), 0, 0x10);
    W<float>(rd + 0x34d4, sy + sy);
    std::memset(reinterpret_cast<void*>(rd + 0x34d8), 0, 0x10);
    W<u32>(rd + 0x34e8, 0xbf800000u);
    W<u32>(rd + 0x34ec, 0);
    W<float>(rd + 0x34f0, neg(w * sx));
    W<float>(rd + 0x34f4, neg(h * sy));
    W<u32>(rd + 0x34f8, 0x80000000u);
    W<u32>(rd + 0x34fc, 0x3f800000u);
    UpdateBuffer(R<u64>(rd + 0x2d8), R<u64>(rd + 0x3500), rd + 0x34c0);
}
/// A mesh's buffers bound (its RenderTexture holder made once), and its texture at ctx + 0x580.
void BindMesh(u64 rd, u64 mesh) {
    u64 holder = R<u64>(mesh + 0x38);
    if (holder == 0) {
        holder = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64)>(Global(0x024bd918))(0x28);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(0x01c80b60))(holder);
        W<u64>(holder, Global(0x026e6e48));
        W<u64>(holder + 0x20, 0);
        reinterpret_cast<Call2>(Global(0x01c45ba0))(holder, mesh);
        W<u64>(mesh + 0x38, holder);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u32)>(Global(0x01c45fb0))(holder, R<u64>(rd + 0x2d8), mesh, 0);
    }
    const u64 buffers = R<u64>(holder + 0x20);
    const u64 vertices = R<u64>(R<u64>(buffers + 0x48) + 0x38);
    const u64 index_object = R<u64>(buffers + 0x50);
    const u64 indices = index_object != 0 ? R<u64>(index_object + 0x38) : 0;
    const u64 g = R<u64>(rd + 0x2d8);
    W<u64>(g + 0x70, R<u64>(vertices + 0x20));
    W<u32>(g + 0x170, R<u32>(vertices + 0x40));
    W<u32>(g + 0x1f0, 0);
    W<u64>(g + 0x58, indices != 0 ? R<u64>(indices + 0x20) : 0);
    W<u64>(g + 0x60, 0x39);
    const u64 texture = R<u64>(R<u64>(holder + 0x20) + 0x58);
    if (texture != 0 && R<u64>(texture + 0x38) != 0) {
        W<u64>(R<u64>(rd + 0x2d8) + 0x580, R<u64>(R<u64>(texture + 0x38) + 0x28));
    }
}
} // namespace

namespace {
/// C8n (TLG_C8_S25=1): the HDR output tail of RenderScene (0x01c6c5a3-0x01c6ca38, after S28; HDR only): the final targets (4 from render device + 0x2f8 at
/// the display viewport with + 0x3c8, else the final set (the view's slot + 0xa4c, or the whole set) with depth + 0x3b0 -> + 0x48 at the set's size), the HDR
/// output constants (UpdateSubresource of + 0x18a70 from + 0x18a60), rasterizer + 0x3bf8, blend + 0x3ca8, depth-stencil (render device global) + 0x3c20, no
/// input layout, topology 5, VS / PS (render device global) + 0x838 / + 0xff8, stage CB + 0x310 = + 0x18a70, SRV 0x980 = rsp + 0x310 (the HDR scene result,
/// S25), DrawAuto(3) through the C8 Post family (effect HdrOutput), SRV cleared. False (nothing written): the engine runs the tail (over 8 targets: its assert).
bool HdrOutput(u64 rd, u64 view, u64 sp, u64 e) {
    const bool display = R<u32>(rd + 0x3c8) != 0;
    const u64 e3 = R<u64>(e + 0x18);
    const u32 index = R<u32>(view + 0xa4c);
    if (!display && index == 0xffffffffu && R<u32>(e3 + 0x80) >= 9) {
        return false;
    }
    const bool c8 = Core::NativeZPassGen::C8PostBegin(Core::NativeZPassGen::C8PostHdrOutput);
    u64 g = R<u64>(rd + 0x2d8);
    if (display) {
        W<u32>(g + 0x4484, 4);
        W<u64>(g + 0x4488, R<u64>(rd + 0x2f8));
        std::memset(reinterpret_cast<void*>(g + 0x4490), 0, 0x38);
        W<u8>(g + 0x44c8, 1);
        W<u64>(g + 0x44d0, 0);
        W<u8>(g + 0x44d8, 1);
        W<u32>(g + 0x44e8, 1);
        W<u32>(g + 0x44ec, 0);
        W<u32>(g + 0x44f0, 0);
        W<float>(g + 0x44f4, R<float>(sp + 0x330));
        W<float>(g + 0x44f8, R<float>(sp + 0x320));
        W<u32>(g + 0x44fc, 0);
        W<u32>(g + 0x4500, 0x3f800000);
        W<u8>(g + 0x466c, 1);
    } else {
        const u64 depth = R<u64>(R<u64>(rd + 0x3b0) + 0x48);
        if (index != 0xffffffffu) {
            W<u32>(g + 0x4484, 1);
            W<u64>(g + 0x4488, R<u64>(e3 + 0x50 + 8ull * index));
            std::memset(reinterpret_cast<void*>(g + 0x4490), 0, 0x38);
            W<u8>(g + 0x44c8, 1);
            W<u64>(g + 0x44d0, depth);
            W<u8>(g + 0x44d8, 1);
        } else {
            SetTargetList(rd, e3, depth); // (checked above: at most 8)
        }
        Viewport(rd, R<u32>(e3 + 0x84), R<u32>(e3 + 0x88));
    }
    UpdateBuffer(R<u64>(rd + 0x2d8), R<u64>(rd + 0x18a70), rd + 0x18a60);
    Core::NativeZPassGen::C8PostAdapter(1); // (the constants' UpdateSubresource)
    g = R<u64>(rd + 0x2d8);
    if (R<u64>(g + 0x46c8) != R<u64>(rd + 0x3bf8)) {
        W<u64>(g + 0x46c8, R<u64>(rd + 0x3bf8));
        W<u8>(g + 0x46d8, 1);
    }
    SetBlend(rd, 0x3ca8);
    const u64 device = R<u64>(Global(0x0689eed8)); // Depth-stencil and both shaders come from the global device.
    W<u64>(g + 0x46e0, R<u64>(device + 0x3c20));
    W<u32>(g + 0x46e8, 0);
    W<u8>(g + 0x46ec, 1);
    W<u64>(g + 0x68, 0);
    Topology(rd, 5);
    SetShader(g, 0x4698, R<u64>(device + 0x838), 1);
    SetShader(g, 0x4690, R<u64>(device + 0xff8), 2);
    const u64 source = R<u64>(sp + 0x310);
    W<u64>(g + 0x310, R<u64>(rd + 0x18a70));
    W<u64>(g + 0x980, source);
    const auto issue=[&]{ Core::NativeZPassGen::C8PostDraw(g, 3, 0, 0x01c6ca21, Global(DrawVertices)); };
    if (PostOwn::WatchDisplay()) {
        PostOwn::WatchHdr(rd,view,device,c8);
        if (!PostOwn::DisplayDraw(g,0,device)) {
            display_stage::TargetObservation target{g,R<u64>(g+0x4488)};
            {
                display_stage::Scope observe(target);
                issue();
            }
            PostOwn::DisplayReferenceDone();
            PostOwn::WatchHdrEnd(target.Selected());
        }
    } else {
        issue();
    }
    W<u64>(R<u64>(rd + 0x2d8) + 0x980, 0);
    if (c8) {
        Core::NativeZPassGen::C8PostEnd();
    }
    s25_out.fetch_add(1, std::memory_order_relaxed);
    return true;
}
} // namespace

u64 PS4_SYSV_ABI UiSprites(GuestHooks::MidContext* c) {
    if (LegacyOn("UiSprites")) {
        return 0;
    }
    const u64 rd = c->r13, view = c->r10, sp = c->rsp, e = c->r12;
    const auto states = [&](u32 layout, u32 vs, u32 ps) {
        const u64 g = R<u64>(rd + 0x2d8);
        if (R<u64>(g + 0x46c8) != R<u64>(rd + 0x3bf8)) {
            W<u64>(g + 0x46c8, R<u64>(rd + 0x3bf8));
            W<u8>(g + 0x46d8, 1);
        }
        SetBlend(rd, 0x3cb0);
        SetRasterizer(rd, 0x3c18, 0);
        W<u64>(R<u64>(rd + 0x2d8) + 0x68, R<u64>(rd + layout));
        SetShader(R<u64>(rd + 0x2d8), 0x4698, R<u64>(rd + vs), 1);
        SetShader(R<u64>(rd + 0x2d8), 0x4690, R<u64>(rd + ps), 2);
    };
    if (R<u32>(view + 0x600) != 0) {
        states(0x3d70, 0x658, 0x9f8);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u32, u32)>(Global(0x01c70820))(rd, view, 0x10, 2);
        s28_list.fetch_add(1, std::memory_order_relaxed);
    }
    if (R<u32>(sp + 0x340) == 0 && R<u8>(rd + 0x18a51) == 0) {
        const u64 g = R<u64>(rd + 0x2d8);
        W<u32>(g + 0x4484, 4);
        W<u64>(g + 0x4488, R<u64>(rd + 0x2f8));
        std::memset(reinterpret_cast<void*>(g + 0x4490), 0, 0x38);
        W<u8>(g + 0x44c8, 1);
        W<u64>(g + 0x44d0, 0);
        W<u8>(g + 0x44d8, 1);
        W<u32>(g + 0x44e8, 1);
        W<u32>(g + 0x44ec, 0);
        W<u32>(g + 0x44f0, 0);
        W<float>(g + 0x44f4, R<float>(sp + 0x330));
        W<float>(g + 0x44f8, R<float>(sp + 0x320));
        W<u32>(g + 0x44fc, 0);
        W<u32>(g + 0x4500, 0x3f800000);
        W<u8>(g + 0x466c, 1);
        if (R<u32>(rd + 0x3c8) == 0) {
            std::memcpy(reinterpret_cast<void*>(sp + 0x3d0), reinterpret_cast<const void*>(Global(0x025239f0)), 0x10);
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64)>(Global(ClearRtv))(R<u64>(rd + 0x2d8), R<u64>(rd + 0x2f8), sp + 0x3d0);
            s28_cleared.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (R<u32>(view + 0x678) != 0) {
        ScreenToClip(rd);
        states(0x3d70, 0x408, 0x8f8);
        u64 previous_mesh = 0;
        W<u64>(sp + 0x3b0, 0);
        for (u32 i = 0; i < R<u32>(view + 0x678); ++i) {
            const u64 batch = R<u64>(R<u64>(view + 0x670) + 8ull * static_cast<s32>(i));
            const u64 texture = R<u64>(batch);
            if (R<u32>(texture + 0x60) >= 2) {
                if (!t_defer_consume) {
                    ReleaseRef32(texture);
                    s28_released.fetch_add(1, std::memory_order_relaxed);
                } else {
                    c_deferred_releases.fetch_add(1, std::memory_order_relaxed);
                    Collect(texture);
                }
                continue;
            }
            const u64 mesh = R<u64>(batch + 0x10);
            if (mesh != previous_mesh) {
                if (mesh == 0) {
                    continue;
                }
                BindMesh(rd, mesh);
                previous_mesh = R<u64>(batch + 0x10);
                W<u64>(sp + 0x3b0, previous_mesh);
            }
            const u64 tex = R<u64>(batch);
            const u32 format = R<u32>(tex + 0x50);
            const u32 ps = (format == 0x54 || format == 0x1f) ? 0x908 : (format == 0x50 ? 0x918 : 0x8f8);
            SetShader(R<u64>(rd + 0x2d8), 0x4690, R<u64>(rd + ps), 2);
            W<u64>(R<u64>(rd + 0x2d8) + 0x980, GpuView(rd, R<u64>(batch)));
            if (!t_defer_consume) {
                ReleaseRef32(R<u64>(batch));
            } else {
                c_deferred_releases.fetch_add(1, std::memory_order_relaxed);
                    Collect(R<u64>(batch));
            }
            const u8 kind = R<u8>(batch + 0x1c);
            Topology(rd, R<u32>(Global(0x025384d0) + 4ull * kind));
            const u32 n = R<u32>(batch + 0xc);
            const u32 count = kind == 0 ? n * 3 : kind == 1 ? n + 2 : kind == 2 ? n * 2 : kind == 3 ? n : 0;
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32)>(Global(DrawVertices))(R<u64>(rd + 0x2d8), count, R<u32>(batch + 0x8));
            s28_sprites.fetch_add(1, std::memory_order_relaxed);
        }
        W<u64>(R<u64>(rd + 0x2d8) + 0x580, 0);
    }
    c->r10 = view;
    c->r12 = R<u64>(sp + 0xd0);
    c->r13 = rd;
    (void)e;
    if (Core::GeometryCapture::GroupsOn()) {
        const auto ctx=R<u64>(rd+0x2d8);
        Core::GeometryCapture::Late(view,"ui28",R<u32>(ctx+0x4484)?R<u64>(ctx+0x4488):0,R<u32>(sp+0x94));
    }
    s28_frames.fetch_add(1, std::memory_order_relaxed);
    if (R<u8>(rd + 0x18a51) != 0 && S25PortOn()) {
        if (HdrOutput(rd, view, sp, R<u64>(sp + 0xd0))) {
            return Global(0x01c6ca38); // (the function's exit: stack guard check, epilogue)
        }
        s25_out_engine.fetch_add(1, std::memory_order_relaxed);
    }
    return Global(0x01c6c5a3);
}

namespace {
/// Stage 2 census of the object system's item list (count + 0x40, items + 0x20, 0x50 bytes each): who sees how many, and whether the second
/// image sees the first image's items with more appended (a list the game thread fills while the tick renders) or a rewritten list.
std::atomic<u64> ol_tick_n[3]{}, ol_tick_sum[3]{}, ol_img_n[3]{}, ol_img_sum[3]{}, ol_prefix_same{0}, ol_prefix_differ{0}, ol_shrunk{0};
u32 ol_img0_count = 0;
u64 ol_img0_hash = 0;
u64 ObjectSystem() {
    const u64 core = R<u64>(Global(EngineCore));
    if (core == 0) {
        return 0;
    }
    const u64 holder = R<u64>(core + 0xf0);
    return holder != 0 ? R<u64>(holder) : 0;
}
u64 HashBytes(u64 address, u64 n) {
    u64 h = 0xcbf29ce484222325ull;
    for (u64 k = 0; k + 8 <= n; k += 8) {
        h = (h ^ R<u64>(address + k)) * 0x100000001b3ull;
    }
    return h;
}
} // namespace

void SampleObjectListAtTick(bool twin) {
    const u64 system = ObjectSystem();
    if (system == 0) {
        return;
    }
    const u32 i = twin ? 1 : 0;
    ol_tick_n[i].fetch_add(1, std::memory_order_relaxed);
    ol_tick_sum[i].fetch_add(R<u32>(system + 0x40), std::memory_order_relaxed);
}

namespace {
/// Stage 2 publication of the object id buffers' data: one copy per frame data side, written by SceneDraw (which first waited for that side
/// to be free, state 3) and read by RenderScene's A6b-a for the frame it renders. Same rules as FillIdBuffer.
struct PublishedIds {
    u64 fd = 0;
    u32 sized = 0, count = 0;
    std::vector<u32> groups[2]; ///< count x uint4
    std::vector<u32> singles;   ///< count x uint
};
PublishedIds g_published[2];
std::atomic<u64> pub_made{0}, pub_used{0}, pub_no_slot{0};
} // namespace

void PublishObjectIds(u32 side, u64 fd) {
    if (side > 1) {
        return;
    }
    PublishedIds& p = g_published[side];
    p.fd = 0;
    if (!Core::TestDelay::PublishIds()) {
        return;
    }
    const u64 system = ObjectSystem();
    if (system == 0) {
        return;
    }
    const float epsilon = R<float>(Global(Epsilon));
    SpinLock lock{system + 0x50};
    lock.Take();
    p.sized = R<u32>(system + 0x28);
    p.count = R<u32>(system + 0x40);
    const u64 items = R<u64>(system + 0x20);
    for (u32 kind = 0; kind < 2; ++kind) {
        p.groups[kind].assign(4ull * p.count, 0u);
    }
    p.singles.assign(p.count, 0u);
    for (u32 i = 0; i < p.count; ++i) {
        const u64 item = items + 0x50ull * i;
        for (u32 kind = 0; kind < 2; ++kind) {
            u32 n = 0;
            for (u32 slot = 0; slot < 4; ++slot) {
                const u64 object = R<u64>(item + 8 + 0x20ull * kind + 8ull * slot);
                if (CountsInGroup(object, epsilon)) {
                    p.groups[kind][4ull * i + n] = (R<u32>(object + 0x3a8) + 1) & 0xffff;
                    ++n;
                }
            }
        }
        const u64 object = R<u64>(item + 0x48);
        if (object != 0 && (R<u8>(object + 0x24) & 1) != 0 && R<s32>(object + 0x2d4) >= 0) {
            p.singles[i] = (R<u32>(object + 0x2d4) + 1) & 0xffff;
        }
    }
    lock.Give();
    p.fd = fd;
    pub_made.fetch_add(1, std::memory_order_relaxed);
}

namespace {
/// The published ids for the frame data that holds `view` (the view slots live inside the frame data), or nullptr.
const PublishedIds* PublishedFor(u64 view) {
    for (const PublishedIds& p : g_published) {
        if (p.fd != 0 && view >= p.fd && view < p.fd + 0x31f00) {
            return &p;
        }
    }
    return nullptr;
}

/// FillIdBuffer from the published copy.
void FillIdBufferPublished(u64 rd, u64 sp, const PublishedIds& p, u32 kind) {
    const u32 bytes = kind == 2 ? p.sized << 2 : p.sized << 4;
    if (bytes == 0) {
        return;
    }
    const u64 ctx = R<u64>(rd + 0x2d8), vtable = R<u64>(ctx);
    const u64 buffer = R<u64>(rd + 0x8880 + 8ull * kind);
    if (reinterpret_cast<MapFn>(R<u64>(vtable + 0x98))(ctx, buffer, 0, 4, 0, bytes, sp + 0x820) < 0) {
        ids_map_failed.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const u64 out = R<u64>(sp + 0x820);
    const u32 count = std::min(p.count, p.sized);
    if (kind == 2) {
        std::memcpy(reinterpret_cast<void*>(out), p.singles.data(), 4ull * count);
    } else {
        std::memcpy(reinterpret_cast<void*>(out), p.groups[kind].data(), 16ull * count);
    }
    reinterpret_cast<UnmapFn>(R<u64>(vtable + 0xc8))(ctx, buffer, 0);
    ids_items.fetch_add(count, std::memory_order_relaxed);
    if (kind == 2) {
        if (const u32 image = Core::TestDelay::TwinImageNow(); image < 2) {
            ids_items_image[image].fetch_add(count, std::memory_order_relaxed);
        }
    }
}
} // namespace

void SampleObjectListAtSceneDraw() {
    if (const u64 system = ObjectSystem(); system != 0) {
        ol_tick_n[2].fetch_add(1, std::memory_order_relaxed);
        ol_tick_sum[2].fetch_add(R<u32>(system + 0x40), std::memory_order_relaxed);
    }
}

void ReleaseCollected() {
    for (const u64 object : g_collected) {
        ReleaseRef32(object);
    }
    c_collected_released.fetch_add(g_collected.size(), std::memory_order_relaxed);
    g_collected.clear();
}

u64 PS4_SYSV_ABI ObjectIdBuffers(GuestHooks::MidContext* c) {
    if (const u64 system = ObjectSystem(); system != 0) { // stage 2 census
        SpinLock lock{system + 0x50};
        lock.Take();
        const u32 count = R<u32>(system + 0x40);
        const u64 items = R<u64>(system + 0x20);
        const u32 image = Core::TestDelay::TwinImageNow();
        const u32 slot = image < 2 ? image : 2;
        ol_img_n[slot].fetch_add(1, std::memory_order_relaxed);
        ol_img_sum[slot].fetch_add(count, std::memory_order_relaxed);
        if (image == 0) {
            ol_img0_count = count, ol_img0_hash = items != 0 ? HashBytes(items, 0x50ull * count) : 0;
        } else if (image == 1) {
            if (count < ol_img0_count) {
                ol_shrunk.fetch_add(1, std::memory_order_relaxed);
            } else if (items != 0 && HashBytes(items, 0x50ull * ol_img0_count) == ol_img0_hash) {
                ol_prefix_same.fetch_add(1, std::memory_order_relaxed);
            } else {
                ol_prefix_differ.fetch_add(1, std::memory_order_relaxed);
            }
        }
        lock.Give();
    }
    SceneRecordsVerifyEnd(c); // S4's verify end sits at this address
    if (LegacyOn("ObjectIdBuffers")) {
        return 0;
    }
    const u64 rd = c->r13, view = c->rbx, sp = c->rsp;
    bool features = false;
    for (const u32 offset : {0x510u, 0x528u, 0x540u, 0x558u, 0x570u, 0x588u}) {
        features |= R<u32>(view + offset) != 0;
    }
    const u64 system = features ? R<u64>(R<u64>(R<u64>(Global(EngineCore)) + 0xf0)) : 0;
    const PublishedIds* published = system != 0 && Core::TestDelay::PublishIds() ? PublishedFor(view) : nullptr;
    if (system != 0 && Core::TestDelay::PublishIds() && published == nullptr) {
        pub_no_slot.fetch_add(1, std::memory_order_relaxed);
    }
    if (published != nullptr) { // stage 2: the ids published at this frame's SceneDraw
        W<u64>(sp + 0x3c8, rd);
        W<u64>(sp + 0x380, system);
        for (u32 kind = 0; kind < 3; ++kind) {
            FillIdBufferPublished(rd, sp, *published, kind);
        }
        pub_used.fetch_add(1, std::memory_order_relaxed);
        ids_frames.fetch_add(1, std::memory_order_relaxed);
    } else if (system != 0) {
        W<u64>(sp + 0x3c8, rd);
        W<u64>(sp + 0x380, system);
        SpinLock lock{system + 0x50};
        const float epsilon = R<float>(Global(Epsilon));
        for (u32 kind = 0; kind < 3; ++kind) {
            FillIdBuffer(rd, sp, system, lock, kind, epsilon);
        }
        ids_frames.fetch_add(1, std::memory_order_relaxed);
    }
    c->r13 = rd;
    c->rcx = c->rbx = view;
    return Global(ObjectIdBuffersEnd);
}

nlohmann::json Report() {
    return {{"legacy", LegacyOn()},
            {"s3_light_records", {{"frames", s3_frames.load()}, {"lights", s3_lights.load()}, {"second_buffer", s3_second.load()}, {"projectors", s3_projectors.load()},
                                  {"verify_frames", s3_verify_frames.load()}, {"verify_records", s3_verify_records.load()}, {"verify_exact", s3_verify_exact.load()},
                                  {"verify_close", s3_verify_close.load()}, {"verify_differ", s3_verify_differ.load()}, {"first_differ_offset", s3_first_differ_offset.load()}}},
            {"deferred_releases", c_deferred_releases.load()}, {"collected", c_collected.load()}, {"collected_released", c_collected_released.load()},
            {"s10_extra_image_skipped", c_s10_extra_skipped.load()},
            {"s28_ui", {{"frames", s28_frames.load()}, {"list", s28_list.load()}, {"sprites", s28_sprites.load()}, {"released", s28_released.load()},
                        {"cleared", s28_cleared.load()}}},
            {"s27_overlay_lists", {{"frames", s27_frames.load()}, {"lists", s27_lists.load()}, {"spheres", s27_spheres.load()}}},
            {"s26_overlay", {{"frames", s26_frames.load()}, {"items", s26_items.load()}, {"holders", s26_holders.load()}}},
            {"s25_final_copy", {{"frames", s25_frames.load()}, {"waits", s25_waits.load()}, {"post", s25_post.load()}, {"engine", s25_engine.load()},
                                {"debug", s25_debug.load()}, {"port_on", S25PortOn()}, {"hdr", s25_hdr.load()}, {"hdr_post", s25_hdr_post.load()},
                                {"hdr_skip", s25_hdr_skip.load()}, {"pro", s25_pro.load()}, {"out", s25_out.load()}, {"out_engine", s25_out_engine.load()}}},
            {"s24_final_aa", {{"frames", s24_frames.load()}, {"pro", s24_pro.load()}, {"mode0", s24_modes[0].load()}, {"mode1", s24_modes[1].load()},
                              {"mode2", s24_modes[2].load()}, {"mode3", s24_modes[3].load()}, {"mode4", s24_modes[4].load()}, {"other", s24_modes[5].load()},
                              {"smaa", s24_smaa.load()}, {"planned",s24_planned.load()}, {"fallback",s24_fallback.load()}, {"temporal", s24_temporal.load()}}},
            {"s23_post_filters", {{"frames", s23_frames.load()}, {"filters", s23_filters.load()}}},
            {"s22_bent_normals", {{"frames", s22_frames.load()}, {"pixel", s22_pixel.load()}, {"compute", s22_compute.load()}, {"cleared", s22_cleared.load()},
                                  {"resized", s22_resized.load()}}},
            {"s21_late_callbacks", {{"frames", s21_frames.load()}, {"bit3", s21_bit3.load()}, {"bit4", s21_bit4.load()}, {"fullscreen", s21_fullscreen.load()}, {"engine_path", s21_engine_path.load()},
                                    {"cuts", s21_cuts.load()}}},
            {"s20_temporal", {{"frames", s20_frames.load()}, {"forward", s20_forward.load()}, {"resolve", s20_resolve.load()}}},
            {"s19_transparents", {{"frames", s19_frames.load()}, {"callbacks", s19_callbacks.load()}, {"gpu_jobs", s19_gpu_jobs.load()}}},
            {"c8o_item_callbacks", ItemReport()},
            {"c8p_particle_sim_tail", ParticleTailReport()},
            {"c8o_electricity_tail", ElectricityReport()},
            {"s18b_late_decals", {{"frames", s18b_frames.load()}, {"depth_flag", s18b_depth_flag.load()}, {"shadow_mask", s18b_shadow_mask.load()}, {"boxes", s18b_boxes.load()},
                                  {"forward", s18b_forward.load()}}},
            {"s18a_fog_apply", {{"frames", s18a_frames.load()}, {"applied", s18a_applied.load()}}},
            {"s17b_fog_passes", {{"frames", s17b_frames.load()}, {"march", s17b_march.load()}, {"rebuilds", s17b_rebuilds.load()}, {"errors", s17b_errors.load()}}},
            {"s17_fog_constants", {{"frames", s17_frames.load()}, {"fog", s17_fog.load()}, {"lit_slots", s17_lit_slots.load()}, {"verify_frames", s17_verify_frames.load()}, {"verify_words", s17_verify_words.load()}, {"verify_differ", s17_verify_differ.load()}, {"verify_first", s17_verify_first.load()}}},
            {"s16_forward", {{"frames", s16_frames.load()}, {"forward_passes", s16_forward.load()}, {"fullscreen", s16_fullscreen.load()}}},
            {"s15_ambient_occlusion", {{"frames", s15_frames.load()}, {"rests", s15_rests.load()}, {"second_pass", s15_second_pass.load()}, {"ssao", s15_ssao.load()}, {"ao_plain", s15_ao_plain.load()},
                                       {"ao_shadowed", s15_ao_shadowed.load()}, {"jitter", s15_jitter.load()}}},
            {"s14_lighting", {{"frames", s14_frames.load()}, {"lit", s14_lit.load()}, {"first_compute", s14_first_compute.load()}, {"first_pixel", s14_first_pixel.load()},
                              {"second_compute", s14_second_compute.load()}, {"second_pixel", s14_second_pixel.load()}, {"special", s14_special.load()}}},
            {"s13_light_cull", {{"frames", s13_frames.load()}, {"depth_flag", s13_depth_flag.load()}, {"callbacks", s13_callbacks.load()}}},
            {"s12_sky", {{"frames", s12_frames.load()}, {"no_sky", s12_no_sky.load()}, {"mesh", s12_mesh.load()}, {"atmosphere_by_engine", s12_atmosphere_engine.load()},
                         {"atmosphere", s12_atmosphere.load()}, {"clouds", s12_clouds.load()}, {"verify_frames", s12v_frames.load()}, {"verify_exact_words", s12v_exact.load()},
                         {"verify_differ_words", s12v_differ.load()}, {"verify_first_offset", s12v_first_offset.load()}}},
            {"s11_shadow_masks", {{"frames", s11_frames.load()}, {"spot_boxes", s11_spot_boxes.load()}}},
            {"s10_particles", {{"frames", s10a_frames.load()}, {"simulations", s10a_simulations.load()}, {"emitters", s10a_emitters.load()},
                               {"group_dispatches", s10_group_dispatches.load()}}},
            {"s9_async_label", {{"frames", s9_frames.load()}}},
            {"s8_cascade_constants", {{"frames", s8_frames.load()}, {"verify_frames", s8v_frames.load()}, {"verify_words", s8v_words.load()}, {"verify_exact", s8v_exact.load()},
                                      {"verify_close_1e5", s8v_close.load()}, {"verify_differ", s8v_differ.load()}, {"max_relative_error", s8v_max_error_e9.load() * 1e-9}}},
            {"s7_deferred_decals", {{"frames", s7_frames.load()}, {"decals", s7_decals.load()}, {"frames_with_decals", s7_frames_with.load()},
                                    {"without_textures", s7_no_textures.load()}, {"c8", C8S7Report()}}},
            {"s6_gbuffer_second", {{"frames", s6_frames.load()}, {"scene_lists", s6_scene_lists.load()}, {"z_passes", s6_zpasses.load()}}},
            {"s5_gbuffer_first", {{"frames", s5_frames.load()}, {"async_posts", s5_async_posts.load()}, {"label_waits", s5_waits.load()}, {"z_passes", s5_zpasses.load()},
                                  {"gbuffer_lists", s5_gbuffer.load()},
                                  {"secondary_six_targets", {{"frames", s5_second_frames.load()}, {"lists_6d0_6e8", {s5_second_lists[0].load(), s5_second_lists[1].load()}},
                                                             {"entries_6d0_6e8", {s5_second_entries[0].load(), s5_second_entries[1].load()}}}}}},
            {"s4_verify", {{"frames", s4v_frames.load()}, {"checked", s4v_checked.load()}, {"differ", s4v_differ.load()}, {"first_part", s4v_first_part.load()}, {"index_reset_outside", s4v_index_reset.load()},
                           {"part_differ", [] { nlohmann::json a = nlohmann::json::array(); for (auto& x : s4v_part_differ) a.push_back(x.load()); return a; }()}}},
            {"s4_scene_records", {{"frames", s4_frames.load()}, {"probes", s4_probes.load()}, {"items", s4_items.load()}, {"decals", s4_decals.load()},
                                  {"decal_lights", s4_decal_lights.load()}}},
            {"s2_scene_setup", {{"frames", s2_frames.load()}}},
            {"s1_cascade_shadows", {{"frames", s1_frames.load()}, {"clears", s1_clears.load()}, {"static_copies", s1_static_copies.load()}, {"z_passes", s1_zpasses.load()}}},
            {"m4_cascade_requests",CascadeReport()},
            {"a6b_a_object_ids", {{"frames", ids_frames.load()}, {"items", ids_items.load()}, {"items_image0", ids_items_image[0].load()}, {"items_image1", ids_items_image[1].load()}, {"list", {{"tick_n", {ol_tick_n[0].load(), ol_tick_n[1].load(), ol_tick_n[2].load()}}, {"tick_sum", {ol_tick_sum[0].load(), ol_tick_sum[1].load(), ol_tick_sum[2].load()}}, {"img_n", {ol_img_n[0].load(), ol_img_n[1].load(), ol_img_n[2].load()}}, {"img_sum", {ol_img_sum[0].load(), ol_img_sum[1].load(), ol_img_sum[2].load()}}, {"published", {{"made", pub_made.load()}, {"used", pub_used.load()}, {"no_slot", pub_no_slot.load()}}}, {"prefix_same", ol_prefix_same.load()}, {"prefix_differ", ol_prefix_differ.load()}, {"shrunk", ol_shrunk.load()}}}, {"map_failed", ids_map_failed.load()}}}};
}

} // namespace Core::NativeRenderScene
