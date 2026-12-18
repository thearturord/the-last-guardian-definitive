# SPDX-License-Identifier: GPL-2.0-or-later
"""Check next-frame G-buffer with replayed cull lists. Originals stay read-only."""
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile


def need(ok, message):
    if not ok:
        raise RuntimeError(message)


def main(binary, recording, work):
    data = json.loads((recording / "dataset.json").read_text())
    numbers = [interval["n"] for interval in data["whole_frames"]]
    need(numbers == list(range(len(numbers))) and data["bursts"] == 1, "need consecutive frames")
    subprocess.run([binary, recording, work], check=True)

    def geometry(folder, name, control=False):
        result = work / (name + ".verdicts")
        log = work / (name + ".log")
        with log.open("w") as stream:
            run = subprocess.run(["bash", "tests/scene_replay/gbuffer.sh", folder,
                                  "--verdicts", result], stdout=stream, stderr=subprocess.STDOUT)
        output = log.read_text()
        if run.returncode != 0 and not control:
            sys.stderr.write(output[-1400:])
            raise RuntimeError("geometry replay failed")
        lines = [line.split() for line in result.read_text().splitlines()]
        need([int(line[0]) for line in lines] == numbers, "missing G-buffer verdict")
        if not control:
            need("PASS G-buffer replay:" in output and all(line[1] in ("equal", "mix") for line in lines),
                 "unexplained geometry difference")
        return lines, run.returncode

    original, _ = geometry(recording, "original")
    lines = [json.loads(line) for line in (recording / "frames.jsonl").read_text().splitlines()]
    frames = {row["n"]: row for row in lines if row.get("pass") == "gbuffer"}
    joined = {}
    for line in (work / "lists.jsonl").read_text().splitlines():
        idx, addr, size, before, after, wrong = json.loads(line)
        if idx == len(numbers) - 1:
            continue  # no consumer recorded
        buf = frames[idx + 1]["device"]["buffers"]
        match = [b for b in buf if b[:3] == [addr, size, before] and b[3]]
        key = (idx + 1, addr, size)
        need(len(match) == 1 and key not in joined, "not a unique next-frame buffer")
        joined[key] = (match[0], after, wrong)
    need(len(joined) == 8 * (len(numbers) - 1), "missing instance transfer")
    private = work / "private"
    private.mkdir()
    for file in ("dispatches.jsonl", "dataset.json"):
        (private / file).symlink_to(recording / file)
    # Copy on write when supported. Never append through a link.
    subprocess.run(["cp", "--reflink=auto", recording / "pieces", private / "pieces"], check=True)
    with (work / "extra").open("rb") as extra, (private / "pieces").open("ab") as out:
        with (recording / "pieces").open("rb") as source:
            need(extra.read(8) == source.read(8), "piece type")
        shutil.copyfileobj(extra, out)

    for broken in (False, True):
        for buf, after, wrong in joined.values():
            buf[2] = wrong if broken else after
        with (private / "frames.jsonl").open("w") as f:
            for row in lines:
                print(json.dumps(row, separators=(",", ":")), file=f)
        replay, code = geometry(private, "control" if broken else "connected", broken)
        if not broken:
            need(replay == original, "a different instance order changed geometry")
        else:
            changed = sum(row[2] != prev[2] for row, prev in zip(replay, original))
            need(code == 1 and changed > 0 and replay[0] == original[0] and
                 all(row[3] == prev[3] for row, prev in zip(replay, original)),
                 f"zeroed lists did not fail at the geometry image, changed={changed}, status={code}")
            print(f"Connected {len(joined)} lists over {len(numbers)-1} consumer frames, "
                  f"zeroed lists changed {changed} pictures", flush=True)


if __name__ == "__main__":
    root = Path("../out/scene-replay")
    root.mkdir(exist_ok=True, parents=True)
    with tempfile.TemporaryDirectory(dir=root) as folder:
        main(Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve(), Path(folder).resolve())
