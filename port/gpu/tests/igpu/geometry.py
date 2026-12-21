# SPDX-License-Identifier: GPL-2.0-or-later
"""Offline iGPU geometry census. Run with the path to a two-light cave recording."""
import argparse
import json
from pathlib import Path
import struct
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "m5"))
from history import pieces, require


def measure(path):
    frames = [json.loads(line) for line in (path / "frames.jsonl").read_text().splitlines()]
    views = [v for v in frames if v.get("view_type") in (1, 2)]
    keys = [(v["n"], v["view_type"]) for v in views]
    require(bool(keys) and len(set(keys)) == len(keys), "missing or duplicated views")
    require(all((n, 3 - light) in keys for n, light in keys), "incomplete pair")
    names = {v["texts"][k] for v in views for k in ("facts", "game_selection")}
    data = pieces(path / "pieces", names)
    pending = []
    for view in views:
        # FactsText stores numbers in hex. Object flags word bit 7 is the
        # alternate-list prerequisite, independent of the current view mask.
        lines = data[view["texts"]["facts"]].decode().splitlines()
        objects, groups = {}, {}
        for line in lines:
            fields = line.split()
            if fields[0] == "object":
                objects[int(fields[1], 16)] = fields
            elif fields[0] == "group":
                groups[int(fields[1], 16)] = [int(x, 16) for x in fields[2:]]
        slot, light = (int(x, 16) for x in lines[0].split()[1:3])
        require(light == view["view_type"] == slot + 1, "wrong pass")
        selected = json.loads(data[view["texts"]["game_selection"]])
        require(len(selected) == view["game"]["casters"], "incomplete selection")
        row = dict(frame=view["n"], slot=slot, objects=len(objects), casters=len(selected),
                   alternate_lists=sum(bool(int(o[6], 16) & 128) for o in objects.values()),
                   groups=0, instances=0, kept=0, indices=0, kept_indices=0)
        buffers = {b[0]: b for b in view["device"]["buffers"]}
        draws = []
        for obj in selected:
            record = objects[obj]
            group = int(record[33], 16)
            if not group or groups[group][1] != 0:
                continue
            require(int(record[35], 16) == 1, "multiple sections need separate argument offsets")
            facts = groups[group]
            buf = buffers[facts[-3]]
            require(buf[3] and buf[1] >= 24 * light + 20, "missing indirect arguments")
            draws.append((buf[2], light, facts[0]))
        pending.append((row, draws))
    args = pieces(path / "pieces", {key for _, draws in pending for key, _, _ in draws})
    for row, draws in pending:
        for key, light, total in draws:
            count, visible, _, base, start = struct.unpack_from("<5I", args[key], 24 * light)
            require(count and visible <= total and not base and not start, "unrecognized arguments")
            row["groups"] += 1
            row["instances"] += total
            row["kept"] += visible
            row["indices"] += total * count
            row["kept_indices"] += visible * count
        yield row


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("recording", type=Path)
    print(json.dumps(list(measure(parser.parse_args().recording)), indent=2))
