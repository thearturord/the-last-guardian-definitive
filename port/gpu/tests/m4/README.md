# M4 cave replay

Run in the development container from `port/gpu`. No game executable is needed.

See [shadow array order and lifetimes](cascades/README.md),
[particles, effect colours, HDR and cascades](particles.md) and
[post-processing and bilateral blur](post.md) for the additional offline
tests, optional recording switches and limits of each result.

```sh
bash tests/m4/run.sh --rules
bash tests/m4/run.sh ../../../../testdata/scene-replay/m4groups{4,5}
bash tests/scene_replay/run.sh ../../../../testdata/scene-replay/m4groups4
bash tests/scene_replay/run.sh ../../../../testdata/scene-replay/m4groups5
```

The two local fixtures each contain six consecutive frames. Use one uninterrupted burst per fixture. Set `TLG_SCENE_CAPTURE_GROUPS=1` with `TLG_SCENE_CAPTURE_WHOLE=1` on a scene recording to collect the extra data. Group recording is disabled by default. Camera intervals count arrivals. They do not prove which frame reads a given dispatch. The first eight dispatches of each instance program, three of each wetness program and one post dispatch are sampled per camera. The four large particle pools are sampled once each on the first frame. The checker requires both the promised samples and zero omitted requests. It also checks for missing stages, picture readback and Vulkan synchronization errors.

* `native/frame_passes/work.h` derives workgroup counts and binding access from the compute program family and resource shapes. The replay compares both to the reference before issuing work. It uses the recorded shader modules, parameters and resources. These checks cover selected shapes. They cannot decide which objects require a dispatch.
* `native/frame_passes/declare.h` retains prior contents of writable compute bindings. Their keys in the tests describe binding roles only. Mapping all aliases and leases to real live resources remains necessary. The AA portion uses the existing frame planner and Vulkan barrier encoder on actual private images. The fixture upload and CPU readback boundaries stay conservative.
* `finish.h` runs the two-output temporal shader and uses its history on the next frame after comparing the bytes. The first input is imported and the last history output has no recorded consumer. The source colour before post and the input to SMAA are separate imports. S20 and S24 have intervening draws. These tests do not compare scanout.
* The edge shader writes components 0 and 1 only. The test checks those bits, reports the raw discrepancy, and runs the rest of the chain with the remaining component set to both 0 and 1. Both weights and final colour must match completely. A different edge module requires review. The flat user block of the weight shader is a fixture input.
* `consumer.py` joins captured device buffers by original address, size and digest to the next geometry frame. A private copy is used for substitutions. The first camera has no predecessor and the last dispatch interval has no next camera. No recorded reference image changes.
* The separate scene replay checks the positions calculated by the CPU skinning reference. The dispatch test itself checks grid and access for these records, which lack full GPU input data.

* `native/frame_passes/facing.comp` is our own facing cull for the bindings of `a3c4525b`: one group, the visible instances in the order of the input, the same on every run. `replay.cpp` runs it on every recorded dispatch of that program. It requires the game's arguments and members, an untouched suffix, ascending order, the same result twice and a refused damaged ID. On two lists of every frame it also runs both programs on changed inputs: planes that hold everything and nothing, the view turned round, and limits of 0 and −0.75 with both view directions. In the cave every recorded limit is 1, so only these controls make the facing sum decide. `M4_REQUIRE_FACING=1` requires every sampled dispatch to be a live one of ours with the game's module kept beside it.
* Instance order and the picture. The G-buffer draws test depth less-or-equal and write it, so with the same members a list's order can only decide a texel where two of its instances reach exactly one depth. `consumer.py` draws the game's own draws three more times over a private copy: every facing list backwards (all texels that depend on an order), in our order, and as the game's program left it when run again. Each may differ from the game's targets only inside the first set and never in depth or stencil.
* `ties.sh census DATASET` draws every instance list of every frame backwards, one at a time. `ties.sh texel DATASET FRAME X,Y ADDRESS` finds the instances that meet at one texel: the last writer, the others at its depth, each alone and in both orders. Both leave the recording read-only. `pieces_tool.cpp` reads and writes single pieces for them.

`TLG_M4_FACING=1` selects our facing cull in the game and `TLG_M4_PLAN=1` compares the planner with every live dispatch of the programs it knows (statistics `vkb.compute.m4_facing` and `m4_plan`). Both are off by default.

The facing cull is one group of 1,024 since 19 December 2026. Where the group's subgroups are all full, each counts its survivors with a ballot and the group waits once a step; elsewhere all 1,024 share a running sum. `run.sh` builds that second path alone (`-DONLY_SHARED`) and `replay.cpp` requires both to leave the same bytes on every recorded list, because the Renoir GPU only has subgroups of 64. `facing_v1.comp` is the first version (one group of 64): the recordings m4live2 and m4live3 ran it, and the replay accepts its module in a recording beside the current one.

Cost in the game: with `TLG_M4_FACING=1` at the start, `/test_delay?m4_facing=0|1` switches between the game's widened program and ours, and with `TLG_VKB_STAMPS=1` the GPU time of both is summed apart in `vkb.compute.m4_facing.gpu` (`m4_sphere.gpu` for the other cull). `/stats` is published at intervals, so its counters can be a second behind a switch. The driver is `testdata/gbuffer-own/drive-facing.py`.

`bash tests/m4/regression.sh` is the final regression of a change: the permanent gate and `run.sh` over the seven accepted recordings, at most four recordings at a time (`JOBS`), one log each with its own `exit N` line, and it fails if any one fails. Its header lists what the runs share.

These are offline commissioning tests. Keep live replacement, fallback, resource retirement, timing and controls in their own evidence.

**Occlusion tile cull.** With `M4_GROUPS=1` the recorder keeps the first `cs_saotilecull` (b3400085) of a frame whole. It writes the 480-byte list the occlusion (1930bb5e) reads. `replay.cpp` runs it again like every whole dispatch and requires, frame by frame, that the occlusion read exactly that list with the same constants, depth and target. `:ao` in `regression.sh` (`M4_REQUIRE_AO=1`) requires the cull in every frame; m4ao1 is the first recording that holds it.

**Shapes of programs without a rule.** With `TLG_M4_PLAN=1` the library also notes, for every compute program the planner does not know, the distinct shapes its dispatches arrive with: groups, bytes of each buffer, size and format of each image, samplers and what is written (`vkb.compute.m4_shapes` in `/stats`, `native/frame_passes/shapes.h`, at most 96 programs and 12 shapes each). It is the evidence a new rule in `work.h` is written from. It costs a line of text a dispatch, so keep `TLG_M4_PLAN` out of FPS runs.

## The occlusion as one stage

`native/frame_passes/occlusion.h` declares the seven commands of the ambient
occlusion for the frame planner: half-depth draw, tile cull, capsule
occlusion, screen occlusion draw, blur x, blur y (the two bilateral rules of
`post.h`) and the lighting draw that reads both results. The caller gives
the lighting draw's other inputs. The rule tests plan the stage in the
game's order and refuse it when a transient has no maker in the list, when
the capsule occlusion comes before its tile cull, when the first blur is
missing, and when the tile cull is said to read the capsule target (it only
asks its size).

The replay reruns the four compute steps with their outputs started from
other contents (`scrub_written`, `blank_targets`) and requires the same
bytes: the tile list, the capsule target and both blur targets are written
whole. The three draws keep what was in their targets. That a draw covers
all of its target is not established. It is a declaration only: the game
still records and submits every command.

## Rules added from the census of shapes

The five other skinning variants (`54e22353`, `dca25e50`, `06b8f121`,
`46e97de8`, `a2f5a6cc`) and the two programs behind the fog volume
(`8bcef68b`, `8d146043`) have rules made from the shapes of recording
`m4ref1`. No recording holds their dispatches whole, so the evidence is the
rule tests and the live comparison (`TLG_M4_PLAN=1`): every dispatch agreed
in launches `skin1` and `fog1`.

