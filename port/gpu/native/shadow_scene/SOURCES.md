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
| Material flags 0x2e: two-sided, else back faces culled; flag 0x1: alpha test | 40,106 of 40,106 draws, with the material version of that moment (2 of 351 materials changed flags during the run) |
| 16-bit indices, triangle lists | all 40,106 |
| Single-list views (owner + 0x40 = 2), view byte + 0xa40 = 4 (so 0x800 materials are left out) | 1,290 of 1,290 light views |
| object + 0x50 is the mesh's base vertex (the port's batch code calls it `kind`) | `BuildBatches` writes it to constants + 0xd0; the depth shader adds that word to the vertex index |

## Shaders (the port's own translations of the game's programs, read in its shader cache; program hashes)

| Program | Rule |
|---|---|
| `1368e5e0` depth | vertex slot 0: 32-byte vertices as 4-byte elements, position = 3 floats at 0; clip = position * the node constants' matrix at + 0x10 |
| `f2a5da62` depth, alpha test | the same, uv = 2 floats at 24, times material constants + 0x10, plus + 0x18 |
| `268b7235` alpha test | discarded where the reference (material constants + 0x34) is above texture alpha |
| `e8d59226` instance group, alpha test | id = kept list[instance]; 128-byte record: rows 0-2 world from instance, row 4 scale (x: xy, y: z); u shifted by floor(8 fract(52.9829178 fract(0.0671105608 id + 0.00583714992))) / 8 |
| `10494634` instance group, fur / swing | bends the vertex with further rows and a vertex stream: refused (GroupShape::Swing) |
| `eb218825` instance cull | per pass: sphere (record translation, radius row 7 w) against six planes, dropped when n.c + d > 1 + radius; appends the id, counts in arguments [pass * 6 + 1]. No LOD, distance or occlusion test |
| `a3c4525b` instance cull | the same after a facing test against the surface the instance grows on |

`VS_ZPass` has no skinning variant (the run's shader list), so a posed vertex buffer has the plain layout.
**Not proven:** which of these programs a given group uses (groups with flag 0x800002 and three input views are probably the facing cull with bent
vertices); the instance count of a group's second section (`8da019a4` copies pass 0's count to the other passes of a section, not between sections);
which materials use a depth shader of their own (seen: all 8 such materials have an object at + 0x48 or flags 0x110, none of the 7 others).

## What a live view also does (not done here, must not be lost at a cutover)

- `BuildBatches` makes missing render objects (`MakeRenderObject`), allocates scene slots and fills per-object constants other passes may read.
- The draw loop's E1-E3 effects (`SpotViewEffects`): triangle counts, use stamps, per-primitive variant stores. Skin bounds refresh and the force-once clear.
- `ShadowAtlas` decompresses the depth after the pass; the light mask (0x01c6ed40) then reads rd + 0x4188 + 8 slot.

## Contradictions found in the notes

- KB `01d8fdc0` "cull job body": the port calls it as the occluder volume builder. KB `01e2b500`: named skin bounds, summarized as a cull range.
- `rd + 0x3bf0` is called a depth-stencil state in `native_pass_loops.cpp` and a raster state in `c8t-spot-publication.md`. `ShadowAtlas` sets a reference
  value beside ctx + 0x46e0, so that one is the depth-stencil state and ctx + 0x46c8 (rd + 0x3bf0) the raster state.
