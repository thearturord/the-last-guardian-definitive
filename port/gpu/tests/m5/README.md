# M5 release audit

Run from port/gpu. This analysis consumes the port's existing 40-byte coordination
events. No GPU or game process is needed for saved captures.

```sh
root=../../../../testdata
python3 -B tests/m5/test_release_audit.py
python3 -B tests/m5/release_audit.py "$root"/user-coord/log/{two_,wet_,trace_,m5audit1}*.bin
python3 -B "$root"/coord_check.py "$root"/user-coord/log/m5audit1.bin
python3 -B "$root"/gbuffer-own/trace_order.py m5audit1
```

The existing checks start with observed release order. This companion check
predicts which game submit reached by the resolver can release a held job,
then compares the prediction to the trace. Count **jobs**, not GPU submissions
or frame times. Job identity is local to one dump.

* The first prediction uses only a held job's own queue.
* The second preserves the resolver's held order within each queue. Each
  observed wait inherits the latest predicted release of all earlier visible
  signals. Later jobs on that queue inherit the wait. The trace lacks label
  identity. An unrelated older signal could delay the prediction. A missing
  producer can make it too early. These are model limitations, not evidence
  of an engine fault.
* Neither prediction moves a submit point. The two-graphics-cut exception
  is reported separately and never used to certify a prediction.
* Output is one JSON object per input. A nonzero exit indicates missing
  evidence, an order violation or a model discrepancy. Score the observed
  subset only. Zero IDs, the partial start, pending tail and submissions
  without a GPU interval are reported separately. An interval is not a
  completion or CPU-consumption receipt. Check the original dump counters
  for drops before using the results.

For a new diagnostic use the existing replay gate and rehearsal. The
workspace launcher can take DRIVER=../../wt/shadow-scene/port/gpu/tests/m5/capture.py
and EXPECT=both with the verified two-light M4 environment. Use a unique
output name. The driver requires the cave, counters for both spotlights
and geometry, and a complete 40-frame dump without dropped events. It
writes before.json, after.json, passes.json and capture.json to the run
directory. The binary stays under the isolated user profile's log folder.
The reports are sampled asynchronously. Do not equate their time windows
or infer FPS. See the M5 release audit in the workspace plan.

## Release scheduling experiment

`TLG_M5_SCHEDULE` defaults to the existing path. Run separate processes.

* `check` computes the candidate list at each publication. Pump still decides.
  Both its output order and the exact jobs and marks held back must agree.
* `1` uses SubmissionPlan for eligible lists. Earlier blocked jobs stop their
  queue. Every named, unresolved signal blocks the matching wait. No reordering
  across opaque producers, new queue or change to the publication contract.
  The PC also closes a submission at eligible native spotlight and camera
  packet ends. Never cut inside a query, on a side queue or in a graph task.
  An emergency falls back to Pump and excludes the run from acceptance.
* The authorizing publication of mutable game work remains necessary. The
  solver accepts a published bit as input. A native tag alone does not seal a
  guest resource. The two-cut and capacity exceptions are inherited hazards.

Run these in the shared heavy-work lock. Use the existing native replay stamp
for the exact binary and rehearse the launch guard. Keep separate recording,
display verification and untraced measurement runs. In the workspace launcher
use the M4 profile with both lights and the camera native. For a trace set
`TLG_QUERY_TRACE=1` and `TLG_M4_PRESENT_LIFETIME=1`. For display verification
use `TLG_M4_DISPLAY=verify TLG_M4_POST=check TLG_M4_POST_CONTROL=1`, which
retains the original display result. The presenter lifetime check instead
needs live replacement. For pace.py leave the query and coordination traces
off. Both scripts run under the same driver protocol as capture.py.

```sh
python3 -B -m unittest discover -s tests/m5
g++ -std=c++20 -O2 tests/m5/submission.cpp -o /tmp/m5-schedule
/tmp/m5-schedule
g++ -std=c++20 -O2 -Inative tests/m5/lifetime.cpp native/render_core/flights.cpp -o /tmp/m5-lifetime
root=../../../../testdata
dir="$root/gbuffer-own/$name"
trace="$root/user-coord/log/$name.bin"
python3 -B tests/m5/judge.py "$dir" check  # native for takeover, add --picture for display verification
python3 -B tests/m5/spans.py "$trace" "$dir"
/tmp/m5-lifetime < "$dir/ranges.txt"
```

Receipts use capture-local signal job IDs. This preserves reuse without
exporting guest label pointers. Every retained wait names all of its earlier
still-held producers. Already satisfied marks do not enter the held list.
The offline check reconstructs the release point and order from named edges
and publication events. The final partial cut is excluded. It checks deferred
callbacks against their covering timeline, actual table lookups after the
label wait and separate sampling and fence receipts per presenter tick. A
successful present call only proves acceptance by the presentation API.

Ranges are split wherever an observed use starts or ends. Host-import aliases
are tracked by mapped allocation and byte range. Other handles lack physical
identity. A graphics timeline completion covering the last observed use is
required. Each range goes through Flights separately, with failed reuse
attempts before completion and a successful claim afterwards. This is a
simulation on observed input. It cannot certify unobserved writes, descriptor
completeness, other queues or guest memory through a rename.

For timing, use the same M4 configuration in all four launches and the
pace.py driver with coordination capture, late audits and query tracing off.
Retain the run folders and the original library. Pass four independent
directories in chronological order (legacy, native, native, legacy) to
`python3 -B tests/m5/compare_pace.py`. The report checks takeover and
build identity, requires three windows per run and pools the observed
frame intervals. Clocks are sampled per window. These are frame intervals
from the game, not measurements of physical scanout or GPU throughput.

`python3 -B tests/m5/writers.py "$trace" "$dir"` counts untagged jobs
on the same queue whose declared buffer writes overlap each tagged job's
reads and were still unpublished at Hold. Each pair counts once. Work IDs
use native_vkb_stream.h. The trace cannot tell whether earlier writes
were fully overwritten, or whether the ranges include unused bytes.
`spans.py --prefix` restricts the simulation to the graphics timeline
covered by observed completions. Zero-ID uses before the first flip are
reported separately. Later missing mappings fail the check.

## Compute producers before release

On top of the live M5 trace configuration, `TLG_COORD_DECLARE=1` makes
the existing dispatch descriptions available. Add `TLG_M5_INPUTS=1`
to record them and the native external bindings after resolution. This
audit is off by default. It cannot authorize earlier submission.

Use the same trace and run folder as judge.py. For older captures use
`--reference-only` without `--plans`. Never count those as predictions.

```sh
python3 -B tests/m5/versions.py "$trace" "$dir" --jobs "$dir/writers.json" --plans "$dir/plans.txt"
g++ -std=c++20 -O2 -Inative tests/m5/routes.cpp native/render_core/frame_plan.cpp -o /tmp/m5-routes
/tmp/m5-routes < "$dir/plans.txt"
```

* Replay only job creation, pre-record declarations and Hold. No grant,
  release, submit ID, timestamps or shader labels enter this prediction.
  A second walk starts with the recorded Add order and actual buffer
  declarations. It subtracts earlier coverage backwards. Per-job agreement
  includes direction, range, the most recent declared writer of each
  subrange and remaining imports. The joined shader names and timeline
  values in the report are retrospective. `whole_stream_differs` identifies
  reads for which other writers also need to be modeled.
* One reported edge is one ordered pair of jobs. A whole-buffer argument
  declaration can span several independent view slots. A write may be
  sparse. Earlier writers are kept in the dependency chain. The first
  observed sample may already depend on a producer outside the capture.
* The frame planner test takes direct buffer overlaps since the preceding
  camera job, treats prior state as imported and every write as potentially
  partial, and checks that every overlapping writer reaches its consumer.
  It also removes a required import and leaves an outside writer pending.
  The generic graphics read stage is for dependency testing only.
* This slice does not certify allocations behind unrelated device handles,
  undeclared access, transitions, private constants, query or queue effects,
  CPU mutation, the full frame graph or a change to the issue 74 rule.
* The separate `logical_queues` section compares dispatch IDs from Hold
  on logical queues 0–64 against the final observed writer set for each
  native draw. Physical queue splits are rejected. This diagnostic can
  expose wetness work on another logical queue and opaque jobs even when
  the graphics check passes. It never grants graph export or release.
  Unqueued CPU uploads have no Hold. Count their recording ends relative
  to each consumer, separately from prediction. Even an earlier recording
  end cannot prove the GPU finished or that host bytes are stable.

## M5 upload, lighting and post-combine audit

`TLG_M5_BOUNDARIES=1` is a separate opt-in. It replaces the source of
eligible small CPU uploads even outside the trace. Leave it off for the
baseline. Full, aligned 448- or 1,920-byte updates must come from the normal
CPU unmap or explicit CPU update path with a known device allocation, no
device writer flag and a mapped source. Other writes retain the old path.
A snapshot belongs to its queued job, then vkCmdUpdateBuffer copies it
into the recording. The destination still needs its normal lifetime and
synchronization. Never infer the semantic role from length alone.

Use the same trace configuration as above, including `TLG_M5_INPUTS=1`
and `TLG_COORD_DECLARE=1`. The current coverage is the 320×180 cave, one
physical queue, AA and frame generation off. Only an armed trace asks for
conditional declarations. The normal scheduler still sees these jobs as
opaque and still honors NoPrerecordNext and the game's release decision.
The graph audit receives both branches before Hold. It conservatively
includes the original commands, the tile and deferred table copies, native
descriptors, indirect arguments, prior scene colour and any comparison
image and readback. Selection is reported separately during recording.
A pending AA change, additional AA/FG work, debug tap, dump or unmodeled
copy blocks acceptance. Nothing in these reports constitutes authority
to submit early.

Run the GPU replay and launch rehearsal first. For the offline unit tests
and a captured native window, from port/gpu under the shared lock, run

```sh
g++ -std=c++20 -O2 -Inative tests/m5/publication.cpp -o /tmp/m5-publish
/tmp/m5-publish
python3 -B -m unittest discover -s tests/m5
python3 -B tests/m5/versions.py "$trace" "$dir" --boundaries --datasets "$root/scene-replay" \
    --jobs "$dir/writers.json" --plans "$dir/verified.txt"
g++ -std=c++20 -O2 -Inative tests/m5/routes.cpp native/render_core/frame_plan.cpp -o /tmp/m5-routes
/tmp/m5-routes < "$dir/verified.txt"
```

* `--boundaries` requires all seven programs and checks logical queues
  0–64 against the same physical stream. It consumes snapshots at Prepare
  and dispatches at Hold, without grants, Add values or recorded decisions.
  The exported graph slice includes frozen transfers (bit 31 on a writer ID)
  and logical dispatches. The drop, trace identity and stable window checks
  still apply. Use a fresh output name and only consume it after success.
* Inspect the raw verdict and the nested `boundaries` verdict. The latter
  checks source and device-buffer identity, the two packed matrix bindings,
  publication versus command tags, ordinary dispatch declarations, chosen
  branch and descriptor sizes. It derives counts from light11 and m4ref1
  and includes the separate native transfer and indirect operations. Tags
  are diagnostic checks for mutation. The stored bytes are authoritative.
* Selected extras come from the actual packet description used by the
  recorder. This is not a second Vulkan command capture. An independent
  recorded shader layout checks sizes and multiplicities. Test faults
  include a removed descriptor, an AA change at record time and stale
  upload data. Multiple instances may reference one packed stream.
* Recovery can choose fewer accesses than the conservative union.
  Such a window can explain fallback behavior but cannot pass an exact
  plan export. Do not waive strict differences or infer full image parity
  from an access check.

For a live capture use `TLG_M5_ALIGN=1` with the capture driver. This
allocates the ring in a separate short warmup, lets eight flips go by and
arms the normal 40-interval trace on the next flip signal. Keep the warmup
status separately. The alignment is best effort. A leading unidentifiable
packet, missing producer or truncated capture still fails. Use both the
release judge and the versions judge. One passing never excuses the other.
For leases run `spans.py` on both the full capture and its `--prefix`.
A receipt for the prefix says nothing about work still in flight at the end.

For a separate late-refusal trial use `TLG_M5_CHECK_LATE=1` as well.
After capture the driver restores own mode and requires new GPU counts for
both stages. Run the normal release check, then from port/gpu run

```sh
python3 -B tests/m5/versions.py "$trace" "$dir" --boundaries > "$dir/refused.json"
# The strict command above must reject the non-native capture.
python3 -B tests/m5/recovery.py "$dir" "$dir/refused.json"
```

The recovery judge requires all six programs to take the ordinary path,
refuses unrelated errors and independently predicts that path's complete
graphics job order, bindings, writers and imports without private extras.
It cannot issue native evidence. Keep the original errors. A natural mix
of early refusals and native work also fails full-native certification.

The hazard tag is thread-local. In a verification trace an adjacent
Work::Other job may repeat the preceding dispatch tag on the same thread.
The report counts these separately as `other_with_shader_tag` for the
observed broad hazard class. A real dispatch still requires its own
contract. No resource use is dropped from the observed writer audit.

## Physical upload packets and cross-frame imports

The opt-in candidate runs on one physical queue with both
`TLG_M5_SCHEDULE=1` and `TLG_M5_BOUNDARIES=1`. Existing game work retains
its publication and completion protocol. Never disable release-at-submit.
The transfer modes extend the set of frozen source sizes to include
6,400, 65,536 and 491,520 bytes. The same full unmap or explicit update,
generation, backing and writer checks apply. vkCmdUpdateBuffer consumes
the private bytes in chunks of at most 64 KiB.

| TLG_M5_PACKET | Scope |
|---|---|
| unset or 0 | Existing matrix trial with no extra copies or cuts |
| check | Freeze the additional sources. Count eligible batches. Keep normal cuts. |
| reject | Same copies. Inject refusal at each eligible cut. |
| 1 | Finish a verified upload-only batch on the existing timeline. |

A frozen upload is already an unqueued job. It never grants a queued
draw permission to run. The new decision concerns when to close and
deliver that physical batch. It cannot reach into the held list. A mixed
batch, active query, an extra operation on a transfer, another queue or
an emergency blocks the cut. Native attachments, transitions, imported
images and CPU callbacks stay on their original path.

Run the exact binary replay and launch rehearsal, then use the aligned
capture procedure above, starting with check mode. Run the existing
release, receipt, order and boundary judges before these additional checks.
From port/gpu, use a fresh output directory for each report.

```sh
g++ -std=c++20 -Wall -Wextra -Werror -Inative tests/m5/packet.cpp -o /tmp/m5-packets
/tmp/m5-packets
python3 -B -m unittest discover -s tests/m5
python3 -B tests/m5/imports.py "$dir" --manifest "$out/imports.jsonl" --leases "$out/leases.txt"
/tmp/m5-lifetime < "$out/leases.txt"
python3 -B tests/m5/transfer.py "$dir" "$mode"
```

The manifest uses trace-local identities, split byte intervals and
graphics timeline values. Epochs follow observed flips. For every read
that still needs external contents it lists the latest overlapping
declared writers and any gaps. Partial image writes keep prior contents.
Only a verified full upload can initialize a range in this audit.
Mapped aliases share an identity. Device-only handles without allocation
records are opaque to alias analysis. The post-capture graphics completion
must cover the observed tail. A lease check cannot prove the absence of
a later undisclosed reader. Leave the live destruction guards in place.

The offline candidate uses only enqueue, resolve, flip, prepare and hold
events, including publication metadata. No grants, game submit points or
recording results enter it. Check proposed ends independently against
all physical members, command payloads, submission and completion. Report
end decisions separately from queue submissions before the next game cut.
When timing, use pace.py on four independent launches in 0,1,1,0 order
and compare_pace.py --transfers. Both arms keep M5 scheduling and the
matrix snapshots. This comparison includes the additional copies.

The flip-only forecast is retained. The second forecast treats unlocked
Other work at Resolve as a *possible* fresh prefix. Neither forecast
authorizes submission. A single unexpected member, missed cut or extra
cut fails the physical check. In check and reject modes the packet stays
open, so several threshold hits can describe the same batch.

The default lease export rejects all missing IDs. With --pin-start only,
an anonymous prefix must be confined to a single submitted value before
the first flip. Pin every overlapping observed allocation range through
the final value and give those touches no producer credit. Keep the
anonymous counts visible. This cannot prove their individual identities.
The draw test compares a frozen early writer model to the later grant
records to count draws that could not be issued immediately at Hold.

### Camera history, light mask and scene colour

Run from port/gpu. Use the existing whole-recording store and the shared
heavy-work lock. The Python piece reader uses Python 3.14+ compression.zstd.
Keep private inputs, device addresses and dumps outside Git.

```bash
python3 -B tests/m5/history.py "$root/scene-replay/light11"
python3 -B tests/m5/carry.py "$root/scene-replay/m4ref1"
bash tests/m5/carry.sh "$root/scene-replay/m4ref1"
python3 -B -m unittest discover -s tests/m5
```

history.py checks bytes sampled from the skinning output and the subsequent
camera input within each of two bursts. It does not infer a link from equal
addresses. carry.py checks the previous interval before post and reports
whether the recording also has the end of S21. Earlier recordings lack S21.
The GPU control uses the game's tile data and three deferred programs. It
runs twice on the original seed, then with the previous transparency result
and finally with the earlier temporal draw. Outside the marked pixels it
requires exact original output even under the change. These controls don't
include the game simulation or a second full rendering of the entire frame.

For both arms keep TLG_M5_SCHEDULE=1, TLG_M5_INPUTS=1,
TLG_M5_BOUNDARIES=1 and TLG_M5_PACKET=check. The last switch observes
transfer candidates with snapshots and no independent upload cuts. Leave
record-ahead, general pre-recording and the query lane off. Change only
TLG_M5_CAMERA_RECORD from 0 to 1. Capture the coordinated trace and a fresh
GPU completion via capture.py. Keep the existing order, receipt, versions,
lease and takeover tests. Also run the following, adding --lane only for 1.

```bash
python3 -B tests/m5/chain.py "$dir" --manifest "$out/roles.jsonl"
python3 -B tests/m5/compare_pace.py --camera "$a1" "$b1" "$b2" "$a2"
```

The role check needs capture events 53–56 and a complete standard cave
sequence. Follow submitted Add order, including when a camera worker
records earlier. The resolver can prepare graphics bindings on its own.
A command buffer reaches the GPU only after a normal queue grant. Handle
identity on device-only storage cannot exclude an unobserved allocation
alias. The last reader here means the last observed overlapping reader
before an overwrite, bounded by the recording. Keep the lifetime guards.

The display test repeats the same unsplit native path against captured HDR
bytes, then divides the connected commands into seven primary buffers on
one queue. No idle wait is inserted between buffers. The display replay
starts at recorded post inputs, includes no non-empty overlay and stops
at conversion. It cannot certify scanout or whole-frame equivalence.

### Draw decisions at Hold

Set TLG_M5_DRAW_GRAPH=1 alongside the standard M5 native trace configuration
with both lights and the camera taken over. Keep TLG_M5_CAMERA_RECORD=0,
TLG_M5_PACKET=check, TLG_M5_ALIGN=1, TLG_M5_INPUTS=1 and
TLG_M5_BOUNDARIES=1. Use the same marker, lifetime and callback checks
as the camera trial. Do not combine with record-ahead or the query lane.

```bash
python3 -B tests/m5/admission.py --original "$original"
python3 -B tests/m5/judge.py "$trace" native --draw-graph
python3 -B tests/m5/judge.py "$private" native --draw-graph --picture
```

The first command withholds all grants, submissions and recorded accesses
until the prediction is complete. It requires the old per-draw grant to
have the same publication as a mandatory earlier writer. The other two
commands require event 57 at Hold, that writer and buffer range, and
zero separate grants for the native draws. Run versions.py with
--boundaries as well. This second check uses observed accesses and mapped
aliases. A matching buffer is a positive dependency only. Never infer that
other buffers are independent. The producer's external publication and the
entire earlier stream prefix still gate release. The camera timestamps in
chain.py use that producer's grant when grant_scope is producer.

### Matched display inputs

Run this from the workspace in tlg-dev under the shared lock. Keep the
dataset, generated programs and results local.

```bash
bazzite-tools/bin/tlg-heavy --who m5 bash wt/shadow-scene/port/gpu/tests/m5/paired.sh \
  testdata/scene-replay/m4ref1 wt/shadow-scene/port/out/gpu-shadow/libtlggpu.so
```

The reference program uses the recorded shader choices, grids, descriptors
and constants. It recomputes bloom, depth of field, Post 1, three SMAA
draws, Post 2 and conversion twice, then corrupts the carried colour.
The second branch uses the built library and the existing display replay.
Both branches must reproduce the same five recorded HDR attachments.
Compare within one burst. Keep exposure, history, depth and ancillary
textures fixed. The first interval has no previous picture in this burst.
A change between Post 2 and conversion invalidates this comparison.
This covers every output pixel from the recorded post inputs, excluding
upstream scene construction, active UI and swapchain presentation.

### Publication groups

Run producer_groups.py TRACE and producer_groups.py TRACE --preserve after
the admission and receipt checks. The first projects full overwrites.
The second follows earlier overlapping writers as well. Both reset on
each flip and keep unmapped histories external. The prediction uses no
grant, submit or completion. Recorded grants then show how many earlier
jobs were pending at each draw and how many distinct publications they
shared. Do not infer independence from distinct handles, declare an image
initialized, release work or recycle memory based on either projection.

### Extended reference

In the existing isolated cave recorder set TLG_SCENE_CAPTURE_FORWARD to 4
for both S16 lists and the camera transparency draws, or 5 to also sample
fog application and late decals. Keep GROUPS, WHOLE, POST and EFFECTS on
under TLG_SCENE_CAPTURE_, with TLG_DECAL_GEN=0 for the recorded commands.
Use four bursts of three with a gap of seven, 60 views after loading in the
supported scene. Keep UI enabled. A single missing dispatch, an intervening
overlay or an unpaired camera invalidates the combined no-overlay result.

Run each command serially in tlg-dev from the workspace. Use the same
verified library and dataset for both. Use an unused directory for
$handoff. The directory holds private colour readbacks for this test.

```bash
gpu=wt/shadow-scene/port/gpu
lib=wt/shadow-scene/port/out/gpu-shadow/libtlggpu.so
set -euo pipefail
export TLG_FORWARD_COLOUR=1 TLG_FORWARD_LEADING=1
bazzite-tools/bin/tlg-heavy --who m5 bash "$gpu/tests/m5/scene.sh" "$data" "$lib" "$handoff" >"$upstream_log"
bazzite-tools/bin/tlg-heavy --who m5 bash "$gpu/tests/m5/paired.sh" "$data" "$lib" --layers "$handoff/scene" >"$display_log"
```

scene.sh checks the complete dispatch inventory before the eight-program
lighting projection. The additional facing cull can only vary in the order
of its live IDs. Report counts separately and require exact arguments,
multiset and unused bytes. The two forward groups have different depth
views. Check attachments and stencil whenever a pass hands them back.

paired.sh --layers verifies adjacent history within each burst. S21 uses
the library plan, with captured shaders, depth reduction and textures.
Compare the reduced target and the full scene to the capture. Repeat the
original draws and omit each strip family and the composite separately.
Carry the resulting full colour into the post reference. The library display
arm uses the same content at that boundary. Exposure, history at each new
burst, masks, auxiliary inputs, occupied UI and physical presentation
remain separate evidence. Two matching stage tests do not establish the
lifetime or release of the original shared GPU images.

Mode 5 adds the two colour changes between S16 and S20. Check the S16
output against the fog input, both fog outputs against their captured
consumers, then the late shadow mask and indexed decals. The constant
sampler for the fog triangle comes from the actual descriptor push in
the light11 trace (pipeline 3295, sampler 3291, binding 12). See layers.cpp.
The two box draws consume the recorded shadow versions. A matching late
shadow input alone does not establish that the independently published
version would always produce identical masks.

The scene test uses the published-material reference. At a burst end
TLG_M5_TAIL_REFERENCE=1 also permits a diagnostic using the same interval's
camera memory to obtain a later version of the very same material. Require
an exact reproduction in draw order and retain the original pixel count.
Never publish the later version in place of the chosen scene version.
This diagnostic does not date a shader read.

To check the boundary between the two runs, save complete stdout from
scene.sh and paired.sh --layers separately, without terminal decorations.
Use set -o pipefail if using tee. Run the following with both logs.

```bash
python3 -B "$gpu/tests/m5/join.py" "$data" "$lib" "$upstream_log" "$display_log"
```

The join requires mode 5, all identities and all late boundaries. It
compares original commands on published inputs with native results.
Keep the raw branch. The matched branch carries the actual two S16
colours for independent checks. Fog, decals and temporal use the same
recorded commands on the resulting colour with separate temporal histories.
Each burst imports its first history. The reference and native particle
orders must still agree on the new temporal output. The reference then
rebuilds every bloom level, depth of field, AA, Post 1, Post 2 and HDR
twice. The library receives the scene at the exit from transparency and
must reproduce those outputs, including split submissions. A one-bit fault
in the expected HDR readback must fail on all four display comparisons.
join.py reports the raw count beside the result for published inputs.
Fresh matched references are private to the run. The ordinary launch gate
clears the alternate inputs. Use the mode without $handoff only for
separate partial replays.
These tests share recorded versions across process boundaries. They do
not drive presentation or prove cross-queue lifetime.

### Producer allocation lifetime

Enable TLG_M5_PRODUCERS=1 for the aligned M5 coordination capture with
TLG_M5_INPUTS=1, TLG_COORD_DECLARE=1, TLG_M5_DRAW_GRAPH=1 and
TLG_M5_SCHEDULE=1. Use the normal multi-recorder graphics path. Turn off
early recording of dispatches. A token that has already been recorded
cannot take a new ticket. Run the normal replay gate and rehearsal first.
The following commands analyze an existing capture from this directory.

```sh
python3 -B judge.py "$folder" native --draw-graph
python3 -B admission.py "$folder"
python3 -B producer_groups.py "$folder" --preserve
python3 -B handoff.py "$folder"
```

Events 58–61 associate the original declaration index with the request,
registry ID, paired write stamps, graphics sequence and recording ticket.
Keep per-job counts separate from unique handles. A matched watchable
object can have no observed write, an open announcement or a closed
stamp. None proves complete initialization. A busy deletion lock, a
different backing or a rewritten version gets no additional retention.
The normal queue release and original destruction rules remain in force.

A ticket covers matching device inputs in a batch. It cannot cover
unobserved aliases, CPU overwrites or a later write to still-live memory.
Verify submission order, callbacks, queries and actual producer reads
separately. The final completion sample may follow the trace. Never use
this diagnostic to set producer_authorized or report an FPS gain.

### Which decision actually controls a draw?

Run these on a complete M5 graphics trace with native scheduling and
`TLG_M5_DRAW_GRAPH=1`. Use the ordinary graphics route for the camera.
A camera recording token has a different release contract.

```sh
f=../../../../testdata/gbuffer-own/m5own1
python3 -B tests/m5/grant_control.py "$f"
```

The counterfactual restores a grant at the next graphics decision for every
admitted draw. Check actual ordered releases and callbacks with both policies.
Then flip one bit of each admission's buffer handle. The queue can still
produce exactly that order. The binding check must independently reject
the false handles. An admission count alone cannot show changed timing.
The projected planner test in routes.cpp also holds pass order fixed and
moves a read by a single byte into and out of a selected writer's range.

### Read-only inputs of graphics dispatches

Use the producer configuration above and set `TLG_M5_SNAPSHOTS=check` to
compare private copies with the original frame ring at graphics handoff.
Mode `reject` damages the private copies and requires the original binding.
Mode `1` permits exact copies under the normal graphics guard. The original
ranges stay in the hazard tracker. Pose copies cover the published active
matrices, even when the descriptor covers a larger reserved range.
The two additional trace records are 62 (handoff comparison) and 63
(binding used by the recorder). The offline checker reconstructs expected
coverage from the original declarations, ring mapping and shader ids.

```sh
python3 -B tests/m5/snapshots.py "$f" check  # use a snapshot capture and its actual mode
python3 -B tests/m5/pose_prefix.py "$f"
```

The prefix report uses later observations to locate the actual pose batch
in physical queue order. It estimates the interval from the final Hold to
graphics publication. An earlier job without declared accesses is unknown.
The report gives no permission to reorder jobs or bypass issue 74.

For the pose prefix, run snapshots.py and handoff.py first on the same
trace. The projection uses actual order, a retained ticket, closed input
stamps and a private pose to estimate a contiguous prefix. It stops at
the first interleaved command or unexplained input. The prefix uses facts
from the ordinary handoff. No early decision can rely on those future facts.
The trace emits QueueSubmit after submission. A later event establishes
neither GPU start time nor time saved. Report split predecessors separately.

## Graphics release at the end of scene publication

The optional `TLG_M5_SEAL` experiment works with `TLG_M5_SCHEDULE=1`,
both native lights, native camera and the normal parallel recorder. Leave
`TLG_M5_DRAW_GRAPH`, early recording, the side queue and speculative
authorization off. This path requires the two typed flip sites enclosing
one compute kick on the producing thread. It checks the previous graphics
completion, input closure and the entire ordered list before removing even
one job. Native pass tags identify the supported shape. They cannot grant
permission to execute earlier writes. Compute still needs its own publication.
The later graphics submit acknowledges the timeline and releases the game's
completion notifications. An absent producer or incompatible list leaves
the normal pump in charge.

* Unset or `off` keeps the conventional graphics handoff.
* `check` observes readiness. With `TLG_M5_SNAPSHOTS=check` and the producer
  trace enabled, it also compares sampled ring contents at both points.
* `probe` delays entry to the original submit for 35 ms while a trace
  is armed. Count the returns from real queue submissions before that entry,
  along with the time when the resolver closed the work. Do not time this arm.
* `pulse` intentionally refuses every fourth eligible publication to exercise
  whole-frame fallback and subsequent takeover.
* `1` sends the eligible list without the diagnostic delay.

The flip events in the coordination trace are 64 (final inputs), 65 (reason
and work counts), 66 (last physical timeline and marker count), 67 (original
caller), 68 (acknowledgment), 69 (presentation comparison), 70 (ring sample).
`TLG_M5_PIXELS=1` needs the live display path, an armed trace and matching
1 to 1 SDR or packed HDR10 formats. The acquired swapchain image includes the game's own UI.
The destination is copied before the optional PC overlay. The audit checks
the entire destination including bars, a one-bit control and the reuse fence.
It cannot measure what the desktop compositor shows or input-to-photon time.

From port/gpu, use the shared workload lock. Rebuild the library and pass the
full replay and driver rehearsal before any launch. For an ordinary capture
`held.cpp` uses the real preflight on the work list, withholding graphics
grants. It cannot infer query nesting or label addresses from that file.
Use the separate edge walk and the scope tests too.

```sh
g++ -std=c++20 -Wall -Wextra -Werror -O2 -Inative tests/m5/frame_seal.cpp -o /tmp/m5-frame-seal
/tmp/m5-frame-seal
g++ -std=c++20 -Wall -Wextra -Werror -O2 -Inative tests/m5/held.cpp -o /tmp/m5-held
/tmp/m5-held < "$trace"
python3 -B tests/m5/receipts.py "$trace" --mode 1
python3 -B tests/m5/seal.py "$f" probe --pixels
python3 -B tests/m5/seal.py "$f" 1 --picture
```

Use a different directory for each arm. The picture check runs against
the original display programs on shared input. Use live replacement for the
pixel check. To compare four uninstrumented pace directories in off, on,
on, off order, without the diagnostics, use the following command.

```sh
PYTHONPATH=tests/m5 python3 -B -c 'from pathlib import Path; import seal,sys,json; print(json.dumps(seal.compare([Path(p) for p in sys.argv[1:]]),indent=2))' "$a" "$b" "$c" "$d"
```

## Short first submission

Use the normal replay gate on the built library, then the native seal profile.
Keep both spotlight passes, geometry, release, split threshold 512 and two
recorders fixed. TLG_M5_FIRST_BATCH is off unless set to 16, 32, 64 or 96
with TLG_M5_SEAL=1. The experimental unit is closed once after preflight.
TLG_M5_HEAD_TIMING=1 records recent CPU and calibrated GPU intervals. Keep
that observer off for throughput measurements. The trace and picture cases
use capture.py, and the timing and throughput cases use pace.py.

From port/gpu, use the saved launch directories as follows.

```sh
python3 -B tests/m5/first_trace.py "$trace" --weight 32
python3 -B tests/m5/first_trace.py "$picture" --weight 32 --picture
python3 -B tests/m5/first_batch.py --weight 0 --timed "$normal_timing"
python3 -B tests/m5/first_batch.py --weight 32 --timed "$trial_timing"
python3 -B tests/m5/first_batch.py --weight 32 "$a1" "$b1" "$b2" "$a2"
```

A and B use identical libraries with the switch off and on respectively.
The check rejects mixed release authority, missed cuts, stale presentation
and cross-build comparisons. A job holding resolved bindings is not evidence
that the buffers can be read before their producers publish them. CPU job
scopes may contain waits. GPU gaps between stamped commands can include
presentation and other work. Never use instrumented traces to claim FPS.

## Producer-reported upload sizes

The default keeps the existing changed-page comparison and the M5 recording
schedule. Only an explicit in-place vertex-cluster update
from the verified map caller can take the shortcut. Stale and unknown writes
keep full comparisons. The counter snapshot is published every 64 calls, so use
a launch-wide counter delta and separate frame timing intervals.

* Set TLG_VKB_PRODUCER_RANGE to 0 for the full-scan baseline.
* Set it to 1 to audit every predicted suffix and still compare the whole buffer.
* Leave it unset or set it to 2 for reduced scans with a full audit every
  64 eligible jobs. Stop on any suffix
  miss. An unannounced write could be stale until the next complete comparison.

From port/gpu, use Python 3.14+ for recorded memory. The base sweeps contain
only snapshots. They cannot verify that every live change was announced.

```sh
root=../../../../testdata
g++ -std=c++20 -Wall -Wextra -Werror -O2 -Inative tests/m5/producer_range.cpp -o /tmp/producer-range
/tmp/producer-range
env -u TLG_VKB_PRODUCER_RANGE /tmp/producer-range 2
for m in 0 1 2; do TLG_VKB_PRODUCER_RANGE="$m" /tmp/producer-range "$m" || exit 1; done
TLG_VKB_PRODUCER_RANGE= /tmp/producer-range 0
TLG_VKB_PRODUCER_RANGE=20 /tmp/producer-range 0
python3 -B tests/m5/producer_capture.py "$root"/scene-replay/{two1,cave3,light11,m4ref1,m5burst5}
python3 -B -m unittest discover -s tests/m5 -p test_producer_range.py
```

Keep the normal library replay and S21 checks, isolated profiles, ownership and
pixel controls. Use the existing M5 trace run with throughput arm b, followed by
four uninstrumented pace launches in order 0, 2, 2, 0. Check the trace with
seal.py and the timing windows with first_batch.py at weight zero. Then run

```sh
python3 -B tests/m5/range_report.py --audit 1 "$root"/gbuffer-own/lapprcheck1
python3 -B tests/m5/range_report.py --audit 2 "$root"/gbuffer-own/lapprcheck2
python3 -B tests/m5/range_report.py "$root"/gbuffer-own/{lappra1,lapprb1,lapprb2,lappra2}
```

Use the actual run directory names if a window fails the established M5 gate.
Only lab counters and public code belong in the repository. Keep proprietary
frame data and run logs in the workspace.
