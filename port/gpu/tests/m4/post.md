# M4 post-processing and blur checks

The optional plan comparison now includes ten more compute programs. Each
selector takes published buffer sizes and image views. A view includes the
underlying texture, format, dimensions and mip range. The selectors return
the grid, buffer and image access modes, and sampler count. Only the observed
320×180 cave layouts are supported. The game still chooses the programs,
produces the bindings, records the dispatches and handles exposure and
end-of-pipe signals.

| Program | Bindings that matter for scheduling |
|---|---|
| Bright pass `1bc04615` | Three input views and four one-level outputs on the same texture, mips 0 to 3 |
| Bloom X `01a5ccff`, Y `4a263042` | Read a five-level view. Write one level, from mip 3 down to 0 |
| Bloom add `9ec12df2` | Read two five-level views. Write one of mips 2, 1 or 0 |
| Depth of field Y `0cb316f0`, X `0d3c17fd` | Colour and depth in. Vertical output feeds horizontal input |
| Post 1 `1ebf41f2` | First descriptor is the output. Reads the horizontal result, motion, depth and a half-size image |
| Post 2 `cc9d059f` | Output first again. Reads a separate colour input, bloom and two 64³ lookup tables |
| Bilateral X `a78f138e`, Y `3face583` | Two 160×90 R8 images trade places. These belong to the ambient occlusion sequence |

These are ten programs and 18 dispatches for a full sample. Exposure
(`252f2091`) already has a selector. A trace window is an interval in the
submitted stream. Draws, other dispatches, engine synchronization and
potentially work for other views can occur between its entries. The
projection into the planner is a dependency test only. Keep the full
ambient occlusion sequence and its resources together when scheduling.

## Submitted commands

Run under the shared heavy-work lock inside tlg-dev, from `port/gpu`.
Use an M4 library built with these selectors. The fixture consists of the
existing GFXReconstruct index and SPIR-V files from the same capture. It
contains no reference pixels.

```sh
export M4_LIBRARY="$(realpath ../out/gpu-effects/libtlggpu.so)"
root=../../../../testdata/graph-boundaries
modules="$root/check-11/modules"
out=$(mktemp -d)
python3 -B tests/m4/post_trace.py "$root/layouts11" "$modules" > "$out/post.jsonl"
bash tests/m4/run.sh --post "$out/post.jsonl"
python3 -B tests/m4/late_trace.py "$root/layouts11" "$modules" "$out/post.jsonl" > "$out/late.json"
bash tests/m4/run.sh --post-gpu "$modules"
```

The extractor joins each submitted command to its pipeline, push descriptors,
SPIR-V interface and image creation. Shader identifiers are normalized before
lookup. The trace check compares the library's plan with the submitted grid
and descriptor roles. It gives each distinct Vulkan image a logical resource
and treats buffer reads conservatively. It does not resolve separate handles
aliasing the same physical allocation. `PlanFrame` must order the connected
passes and refuse the five-level read when only the first four levels have a
producer. The companion control accepts the four produced levels. Artificial
mip contents exercise the replay version checks and damage controls.
With a library, two fresh processes also check the actual recorder's opt-in
selection and limits before, during and after two intervals.

### Late colour and transparency

`late_trace.py` joins the same submitted commands by sequence number, checks
the three AA draws and separates direct scene-colour draws from draws into
the image read by the final upscale. Its `pipelines` and `sampled_pipelines`
rows give pipeline ID, vertex count, use of a descriptor set, draw count
and shader hashes. Look up both shader stages in `gpu_shaders.orb_hash`.
Several hashes map to multiple templates. Use only a shared classification.

On layouts11, all 16 Post 2 commands consumed the output of the three AA
draws. Fourteen had a preceding Post 1 in the observed window. Thirteen
exposure commands could be paired with the preceding two-colour temporal
draw. The start of the capture omits the predecessor for one more.

In the 13 paired intervals, 451 particle draws targeted scene colour
directly. Another 872 targeted a separate image sampled by the 13
`postprocess_ps_upscale` draws (fragment hash `94f7606f`). A replay of
direct draws alone therefore omits an entire input to the composite.
The IDs 741 and 249 are local to this capture. Keep both paths, the depth
inputs, draw order and the actual composite when investigating S21.
These counts alone establish neither the exact engine callback nor which
texels changed. The effects capture separates the callback boundaries.

The GPU trial pins the two captured, buffer-free bilateral modules. It uses
a generated 160×90 pattern, checks both stages twice and requires a different
result with either dispatch omitted or with the wrong intermediate input.
A single changed byte must fail the version check. These tests establish
connectivity and repeatability only. They cannot establish game parity.

## Complete image capture

The designated live tester can add `TLG_SCENE_CAPTURE_POST=1` to an M4
whole-dispatch recording with groups enabled. It is independent of
`TLG_SCENE_CAPTURE_EFFECTS`. Leave `TLG_M4_PLAN=1` on for comparison counts.
The recorder caps each program at the expected number of dispatches, records
base mip and layer, and retains actual before and after images. A count
above or below the expected number fails replay. Make no timing claims from
this run.

```sh
M4_REQUIRE_POST=1 bash tests/m4/run.sh "$recording"
```

Check all ten programs and the connected inputs for each captured interval.
The bright pass gets independent scratch outputs only after the actual views
have passed the one-texture, four-disjoint-mips check. Reassemble reads from
the preceding private results. Require identical texels at the join and retain
untouched levels from the recording. The same check connects the two depth of
field stages and the blur pair. Post 2 imports its colour input. It cannot
use Post 1 output directly. The first reference capture (`m4ref1`,
19 Dec 2026) showed that one recorded interval is not one picture: an
interval first finishes the previous picture (the AA draws, Post 2 and the
display conversion) and only then runs exposure, the bright pass, bloom,
depth of field and Post 1 for the picture it lit. Post 2 therefore reads
the bloom of the interval before. The replay links it across the interval
boundary and counts the first interval of a burst as imported (107 linked
and 1 imported for six intervals). The display image is format 58 drawn
through a format 64 view. The comparison uses the raw words. Gaps, missing producers, wrong versions, an
unrecognized layout or a failed comparison block acceptance. A normal M4
replay of a dataset recorded without the switch gives no post image verdict.
Keep the original engine handoffs and fallback paths.
