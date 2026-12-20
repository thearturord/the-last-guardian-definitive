"""Audit the eight lighting dispatches and two S11 attachments per captured frame."""
import collections
import copy
import hashlib
import json
from pathlib import Path
import sys

if len(sys.argv) not in (2,3) or (len(sys.argv)==3 and sys.argv[2]!='--extended'):
    sys.exit("usage: reference.py DATASET [--extended]")
extended = len(sys.argv)==3
root = Path(sys.argv[1])
about = json.loads((root / "dataset.json").read_text())
frames = about["whole_frames"]
programs = [f"{int(h,16):016x}" for h in
            "9c667237 d3bcee20 63375a84 c7bc26c4 f3d1253d 775d0654 572b61b9 1930bb5e".split()]
seen = collections.defaultdict(collections.Counter)
commands = collections.defaultdict(list)
inputs = {}
errors = []
for line in (root / "dispatches.jsonl").open():
    row = json.loads(line)
    if "whole" not in row:
        continue
    w = row["whole"]
    idx = w["frame"]
    if not isinstance(idx, int) or not 0 <= idx < len(frames) or frames[idx]["n"] is None or w.get("missing"):
        errors.append(("unpaired or incomplete", idx, row["program"]))
        continue
    seen[idx][row["program"]] += 1
    if not extended or row["program"] in programs:
        commands[idx].append(row)
    if row["program"].endswith("c7bc26c4"):
        inputs[idx] = [x.get("before") for x in w["images"]]
rows = [json.loads(line) for line in (root / "frames.jsonl").open()]
expected = collections.Counter({h: 1 for h in programs})
def check_edges(rows):
    # Derive edges only from the actual commands and captured contents. A
    # partial overlap needs byte-level evidence, never a whole-resource guess.
    writes, colours = {}, {}
    buffers = images = 0
    if [r["program"] for r in rows] != programs or any(
            x["order"] >= y["order"] for x, y in zip(rows, rows[1:])):
        return False
    for step, row in enumerate(rows):
        w = row["whole"]
        if bool(w["indirect"]) != (step in (3, 4)):
            return False
        for slot, (base, size, output, piece, *_) in enumerate(row["bindings"]):
            if not base:
                continue  # inline descriptors
            end = base + size
            for (lo, hi), prior in writes.items():
                if lo < end and base < hi:
                    if (base, end) != (lo, hi) or not prior:
                        return False
                    if prior != (w["written_before"][slot] if output else piece):
                        return False
                    buffers += 1
            if output:
                writes[base, end] = piece
        for x in w["images"]:
            key = x["texture"]
            if key in colours:
                if not x["before"] or colours[key] != x["before"]:
                    return False
                images += 1
            if x["written"]:
                colours[key] = x["after"]
    return buffers >= 7 and images >= 2


ids = set()
for i, frame in enumerate(frames):
    n = frame["n"]
    if n is None:
        continue
    # Extended captures keep additional programs. Verify all multiplicities
    # before projecting onto the lighting chain. Never ignore a missing row.
    observed = collections.Counter({k:v for k,v in seen[i].items() if k in programs}) if extended else seen[i]
    if n in ids or not frame["seen_to_the_end"] or observed != expected or collections.Counter(frame["came_by"]) != seen[i]:
        errors.append(("dispatches", n, frame["came_by"], seen[i]))
    ids.add(n)
    rows_in_order = sorted(commands[i], key=lambda r: r["order"])
    if not check_edges(rows_in_order):
        errors.append(("unverified dispatch order or producer bytes", n))
    else:
        # Damage actual handoffs, preserving all command counts and IDs.
        for stage in (1, 4):
            damaged = copy.deepcopy(rows_in_order)
            if stage == 1:
                damaged[1]["whole"]["written_before"][0] = ""
            else:
                next(x for x in damaged[4]["whole"]["images"] if x["written"])["before"] = ""
            if check_edges(damaged):
                errors.append(("missed broken handoff", n, stage))
    matches = [r for r in rows if r.get("n") == n and "given_up" not in r]
    if collections.Counter(r.get("pass", "first") for r in matches) != collections.Counter(["gbuffer", "first", "second_light"]):
        errors.append(("camera or lights", n))
        continue
    camera = next(r for r in matches if r.get("pass") == "gbuffer")
    # The overlay also binds surface 0 for writes. Only substitute the native
    # bytes in this offline experiment if each original role survived unchanged.
    for k, binding in ((0,0), (1,2), (7,1)):
        piece = camera["snapshots"]["after"][k]["piece"]
        if not piece or len(inputs.get(i, [])) != 7 or inputs[i][binding] != piece:
            errors.append(("unproven geometry handoff", n, k))
    lights = sorted(r["frame_view"] for r in matches if r is not camera)
    if len(set(lights + [camera["frame_view"]])) != 3 or not all(lights):
        errors.append(("ambiguous light identities", n))
    # Include the producer's content keys, even when a texture reuses a saved piece.
    # The actual replay checks that each required piece can be resolved.
    versions = []
    for r in matches:
        for b in r["device"]["buffers"]:
            versions.append([r["frame_view"], "buffer", b[:3], b[4:]])
        for t in r["device"]["textures"]:
            versions.append([r["frame_view"], "texture", t["view"], t.get("content"), t.get("piece")])
    print("lights", lights, "bindings", len(versions), "version digest",
          hashlib.sha256(json.dumps(versions, sort_keys=True).encode()).hexdigest())
    ref = frame.get("s11", {})
    if ref.get("view") != camera["frame_view"] or ref.get("n") != n or "error" in ref:
        errors.append(("S11 pairing", n, ref.get("error")))
    for role in ["mask", "depth"]:
        x = ref.get("snapshots", {}).get(role, [])
        if (len(x) != 1 or not x[0].get("piece") or x[0]["view"] != ref[role+"_view"] or
                x[0]["size"][:2] != [320,180] or x[0]["depth"] != (role=="depth") or
                (role=="depth" and not x[0]["stencil"])):
            errors.append(("attachment", n, role))
    print("frame", n, "camera", camera["frame_view"], "depth/mask", ref.get("depth_view"), ref.get("mask_view"), "dispatches", sum(seen[i].values()))
if extended and (about["dispatches"]["left_out"] or about["dispatches"]["whole_missing_something"]
                 or sum(sum(counts.values()) for counts in seen.values()) != about["dispatches"]["whole"]):
    errors.append("incomplete extended program inventory")
if (not ids or ids != {r["n"] for r in rows if "given_up" not in r} or
        ids != set(range(about["bursts"] * about["frames_a_burst"])) or
        len(rows) != len(ids)*3 or about["given_up"] or about["frames"] != len(rows)):
    errors.append("frame set incomplete")
for name in ["dataset.json","frames.jsonl","dispatches.jsonl","pieces"]:
    with (root/name).open("rb") as f:
        print(name, hashlib.file_digest(f,"sha256").hexdigest())
print("library", (root/"lib.sha256").read_text().split()[0])
if errors:
    print("UNAVAILABLE",errors[:8])
    sys.exit(3)
print("PASS reference structure only",len(ids),"frames")
