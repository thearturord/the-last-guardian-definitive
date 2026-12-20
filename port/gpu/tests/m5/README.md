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
