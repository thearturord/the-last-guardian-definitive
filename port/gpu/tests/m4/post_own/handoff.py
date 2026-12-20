"""Verify stored picture identities at both ends of each connected post interval."""
import json
import sys
from pathlib import Path


def verify(folder):
    meta = json.loads((folder / "dataset.json").read_text())
    frames = meta["whole_frames"]
    programs = ("1bc04615", "0cb316f0", "0d3c17fd", "1ebf41f2", "cc9d059f")
    draws = {}
    with (folder / "dispatches.jsonl").open() as stream:
        for line in stream:
            row = json.loads(line)
            code = row["program"][-8:]
            if code in programs:
                whole = row["whole"]
                key = (whole["frame"], code)
                if key in draws:
                    raise ValueError(f"{folder.name} duplicate {key}")
                draws[key] = whole["images"]
    previous = None
    links = 0
    missing = []
    for i, frame in enumerate(frames):
        def same(site, *values):
            if not values[0] or len(set(values)) != 1:
                raise ValueError(f"{folder.name} interval {i} {site} differs or missing")
        if i != frame["n"] or not frame["seen_to_the_end"]:
            raise ValueError(f"incomplete interval {i}")
        absent = [code for code in programs if (i, code) not in draws]
        if absent:
            missing.append((i, absent))
            previous = None
            continue
        bright, y, x, first, last = (draws[i, code] for code in programs)
        shots = frame["late"]["snapshots"]
        def piece(site):
            return shots[site][0]["piece"]
        same("lit", bright[1]["before"], y[0]["before"], piece("after21"), piece("before23"))
        same("depth", y[1]["before"], x[1]["before"], first[3]["before"])
        same("DoF y", y[2]["after"], x[0]["before"])
        same("DoF x", x[2]["after"], first[1]["before"])
        same("AA", piece("after24"), last[1]["before"])
        same("presentation input", last[0]["after"], piece("before26"), piece("ui28"))
        if i % meta["frames_a_burst"] and previous:
            same("history", previous, piece("before24"), last[0]["before"])
            links += 1
        previous = first[0]["after"]
    if not links:
        raise ValueError("no consecutive pictures")
    print(folder.name, len(frames)-len(missing), "intervals,", links, "history links", "UNAVAILABLE" if missing else "", missing)
    return not missing


if __name__ == "__main__":
    if len(sys.argv) < 2:
        sys.exit("pass one or more cave recording directories")
    sys.exit(0 if all([verify(Path(path)) for path in sys.argv[1:]]) else 2)
