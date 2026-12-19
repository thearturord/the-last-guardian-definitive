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

Before any takeover, verify that the version observed by the planner matches
the one used by the GPU. Account for the previous contents of the shared
particle pools, slot zero, uploads and all subsequent readers. Keep the
existing waits and the original path available.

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
