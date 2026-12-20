# Directional depth and shadow readers

Run from port/gpu in tlg-dev under the shared workload lock.

```sh
bash tests/m4/cascades/run.sh
bash tests/m4/cascades/run.sh ../../../../testdata/graph-boundaries/layouts11
```

The first invocation needs no captures. It checks S1 command ordering, the
frame graph, valid layers, physical overlap and reservation through the last
queue. The two-queue case is a test of the planner only. It authorizes no
change to the real queues or game release boundaries.

The second also uses the original light11 Vulkan recording indexed by
submitted.py. It scans commands.jsonl, states.jsonl and resolved.jsonl.
The full pass takes longer because it reconstructs all submissions. To
keep the intermediate list, run

```sh
python3 -B tests/vulkan_trace/shadow_lifetime.py ../../../../testdata/graph-boundaries/layouts11 --export /tmp/shadow-uses.txt
```

Each row gives submitted command number, submission, image, access and
Vulkan operation. A set reference is the union of possible bindings over
all updates of that set. A sample is a direct binding. Neither proves
which pixels a shader covered. The sampled windows stop at every index
gap. The full scan uses vkQueueSubmit order and joins the same sequence,
submission, command index and opcode back to every sampled row.

The C++ test groups the array writes between successive layer-zero clears.
It feeds **observed** refresh layers into the planner and tests the clear
and draw order, including layer draws split between submissions. It models
all untouched layers as retained. It cannot infer whether a far layer was
inactive, which objects cast, or the actual visibility of the GPU writes.
Read-only uses after the last group are summarized. The test compares no
depth pixels. Counts are pinned to this capture. Add a new case for other
recordings.

For live observation, TLG_M4_CASCADES=1 expands m4_cascade_requests.
The ordered comparison includes target selection even for an empty list,
view constants, Z passes, and the original decompress calls. A missing
cache lookup and a missing view on an existing cache object are separate
failures. Require positive sequence_equal, zero sequence_different, zero
per-layer differ, cache_lookup_missing and cache_view_missing. Compare
deltas over the intended window. Silent counters or inactive views provide
no positive evidence. An agreement is a CPU call sequence result only.
The switch never takes a cascade away from the original renderer.

For each captured group, the offline test also exercises Flights before
submission, at every distinct writer cut, and after the last possible
reader. It uses the captured submission numbers as simulated graphics
timeline values. No reuse is allowed before the corresponding value.
Only the order comes from the capture. The fixture's resource sizes and
completion calls are synthetic.
