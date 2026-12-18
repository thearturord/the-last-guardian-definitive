# M4 cave replay

Run in the development container from `port/gpu`. No game executable is needed.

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

These are offline commissioning tests. Keep live replacement, fallback, resource retirement, timing and controls in their own evidence.
