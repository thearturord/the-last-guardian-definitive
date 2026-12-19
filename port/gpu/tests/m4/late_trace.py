# SPDX-License-Identifier: GPL-2.0-or-later
"""Join the submitted post dispatches to colour users in the same GFXR stream.

The sequence numbers are stream positions, not guest frame numbers. Keep
the camera's fresh scene colour and the earlier image read by AA separate.
No inference about visibility or pixels from attachment names alone.
"""
import json
import re
import sys
from collections import Counter
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "vulkan_trace"))
from rows import require


def target(a):
    t = a.get("targets") or []
    return t[0][0] if t and t[0] else None


def reads(a):
    return [x[1] for x in a["descriptors"] if x[0] == "SAMPLED_IMAGE"]


def stages(root, modules, wanted):
    result = {}
    with (root / "states.jsonl").open("rb") as file:
        for line in file:
            if b'"vkCreateGraphicsPipelines"' not in line:
                continue
            a = json.loads(line)["function"]["args"]
            for key, info in zip(a["pPipelines"], a["pCreateInfos"], strict=True):
                if key not in wanted:
                    continue
                shaders = []
                for stage in info["pStages"]:
                    data = (modules / ("sh%d" % stage["module"])).read_bytes()
                    names = {f"{int(s,16):08x}" for s in re.findall(rb"0x([0-9a-fA-F]{1,16})\x00", data)}
                    shaders.append(next(iter(names)) if len(names) == 1 else "unknown")
                result[key] = shaders
    require(len(result) == len(wanted), "missing graphics pipeline")
    return result


def inspect(root, modules, post):
    index = {x["seq"]: x for x in map(json.loads, post.open())}
    draws, scene, handoffs, missing = [], [], [], []
    intervals, last, pending = [], None, None
    auxiliary = []
    for row in map(json.loads, (root / "active.jsonl").open()):
        if not isinstance(row, list):
            continue
        seq, submit, _, op, a = row
        if last is not None and last+1 != seq:
            draws.clear()
            scene.clear()
            pending = None
        last = seq
        if op.startswith("Draw"):
            draws.append((seq, submit, a))
            scene.append((seq, submit, a))
        if seq not in index:
            continue
        r = index.pop(seq)
        require(op == "Dispatch" and [b[1] for b in a["descriptors"] if "IMAGE" in b[0]] ==
                [x[0] for x in r["images"]], "different capture")
        if r["shader"] == "1ebf41f2":
            pending = (seq, r["images"][0][0])
        elif r["shader"] == "cc9d059f":
            dest, source = (v[0] for v in r["images"][:2])
            if len(draws) < 3:
                missing.append(seq)
            else:
                edge, weights, blend = (e[2] for e in draws[-3:])
                require(all(d.get("vertexCount") == 3 for d in (edge, weights, blend)) and
                        reads(edge) == [dest] and target(edge) in reads(weights) and
                        reads(blend) == [target(weights), dest] and target(blend) == source,
                        "AA to post colour handoff")
                if pending:
                    require(pending[1] == dest and pending[0] < draws[-3][0], "post target or order")
                handoffs.append(dict(end=seq, first=pending[0] if pending else None,
                                     draws=[d[0] for d in draws[-3:]]))
            pending = None
            draws.clear()
        elif r["shader"] == "252f2091":
            source = r["images"][0][0]
            start = next((i for i in reversed(range(len(scene))) if target(scene[i][2]) == source and
                          len(scene[i][2]["targets"]) == 4 and scene[i][2].get("vertexCount") == 3), None)
            if start is None:
                missing.append(seq)
                scene.clear()
                continue
            late = scene[start+1:]
            writes = [a for _, _, a in late if target(a) == source]
            require(writes and writes[-1].get("vertexCount") == 3 and
                    len(reads(writes[-1])) == 3, "missing final composite")
            # Only a candidate producer. Check the pipeline names below
            # before calling these particles. A matching image name alone
            # cannot establish which pixels, if any, survived.
            stop = next(i for i, (_, _, d) in enumerate(late) if d is writes[-1])
            sample = reads(writes[-1])[-1]
            require(sample != source, "composite self read")
            aux = [a for _, _, a in late[:stop] if target(a) == sample]
            require(aux, "no earlier draw into the sampled image")
            auxiliary.append((sample, aux, writes[-1]["pipeline"]))
            intervals.append((scene[start][0], seq, writes))
            scene.clear()
    require(not index and intervals and handoffs, "missing post evidence")
    counts = Counter((a["pipeline"], a.get("vertexCount"), bool(a["sets"]))
                     for _, _, writes in intervals for a in writes)
    other = Counter((a["pipeline"], a.get("vertexCount"), bool(a["sets"]))
                    for _, aux, _ in auxiliary for a in aux)
    shaders = stages(root, modules, {k[0] for k in counts.keys() | other.keys()})
    require(all(shaders[k][-1] == "94f7606f" for _, _, k in auxiliary), "unexpected final shader")
    return dict(aa=handoffs, unpaired=missing,
                colour_windows=[[s, e, len(w)] for s, e, w in intervals],
                pipelines=[[k, vertices, table, n, shaders[k]] for (k,vertices,table), n in counts.items()],
                sampled_targets=[[image, len(aux)] for image, aux, _ in auxiliary],
                sampled_pipelines=[[k, vertices, table, n, shaders[k]] for (k,vertices,table), n in other.items()])


if __name__ == "__main__":
    print(json.dumps(inspect(*map(Path,sys.argv[1:])), indent=2))
