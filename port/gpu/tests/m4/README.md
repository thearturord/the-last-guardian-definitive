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


### Live evidence from the cave

Use only with the isolated launch harness, the exact library's successful
native replay stamp, and a quiet machine. Save the original responses
before applying any checks. All options below default to off.

* With TLG_C8_S25=1, use TLG_M4_POST=check and TLG_M4_DISPLAY=verify.
  Compare one display stage per frame and retain the reference picture.
  Omit a draw on every third visit. Use
  `python3 -B tests/m4/display_stage/live.py stats.json verify`.
* With TLG_M4_POST=1 and TLG_M4_DISPLAY=1, TLG_M4_DISPLAY_EXERCISE=1
  injects staged failures. Pass `recovery` to the same test. For a
  separate takeover window, disable injection and use
  TLG_M4_DISPLAY_TIMERS=1 and `own`. GPU timers bracket the accepted
  submission and include batch boundaries. Do not benchmark with them.
* Use TLG_M4_POST_EXERCISE=1 and TLG_M4_FOG=1 with TLG_M4_FOG_EXERCISE=1
  and TLG_M4_FOG_VERIFY=1 for the fallback image checks. Use
  TLG_M4_S21=exercise and TLG_M4_S21_COMPOSE=1 with the usual decal and
  particle switches. `python3 -B tests/m4/recovery.py stats.json`
  checks all 22 outputs from the shared image checker. Collect this
  report via m4_post with display ownership enabled. Each value pair
  counts changed and unchanged reference outputs. A site with only
  unchanged samples remains open.
* With TLG_M4_PLAN=1 and TLG_M4_COUNTS=1 use
  `python3 -B tests/m4/compute_extra/counts.py stats.json`. Read the
  incomplete and unseen_large_batches arrays independently. Offset
  checks on tile arguments say nothing about GPU completion. Normal
  reconstruction counts belong to the separate mesh planner.
* Use TLG_M4_CASCADES=1 with TLG_M4_CASCADE_DEPTH=1 only in a diagnostic
  run. `python3 -B tests/m4/cascades/live.py zpassgen.json` reports the
  layer numbers that were active, changed, retained or restored. A
  sample after a clear starts with the cleared image. A sample for a
  restore starts immediately before the copy. Neither the matrix nor
  the list count proves independent selection. Unsupported or missing
  slots must remain with the game.

Run `python3 -B tests/m4/test_close.py` for the report controls. Always
inspect raw counts, missing windows and skips separately. These tools
make no decision on presentation or frame rate.

For the opt-in display exercise, run
`python3 -B tests/m4/transitions.py RUN resize` or replace `resize` with
`restart`. Input is the launch folder containing the game log and
samples.jsonl from drive-close.py. The command checks the off/on
counters and target recreation, or the checkpoint scene ID and loading overlay in the
game log. It measures increments after the final boundary only. An
absent pass stays open even when its cumulative comparison count is high.
The script can confirm that work resumed. It cannot certify history
contents after a reset, a pending cancellation or a change in resolution.

The directional depth report assumes the four 2048-square D32 layers
of the cave. A pair after a clear must start with the correct Hash64 for
that clear. Exit zero requires visible writes in all four layers. This
is a capture sanity check. Neither the restored contents nor a native
directional renderer are validated by it.

## Temporal resolve and combined cave evidence

Use the default-off `TLG_M4_TEMPORAL=check` to compare the colour and history targets at the S20 site. With `fault`, discard one of every 17 attempted plans before committing, retain the original in that case, and compare the candidate against the actual fallback. With `1`, issue the supported native draw. The game still selects the program, publishes prior inputs and flips the history. These modes do not implement TAA or FSR. The original C8 post adapter takes precedence.

The cave writes black history. The comparison saves the untouched reference, seeds the candidate history output white, and restores the reference on finish or abort. Every fifth call is eligible for comparison and every third of those for omission. This exercises both alternating images. Report unchanged scene colour and blind scene controls separately. A white result on a normal draw, a failed omission or a broken adjacent link cannot qualify.

Use `python3 -B tests/m4/temporal_report.py GAME.log` for check, or add `--fault` for the injected mode. Neither is an acceptance test of an execution-only log. The combined report takes five isolated runs with the same tested build. Supply the paired comparison, injected recovery, native execution, same-scene restart and shadow resize, in that order. The latter two use temporal comparison. Use the existing sampled statistics driver with camera, light, skin, transparency, display, late-read and view counters. The native and fault runs require directional recording evidence under private/comparisons.jsonl. Instructions and saved run identifiers are in the workspace document m4-closeout.md.

```sh
runs=(../../../../testdata/gbuffer-own/suncheckdepth{10,11,12,13,14})
python3 -B tests/m4/integrated.py "${runs[@]}"
python3 -B tests/m4/test_integrated.py "${runs[@]}"
```

The joint intervals cover both spotlights and the solid camera. Other measurements establish activity during the same launch. They do not identify a common final picture, authorize submission, or measure FPS. Counter samples may end with work in flight. Do not silently include the tail.
