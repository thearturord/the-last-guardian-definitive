# Shadow scene: where every engine-derived rule comes from

Pinned source: `6966880b`. Paths are in `port/gpu/native`. Game binary: `eboot.elf` SHA-256 `ce2a5da1…`. "Traced" = read in the port's translation of
the engine's code (checked there against the engine's own by its verify modes); it is not a runtime proof of this experiment.

## Selection (visibility.cpp)

| Rule | Source | Note |
|---|---|---|
| One category, number 0, for an uncached light | `InlineCull`, ELF `0x025de0bc` = 0 | read before the light's own visibility test |
| Excluded: low state word 0; flags & 0x101; no active component; flags & 0x101200 | `CullRange` 910-923 | in this order |
| The "forced" bits 0x101000 never act in a light view | same | they are inside the exclusion mask |
| No box test: component flag 0x10; instance group (object + 0xa0); skin force-once | `CullRange` 925-939 | each instance is selected on its own (see Shaders) |
| Skinned: skipped without + 0x18c; its bounds come from 0x01e2b500 | same | accepted only with a producer stamp for the frame |
| Skin force-once bit is cleared by the engine when read | same | a side effect: reported, not performed |
| Plane test: corner by the normal's sign, sum (y + x) + z, strict > | `OutsideAny` | contact is inside |
| Frustum from the light's view-projection | `Planes` 127, `PlanesOurs` | the engine copies camera + 0x380 when there is a camera; equality with the derived planes is **unverified** |
| object + 0xa0 is the instance group's owner | `BuildBatches` tail (head + 0x38), `ScanImpl` | so category 0 also holds the GPU-instanced casters |
| Occluder volumes and openings | `CullRange` 955-993 | the volumes are still built by the engine (0x01d8fdc0) |
| Distance of the box centre from the eye | `CullRange` 996-1004 | the engine's key is a host-dependent estimate |

Owned differences: the order is (squared distance, registry key). The engine appends from parallel jobs, then sorts with a comparator that never
returns equal, so its order of ties is unspecified. Depth of opaque casters does not depend on the order.

## Draw policy (depth_planner.cpp)

| Rule | Source | Note |
|---|---|---|
| The spot pass draws list 0 of the view only, mask 3 | `ShadowAtlas` (`view + 0x478`, pass + 0x20 = 3) | both values of the material's bit 0 pass |
| Objects with flag 0x20 are in another list: no shadow | `BuildBatches` (flags & 0x101020) | |
| Material flag 0x200: never; 0x800: not in a view whose byte + 0xa40 has any of 0xc | `BuildBatches`; `SceneSnapshot` passes view flags \| 4 | the byte is an input |
| Split lists (view owner + 0x40 <= 1): only surface kind 0 without a material override | `BuildBatches` | otherwise every kind is in list 0 |
| Surface kind from material + 0x15c, + 0x158 | `BuildBatches` | the port's comment says "mesh kinds"; the scan reads the same pointer as the material |
| LOD: none for a light view | `AddBatches` (mask 0) | the base primitive list |
| The slot's whole view is cleared to 1.0, also with no casters | `ShadowAtlas` | each slot has its own view, rd + 0x4168 + 8 slot |
| Viewport = target / scale, centred; a border step above scale 1 | `ShadowAtlas` (light view data + 0xc) | refused above 1 |
| Second raster state for material flags & 0x2e | `native_c8_view.cpp` 1077 | the state's contents are imported |

Owned difference: the engine skips primitives by occlusion query results of earlier frames (the visibility node, pass kind 3). Not consumed here: a hidden
caster cannot change the nearest depth, so drawing it is correct and only costs time. A comparison must expect a superset.

## Measured in the running game (S4a census, one 60 s cave launch, 16 December 2026)

| Fact | Evidence |
|---|---|
| Depth: LESS_OR_EQUAL, write, no bias, clamp and clip on; viewport (0, 2048, 2048, -2048); front face clockwise | both fixed states of 40,106 described draws |
| Material flags 0x2e: two-sided, else back faces culled; flag 0x1: alpha test for the shared programs | 40,106 of 40,106 draws, with the material version of that moment (2 of 351 materials changed flags during the run) |
| 16-bit indices, triangle lists | all 40,106 |
| Single-list views (owner + 0x40 = 2), view byte + 0xa40 = 4 (so 0x800 materials are left out) | 1,290 of 1,290 light views |
| object + 0x50 is the mesh's base vertex (the port's batch code calls it `kind`) | `BuildBatches` writes it to constants + 0xd0; the depth shader adds that word to the vertex index |

## Which program a section is drawn with (second census launch, 346,715 described draws, both cave lights, groups included; no draw lost)

| Rule | Evidence |
|---|---|
| The material's own program when material + 0x48 is set and its + 0x28 has bit 0, or material flag 0x100; else the shared ones | 346,715 of 346,715 |
| Own programs always test alpha, whatever flag 0x1 says | 26,917 of 26,917 |
| Shared, alpha test: the second uv set when material + 0xd0 has bit 0 (`88d4f2fa`), else the first (`f2a5da62`) | 136,802 of 136,802 |
| Packed mesh (`ea6c07aa`): a property of the mesh. The engine's variant search gets mesh + 0x78; **that word was not captured** | 17 meshes always, all others never |
| Group with cull index (group + 0xac) 53: rigid program `e8d59226`; index 0: blended program `10494634` | 14,656 of 14,656 group draws, 16 groups |
| A group's arguments: (section * 9 + light slot + 1) * 24 | 14,656 of 14,656 |
| Skipped by an occlusion query of an earlier frame: only when object + 0x3a has bit 0 (batch flag 8) | all 3,434 planned sections the engine did not draw have it |

## Shaders (the port's own translations of the game's programs, read in its shader cache; program hashes)

| Program | Rule |
|---|---|
| `1368e5e0` depth | vertex slot 0: 32-byte vertices as 4-byte elements, position = 3 floats at 0; clip = position * the node constants' matrix at + 0x10 |
| `f2a5da62` depth, alpha test | the same, uv = 2 floats at 24, times material constants + 0x10, plus + 0x18 |
| `268b7235` alpha test | discarded where the reference (material constants + 0x34) is above texture alpha |
| `88d4f2fa` depth, alpha test | `f2a5da62` with the uv from a separate 8-byte stream |
| `ea6c07aa` packed mesh | id = u32 stream[index + base vertex]; vertex = id & 0x3fffff, matrix = id >> 22 (64 bytes, row vector * matrix); then as `1368e5e0` |
| `fa5b2213`, `cf160a2c`, `068633c9` materials' own | position exactly as `1368e5e0`; uv plain (`068633c9`: transformed) |
| `5c9208f2` material's own | position as `1368e5e0`; u = (floor(N * table[per-vertex id]) + u) / N |
| `678e1591`, `8fd8eb89`, `6f14820b`, `3d3f374d`, `3d9b374e` own alpha tests | discarded below material constants + 0x34 and / or another constant (dword 104 of its block); `8fd8eb89` and `6f14820b` scale the first, when below 1, by 0.1 + 0.9 * screen noise |
| Matrix of both group programs | the pass's constants (slot 0, 688 bytes) + 0x10, a copy of frame view + 0x40: clip from world. The records hold world positions and the group object's own transform is not used. Dword 52 of the object constants is still their base vertex |
| `e8d59226` instance group, alpha test | id = kept list[instance]; 128-byte record: rows 0-2 world from instance, row 4 scale (x: xy, y: z); u shifted by floor(8 fract(52.9829178 fract(0.0671105608 id + 0.00583714992))) / 8 |
| `10494634` instance group, blended | two matrices (rows 0-2, rows 3-5 turned only: both take the position of rows 0-2 w) on position * row 7 w, mixed by the x of a 16-byte vertex stream; u + row 6 w cut to 32nds |
| `eb218825` instance cull | per pass: sphere (record translation, radius row 7 w) against six planes, dropped when n.c + d > 1 + radius; appends the id, counts in arguments [pass * 6 + 1]. No LOD, distance or occlusion test |
| `a3c4525b` instance cull | the same after a facing test: n = the surface normal where the instance grows (three weights and vertex indices per instance, snorm8 normals at + 20 of 32-byte posed vertices); kept when normalize(n) . a > -threshold[id]. The axis a is made of two constant blocks (per-pass matrix at + 880 + 64 * pass, third column of another matrix): not captured, so the kept list is still the engine's |

`VS_ZPass` has no skinning variant (the run's shader list), so a posed vertex buffer has the plain layout.
The engine's shader list calls `e8d59226` INSTANCE_SWING INSTANCE_FUR and `10494634` plain; the code says the plain one is the one that bends. An earlier version of
this file paired the facing cull with bent vertices: wrong, it is the other way round in all 16 groups.

**Not proven:** that `a3c4525b` is table entry 53 (by its content: the only facing cull with a threshold); the instance count of a group's second section when the engine's
arguments are not used (the one such group uses them); that an all-instances draw of a *blended* group equals the culled one outside the first matrix's sphere (the engine
tests that sphere only: at the view's edge the new path may draw an instance the engine drops).

## What a live view also does (not done here, must not be lost at a cutover)

- `BuildBatches` makes missing render objects (`MakeRenderObject`), allocates scene slots and fills per-object constants other passes may read.
- The draw loop's E1-E3 effects (`SpotViewEffects`): triangle counts, use stamps, per-primitive variant stores. Skin bounds refresh and the force-once clear.
- `ShadowAtlas` decompresses the depth after the pass; the light mask (0x01c6ed40) then reads rd + 0x4188 + 8 slot.

## Contradictions found in the notes

- KB `01d8fdc0` "cull job body": the port calls it as the occluder volume builder. KB `01e2b500`: named skin bounds, summarized as a cull range.
- `rd + 0x3bf0` is called a depth-stencil state in `native_pass_loops.cpp` and a raster state in `c8t-spot-publication.md`. `ShadowAtlas` sets a reference
  value beside ctx + 0x46e0, so that one is the depth-stencil state and ctx + 0x46c8 (rd + 0x3bf0) the raster state.

## Live reader (`native/shadow_live/reader.cpp`, S6: offsets from the port's own source and the two census runs; first live run: no read faulted, 95 of 95 casters equal)

| Input | Where | Note |
|---|---|---|
| Position, index buffers | model + 0x38 -> + 0x20: + 0x48 -> + 0x38 -> view + 0x28; + 0x50 -> + 0x38 -> + 0x20 | a skinned object's own model is already posed; the batch's other pose (batch + 0x28) is for motion vectors only |
| Element sizes (descriptor strides) | vertices 4 in 386,821 of 386,821 captured draws, size always a multiple of 32 (the program steps 32 bytes itself); streams: entry 0 64, 1 4, 6 8, 7 16, 8 4, 11 16 | the first live run refused every section: the reader expected 32 here |
| Which light a spot worker draws | the hand-over's copy of the pass description, + 0x28 | the engine's own is on its stack, one address for both lights (712 and 457 passes): stale by the end of the worker |
| Per-vertex streams | + 0x60 array, + 0x68 count; entry = shader slot - 40 | the engine's default object fills holes |
| Packed mesh | it owns stream entry 0 (the matrices) | replaces the S5 assumption on never-drawn sections |
| Cell table (`5c9208f2`) | stream entry 8 | of the mesh, not of the material; the column count is vector 1 z of the material's own parameters (pointer + 0x178, number of vectors + 0x180, at most 7 used), which the engine binds as constant slot 12 (112 bytes). Runs `live2` and `live3` refused the feathers: first material constants + 0x18, then slot 3 was read, both wrong |
| u of every alpha test | the pixel programs | its lowest bit is replaced by the sample's number (0) before the lookup |
| Own alpha programs | the pass block + 0x1a0 always; constants + 0x34 with material flag 1, dithered with flag 0x10 | + 0x1a0 is the "other constant" (dword 104) above |
| Material constants | render object + 0xc0 + index * 0xb0, index at + 0x440 | the reader takes no engine lock: the index is read before and after, a torn read refuses |
| Object constants | frame view record: view + 0, projection + 0x80, eye + 0x140 | world relative to the eye, then view, then projection, in the engine's order: the multiplied-out matrix has other bits |
| Refused | object flags 0x9e, level-of-detail primitive lists, vertex elements other than 4 bytes or not a whole number of 32-byte vertices, unknown index or vertex buffer | none occurred in the captures |

**Inherited from the game's draws in the comparison:** which program a material's own one is (by hash), the pass's texture sampler, and everything listed above as the engine's product.
