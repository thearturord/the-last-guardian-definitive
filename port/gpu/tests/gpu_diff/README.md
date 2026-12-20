# Exact D32 comparison

In tlg-dev, run from port/gpu. Arguments are optional pairs of little-endian 2048 × 2048 float32 maps, reference first.

```bash
r=../../../../testdata/shadow-live
bash tests/gpu_diff/run.sh "$r"/live8/shot_005_{game,ours}.f32
bash tests/shadow_scene/vulkan/run.sh
```

The first test uses the hardware device. It checks the raw storage-buffer kernel against CompareDepth, including a partial workgroup and signed zero. The image test uploads the inputs to layer one, captures them at separate times, dispatches once and clears the slot before reading the result. For differences it fetches the two saved images on a later submission and compares them byte for byte with the uploads. The second test exercises shadow rendering and the comparison together on Mesa's software device. Both enable synchronization validation.

A caller must provide transfer-readable D32 aspects of equal dimensions in GENERAL layout, with producer and reuse barriers. Use one DepthPair per outstanding pair, call Begin before recording, capture each side exactly once, then Compare. Capture calls must be serialized on the CPU. Submit the commands in that order. Read Result only after completion. A null result, refused call or missing pair is an incomplete check. On a mismatch, Evidence needs a second ordered transfer to a readback buffer. Keep the pair until this transfer completes. Preserve the frame ID, view, version and control type alongside the pair.

The report counts bit differences exactly. Its first index is ~inverseFirst in row-major order. Its inclusive box is (~inverseLeft, ~inverseTop, right, bottom). Positions have meaning only for nonzero differences. MaxAbs is a floating-point diagnostic for finite depths. The pair still uses 32 MiB of private GPU storage at 2048 square, plus a 32-byte host-visible summary. The comparison reads both copies on the GPU. This is a validation tool, with no speed claim.

The game does not use this path yet. In particular, native_vkb_stream.cpp Outcheck can prerecord Reference after Finish on the CPU. Do not share mutable capture state between those workers. Its save/restore, downstream hashes, attachments and deliberate controls need independent coverage before switching any live check. The headless tests wait for the queue. A live integration must use completion values and bounded reservations instead.
