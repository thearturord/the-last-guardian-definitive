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
