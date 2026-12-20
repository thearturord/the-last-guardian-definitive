# Camera particles in S21

Run `bash tests/m4/transparency.sh` in tlg-dev, under the shared heavy-work lock. It needs the completed light11 scene recording, layouts11 camera index with reference.log, check-11 shader modules and m4ref1 effects recording. Extra arguments are paths to finished camera recordings. They run only the independent scene and batch check. The script uses a private output directory and never starts the game.

## What the candidate knows

* Read categories 9–11 at the camera publication using the existing object reader, camera frustum and occluders. Use the same visibility predicate as the G-buffer. The test only uses the prepared lists after making the first plan.
* Priority is object +0xfc. Higher draws first. Keep scene order for equal priorities. This order may differ from the game's, since the camera cull appends from workers and 01e0d110 does not return equality.
* The ordinary second transparent call draws category 10 at camera size, then category 9 at reduced size. The selected emitter carries the material, primitive, range and shape. A primitive's count is its instance count. Its first particle is a shader constant. The submitted first vertex and first instance are both zero.
* Full draws replace destination alpha. Reduced draws start from opaque black and preserve or attenuate the remaining contribution from the background. The final triangle adds the reduced colour to scene colour multiplied by that remaining fraction, with RGB writes only.
* The rule covers the two observed blend families, four and seven vertices. A swapped camera, active fur, a third resolution with visible emitters, an unknown blend family or an unsupported shape stops the plan. A zero-instance section can still cause a target clear.

## What each comparison proves

1. The raw candidate and prepared batches have separate counts. A second, diagnostic plan uses the order of the camera's earlier cull list only after proving the visible IDs, categories and priorities. Sorting again by priority limits this override to ties. Every prepared packet including primitive, material, start, count, shape and blend has to match. A reorder within ties can still change pixels.
2. On light11 the test anchors each camera at the sampled deferred dispatch, then finds its temporal colour write and the following SMAA draws in one continuous queue sequence. Counting exposure windows alone pairs the wrong frames at the burst boundaries. It checks both strip streams, blend factors, targets, clear values, depth reduction and the composite. It reports argument equality separately from object equality. A Vulkan draw cannot by itself identify two particles with equal arguments. The trace lacks shader-input bytes.
3. On m4ref1 the six original scene colour snapshots from after20 to before23 must all be present for one view. Only the interval containing the transparent lists changes this attachment in the reference. This test makes no claim about other attachments or side effects.

## Evidence boundary

The offline planner checks above end at draw arguments. Independent live checks cover the two layer attachments. The optional connected check below also covers the resulting scene colour. A fully independent offline triangle replay still needs the starting colours, depth versions, samplers, material inputs and simulation buffers together. The 496-byte simulation constants are tested separately by the effects replay.

## S21 camera publication and the native strip path

This is an experimental path for the full and reduced S21 layers only.
The default is off. Leave the C8 decal experiment off when using this path.
It reuses the C8 draw encoder, stream staging, side effects and byte comparison.
The surrounding callbacks, depth reduction, clears, small target, final triangle
and release decisions retain their existing implementation. The simulated
particle pool remains an input. TLG_M4_PARTICLES controls its separate
compute command experiment.

* Run the normal library replay first. Also run
  `S21_LIBRARY=../out/gpu/libtlggpu.so bash tests/m4/transparency.sh` under
  the shared lock. This second check dynamically loads the publication and
  layer vetoes in the supplied library on the two recorded cameras. The
  separate S21 stamp records the exact tests and library. This check covers
  the input path. Neither offline test can establish live S21 colour equality.
* Set `TLG_DECAL_GEN=1` and `TLG_M4_S21=check` to run a same-frame comparison.
  Each native layer uses the same starting contents and restores the
  reference picture, including on an aborted check. Every fourth comparison
  deliberately omits all strips in that layer. Look at `/m4_s21` for the
  raw count of differences, same results on changed images and controls
  with or without a visible effect. Comparison threads can trail submission.
* `TLG_M4_S21=exercise` begins with the comparison, then tries a takeover
  independently per layer after at least eight exact changed images and a
  detected omission. It discards one partly recorded pass per layer after
  three commits. The ordinary draw path must run in its place. A split or a
  reported difference stops subsequent replacements of the affected layer.
* `TLG_M4_S21=1` directly tries the replacement. Require positive GPU counts
  and no splits. Compare against 0 in separate, equally configured launches
  with no scene capture. Keep CPU publication and layer costs separate.
  `particle_monitor.py` reads one local launch using the existing ownership
  checks. `particle_report.py` reports only steady windows with verified
  ownership of both spotlights and the G-buffer. An exercise run or a capture
  cannot produce an FPS result.

The scene thread supplies a value plan per frame slot. A new publication
invalidates both preceding layers for that slot. Selection is from scene
objects. Equal-priority emitters use the rank of the published cull result,
after checking membership, category and priority. The old batches remain
available for a whole-layer veto and fallback. They supply no strip packet
to the new encoder. At the draw boundary it binds the current pool and
material views, owns the per-draw constants and checks first particle,
vertex count, instance count and read-only depth. A private stream stage
keeps rejected partial recording away from scene colour. The port still
performs its original preparation and retains the material and texture
adapters. Do not remove object pins or the fallback on this evidence.

## Composed scene colour

With the existing S21 switches, add `TLG_M4_S21_COMPOSE=1` for the
ordinary 320×180 second list with both layers and a fresh depth reduction.
Keep it off for the baseline. Both modes use the same strips. The final
triangle uses the same typed fullscreen builder as AO. It names reduced
colour, reduced depth and scene depth, checks the bound targets, shaders
and fixed state and still uses inherited samplers and constant blocks.
Unlike the AO helper draws, this triangle has an input layout, fetch and
slot-zero buffer in the port variant key and draw description. The submitted
shader can consume zero Vulkan vertex attributes. Check the original
context bindings before trusting the pipeline.
The legacy outer loop keeps the viewport and shader transitions. Release
authority, depth reduction and clears are unchanged.

* In check mode the original strips and triangle run once. Save scene
  colour at the first layer and reduced colour after its clear. At the end
  of this call save both results, rewind both colours and replay the
  planned strips followed by the new triangle. Both versions sample the
  same read-only depth attachments. Finish or abort restores the original
  images. Missing layers and incomplete replays cannot earn an image pass.
* Each group of eight completed checks has four ordinary pictures, then
  one omission each of full strips, reduced strips and final triangle,
  then one forced abort after replaying both layers. The three detected
  counters refer to the **scene** result. An unchanged control is blind.
  The two restored counters are byte checks on the rollback copies. They
  do not measure the picture from a normal draw after a staged refusal.
* Exercise mode starts in check mode. It needs changed exact images,
  all three visible controls and restoration of both targets. It then
  discards a staged draw once per layer and once at the final triangle.
  The regular draw path handles refused work in the same frame. A missing
  timer or absence of subsequent takeovers invalidates the run.
* In direct replacement mode the counters on `/m4_s21` under `chain`
  distinguish committed triangles and GPU timestamps. `chain_low` is the
  reduced image checked within the connected replay. The per-layer
  comparisons in the previous section use the independent mode only.

Run `python3 -B tests/m4/particle_report_test.py` for negative verdict tests.
The integrated monitor expects `TLG_M4_AO=1` in the launch manifest and
checks the AO and simulation counters in addition to the two spotlights
and geometry. Each comparison window must be free of fallback. Use
`particle_report.py RUN_DIRECTORY` for its verdict. Timed runs report the
cost with the GPU timers enabled. They do not measure the cost without
instrumentation or represent a final post-processed frame.
