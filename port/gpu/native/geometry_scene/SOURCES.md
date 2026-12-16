# geometry_scene: where each fact comes from

Read by `geometry_live/reader.cpp`; nothing else follows an engine pointer. Offsets are bytes. "Checked" = compared with every draw of the game in 12 captured
cave frames (`tests/scene_replay/gbuffer.sh`).

| Record | Fact | Engine | Moment |
|---|---|---|---|
| Camera | selection matrix, eye, occluder volumes | cull view + 0x10, + 0x150, + 0x160 | end of the cull |
| Camera | view, clip, projection, last frame's clip, its eye and backward axis, eye, forward | frame view + 0x00, + 0x40, + 0x80, + 0xc0, + 0x130, + 0x120, + 0x140, + 0x2a0 | behind the batches |
| Camera | sun, haze, wind, grid | objects at frame view + 0x448 and + 0x458 | behind the batches |
| BodyRec | flags, state, box, sections, model, group | as the shadow scene's (`shadow_live/reader.cpp`) | end of the cull |
| BodyRec | world, last frame's world | component + 0x190, + 0x1d0 | behind the batches |
| BodyRec | second stencil bit, tag, shade, last pose | object + 0x40, + 0x64, + 0x160, + 0x1e0 | behind the batches |
| ModelRec | vertices, indices, up to 16 further streams | model + 0x38 → + 0x20 → + 0x48, + 0x50, + 0x60 | behind the batches |
| ModelSection | the programs (inherited choice) | primitive + 0x40 colour, + 0x48 depth | behind the batches |
| SurfaceRec | kind, flags, parameter set | material + 0x15c, + 0x158, + 0xd4, + 0x170 .. + 0x198 | behind the batches |
| SurfaceRec | constants (one of three rotating versions), textures | render object + 0xc0 + 0xb0 * [+ 0x440], + 0x2d0, + 0x450, + 0x498, + 0x4e0, + 0x4f0 | behind the batches: later the game is already writing the next version |
| ClusterRec | kept list, records of this and the last frame, arguments, views, parameters | group object + 0x1b0, + 0x1f8, + 0xd8, + 0xf0 | the pass |

Rules measured in the game and written anew here:
* Selection: `Select`. Order: near first by the distance of the box's centre. The game sorts the same way but leaves bodies at one distance in an order that changes from
  frame to frame; here they keep the registry's order.
* Which pass a surface belongs to: `LayerOf`. Categories 9 to 12 (particles, fur) are blended after lighting and are never asked for here.
* Stencil 0x20, with 0x40 for marked bodies; a surface whose colour comes later writes only bit 0x20.
* `ViewBlock`, `BodyBlock`: the programs' interface. The inverse matrices are ours (cofactors in double precision) and differ from the engine's in the last places; no program
  of these passes reads them (checked by filling them with NaN).

Measured since, with the persistent import and in the running game:
* One look is enough: everything the cull used (body heads, cull camera, occluders) is unchanged behind the batches, so the whole frame is read there. Only the clusters'
  rings move on: the GPU cull may swap records and previous records before the pass, so their places are read again at the pass.
* Order: distance, then `BodyRec.rank` (when the world first learned of the body), then key. A freed place in the store must not decide it.
* Instance groups are not tested against the view by the CPU's rule; the GPU culls them.
* The anti-aliasing of the port shifts the viewport below a texel. Not done here: the live side refuses such frames.
