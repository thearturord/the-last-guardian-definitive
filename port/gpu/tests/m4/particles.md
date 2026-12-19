# M4 particle batch planning

The four SimParticle variants use groups of 64. Each batch supplies a count and
first index into the 240-byte records. The group count is rounded up from the
batch count. An empty batch, the game's skipped sentinel or a range outside the
pool cannot produce a plan. The constant buffer has a separate live count.

On the comparison path (`TLG_M4_PLAN=1`) the code reuses the values already
read for dependency checks. More than 16 nonzero slots can exhaust the wait
check's scratch array. This keeps the wait and still permits planning the
grid. `vkb.compute.m4_plan.programs[hash].multi_agree` counts exact agreements
on dispatches with more than one group along X. Check its delta alongside
`agree`, `differ`, `refused`, and `indirect`. A run with zero multi-group
coverage cannot validate the original failure. The game's shader, dispatch
and release rules are unchanged.

## Reproduction

From `port/gpu` under the shared heavy-work lock in tlg-dev, run

```sh
bash tests/m4/run.sh --particles ../../../../testdata/scene-replay/{m4groups1,m4groups4,m4groups5,m4live1,m4live2,m4live3,m4live4}
```

This checks the selector without a Vulkan device. Set `M4_LIBRARY` to test
the selector in a newly built library. An old binary has the old selector
signature and must be refused. Normal M4 replay uses the same constant
decoder and compares the output of the recorded shaders on the GPU.

* **Direct samples.** Read binding 0 of each captured dispatch and require
  the recorded grid and access mask. Change only the count across the 64
  boundary and require a different grid.
* **CPU lists.** Read the two rotating holders at guest global 069aeb00
  from the initial memory sweep. Use recorded layouts for shader keys
  08–0b and compare to the group formula in RenderScene on these entries.
  Report other variants separately. These lists can contain many larger
  batches than the per-shader samples. The sweep has no guaranteed pairing
  to the GPU work. Its entries provide input coverage only.

### Synthetic large dispatch

Run `bash tests/m4/run.sh --effects ../../../../testdata/scene-replay/m4live2`
for a focused GPU check, or set `M4_PARTICLE_TRIAL=1` for the same check
inside the full M4 replay. It requires the four audited shader modules.
For each, clone an active emitter record into disjoint slots of a private
pool. Compare the output of one 300-record command with the combined byte
changes from six independent 50-record calls. Their boundaries deliberately
differ from the GPU's groups of 64. Require a missing final group to change
the result. This exercises the grid and the command on synthetic data.
Report it separately from samples captured in the game. The focused run
also enables the HDR trial and skips the downstream geometry replay.

### Experimental batch commands

`TLG_M4_PARTICLES=1` is separate from the comparison. It copies the
published 496-byte constants, derives the grid, checks the write mask,
and issues with a private host-ring block only if the existing grid and
the dependency tracker's range agree. The shader, resource discovery,
simulation pools, dependencies, uploads, scratch buffers and submission
order remain inherited. Use `m4_particles` in the compute report. Verify
positive `recorded` and `multi` deltas and report all `unpublished`,
`unsupported` and `disagreed` fallbacks. None of these CPU counters prove
GPU execution. The ordinary path remains the default.

On a future short group capture, add `TLG_SCENE_CAPTURE_EFFECTS=1` to
the existing whole/groups configuration. Start with the game dispatch,
`TLG_M4_PLAN=1`, no upscale and the normal 320×180 HDR camera. The first
frame keeps the usual four particle samples. Frames 1–4 can each keep
one extra multi-group sample of a different program. The recorder saves
the CPU publication, the original GPU range just before dispatch and
the bound constants separately. A difference in any of the three rejects
the check. The original range is sampled before any optional staging.
Compare all bytes, including written pools' untouched portions, before using private
constants. Repeat with the particle switch and require
`M4_REQUIRE_PARTICLES=1` on that replay. Keep a capture gap, missing
larger jobs or a fallback visible in the report. Do not benchmark a
capture.

## Checking the later camera views

The same sparse CPU reader supports a separate check of the six cave
recordings with an HDR camera and SMAA mode 2. Run

```sh
bash tests/m4/run.sh --late-views ../../../../testdata/scene-replay/{m4groups4,m4groups5,m4live1,m4live2,m4live3,m4live4}
```

The test follows recorded memory updates in order, joins the G-buffer
camera to the late pass by frame and address, and checks the IDs read
from the environment against the captured targets. It reports how many
views had active shadow cascades, an S25 marker and matching overlay
contents. It checks recorded piece identities, not the final display.
The branch with a different environment slot, an alternate target,
Pro or a different anti-aliasing mode needs its own evidence.

In S21 the effects recording takes four extra 320×180 snapshots of the
same colour target. In sequence, `items21` follows the first callbacks,
`fullscreen21` follows fullscreen phase 1, `transparent21` follows the
transparent list and `after21` follows the remaining callbacks and setup.
The replay reports changed texels since the previous snapshot, including
the gap from `after21` to `before23`. Old data can only show the combined
change since `after20`. A zero delta alone cannot rule out commands,
depth, velocity or history effects. These are observations only.

The effects recording also snapshots the saved HDR source before overlays,
the source bound after the UI, and both sides of the actual output draw.
The normal replay checks this last conversion using the captured post-filter
input, a privately recorded draw and the camera's published reference white.
It checks the output attachment only. Presentation remains outside the test.

`M4_HDR_TRIAL=1` on older M4 data exercises the same command using the
private SMAA result. It checks repeatability and a deliberately wrong white
level. This is a pipeline test with zero game output comparisons. It makes
no assertion that the post-filter pass can be skipped.

`bash tests/m4/run.sh --sun DATASET ...` finds camera sweeps with active
directional cascades. It reports datasets without camera memory separately.
An inactive view cannot validate a shadow draw.

On a future sunlit scene, `TLG_M4_CASCADES=1` compares the model's requests
against the existing S1 path without changing any draws. Check the
`m4_cascade_requests` deltas per slot. Each active slot requests clear to
zero, clear to one, preserve, or restore. Selection can still yield an empty
list, so the report counts actual Z-pass calls separately. A texture handle
alone proves neither residency nor a valid previous depth. The planner
still refuses unready inputs. Reject a missing cache lookup or disagreement
and report unsupported counts and inactive frames separately. A matching
decision cannot verify depth contents or authorize takeover.
