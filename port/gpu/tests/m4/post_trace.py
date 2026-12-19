# SPDX-License-Identifier: GPL-2.0-or-later
"""Extract submitted post dispatches from a camera_compute GFXReconstruct index.

Outputs local JSON lines. No timings, shader bytes or fabricated image data.
"""
import json
import re
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "vulkan_trace"))
from camera_compute import check, interface
from rows import require
from submitted import descriptors

POST = set("01a5ccff 4a263042 9ec12df2 0cb316f0 0d3c17fd 1bc04615 "
           "1ebf41f2 3face583 a78f138e cc9d059f 252f2091".split())


def extract(root, modules):
    pipeline = {}
    for line in (root / "compute.jsonl").open():
        args = json.loads(line)["function"]["args"]
        for key, info in zip(args["pPipelines"], args["pCreateInfos"], strict=True):
            module = modules / ("sh%d" % info["stage"]["module"])
            names = {f"{int(x,16):08x}" for x in re.findall(rb"0x([0-9a-fA-F]{1,16})\x00", module.read_bytes())}
            if names & POST:
                require(len(names) == 1, "ambiguous shader name")
                pipeline[key] = (names.pop(), interface(module))
    needed = {}
    for line in (root / "active.jsonl").open():
        row = json.loads(line)
        if not isinstance(row, list):
            continue
        seq, _, idx, op, d = row
        if op.startswith("Dispatch") and d.get("pipeline") in pipeline:
            require(op == "Dispatch" and not d["sets"] and idx not in needed, "indirect or reused command")
            needed[idx] = (seq, d)
    require(needed, "no submitted post work")
    views, owners, images, bound, result = {}, {}, {}, {}, []
    with (root / "commands.jsonl").open("rb") as f:
        for line in f:
            if not any(k in line for k in (b'"vkCreateImage', b'vkBeginCommandBuffer',
                    b'vkCmdDispatch', b'VK_PIPELINE_BIND_POINT_COMPUTE')):
                continue
            row = json.loads(line)
            name, a = row["function"]["name"], row["function"]["args"]
            cb = a.get("commandBuffer")
            if name == "vkCreateImage":
                images[a["pImage"]] = a["pCreateInfo"]
            elif name == "vkCreateImageView":
                views[a["pView"]] = a["pCreateInfo"]
                owners[a["pView"]] = a["pCreateInfo"]["image"]
            elif name in ("vkBeginCommandBuffer", "vkCmdBindDescriptorSets"):
                bound.pop(cb, None)
            elif name == "vkCmdPushDescriptorSetKHR":
                require(a["set"] == 0, "unexpected descriptor set")
                bound[cb] = a["pDescriptorWrites"]
            elif row["index"] in needed:
                seq, d = needed.pop(row["index"])
                shader, contract = pipeline[d["pipeline"]]
                writes = bound[cb]
                layout = {}
                for i, w in enumerate(writes):
                    require(w["dstBinding"] == i and w["descriptorCount"] == 1 and
                            w["dstArrayElement"] == 0, "non-contiguous push")
                    layout[i] = w["descriptorType"].removeprefix("VK_DESCRIPTOR_TYPE_")
                check(layout, contract)
                require(descriptors(writes, owners) == d["descriptors"], "push differs from submitted work")
                buffers, textures, samplers = [], [], []
                for i, w in enumerate(writes):
                    if layout[i] == "STORAGE_BUFFER":
                        b = w["pBufferInfo"][0]
                        buffers.append([b["buffer"], b["offset"], b["range"], contract[i][1]])
                    elif layout[i] == "SAMPLER":
                        samplers.append(w["pImageInfo"][0]["sampler"])
                    else:
                        require(layout[i] in ("STORAGE_IMAGE","SAMPLED_IMAGE"), "unknown push")
                        v = views[w["pImageInfo"][0]["imageView"]]
                        im, r = images[v["image"]], v["subresourceRange"]
                        mip = r["baseMipLevel"]
                        size = [max(1, im["extent"][k] >> mip) for k in ("width","height","depth")]
                        textures.append([v["image"], mip, r["levelCount"], r["baseArrayLayer"],
                                         r["layerCount"], im["format"], v["format"], *size,
                                         layout[i] == "STORAGE_IMAGE"])
                result.append(dict(seq=seq, shader=shader, buffers=buffers, images=textures,
                                   samplers=samplers, grid=[d["groupCount"+k] for k in "XYZ"]))
    require(not needed, "unresolved post commands")
    return sorted(result, key=lambda x:x["seq"])


if __name__ == "__main__":
    for record in extract(Path(sys.argv[1]),Path(sys.argv[2])):
        print(json.dumps(record,separators=(",",":")))
