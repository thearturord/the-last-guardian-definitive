# SPDX-License-Identifier: GPL-2.0-or-later
"""Check next-frame G-buffer with replayed cull lists. Originals stay read-only."""
import json
import os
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
        lines = [line.split() for line in result.read_text().splitlines()] if result.exists() else []
        if run.returncode != 0 and not control:
            sys.stderr.write(name + ": " + repr(lines) + "\n")
            sys.stderr.write("\n".join(line for line in output.splitlines()
                                       if "FAIL" in line or "differ" in line or "failed," in line)[-2400:]+"\n")
            raise RuntimeError("geometry replay failed")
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
        idx, addr, size, before, after, wrong, kind = json.loads(line)
        if idx == len(numbers) - 1:
            continue  # no consumer recorded
        buf = frames[idx + 1]["device"]["buffers"]
        match = [b for b in buf if b[:3] == [addr, size, before] and b[3]]
        key = (idx + 1, addr, size)
        need(len(match) == 1 and key not in joined, "not a unique next-frame buffer")
        if kind == "sphere":
            need(before == after, "a native sphere list changed")
        joined[key] = (match[0], before, after, wrong, kind)
    for i in numbers[1:]:
        kinds = [entry[4] for key, entry in joined.items() if key[0] == i]
        need(len(kinds) == 14 and kinds.count("sphere") == 6 and kinds.count("facing") == 8,
             f"missing instance transfer in frame {i}")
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

    def write_frames():
        with (private / "frames.jsonl").open("w") as f:
            for row in lines:
                print(json.dumps(row, separators=(",", ":")), file=f)

    def probe_order():
        # Keep every draw and resource intact except one list per frame.
        # Order by allocation size and address, never assume stable object IDs.
        groups = {i: sorted((key for key, entry in joined.items()
                             if key[0] == i and entry[4] == "facing"), key=lambda k: (k[2], k[1]))
                  for i in numbers[1:]}
        for n in range(8):
            selected = {keys[n] for keys in groups.values()}
            for key, (buf, before, after, wrong, kind) in joined.items():
                buf[2] = after if key in selected else before
            write_frames()
            rows, code = geometry(private, "probe" + str(n), True)
            need(code in (0, 1), "probe did not complete")
            print("Single facing list", n, "exit", code, "changed", [
                (i, addr, size, rows[i][1], rows[i][-1])
                for i, addr, size in sorted(selected) if rows[i] != original[i]], flush=True)

    # Native scope requires a marked capture. It only certifies what the live
    # renderer changes. The default experiment still requires both families.
    selections = [("native", None), ("native", "sphere")]
    if os.getenv("M4_LIVE_ONLY") == "1":
        need(os.getenv("M4_REQUIRE_LIVE") == "1" and os.getenv("M4_LIBRARY"),
             "live scope requires the library and capture markers")
        need(not os.getenv("M4_DIAG_ORDER"), "order diagnostics require both families")
        print("Scope: live sphere replacement. Facing inputs retained from the game.", flush=True)
    else:
        selections.extend([("connected", "facing"), ("connected", None)])
    for arm, broken in selections:
        for buf, before, after, wrong, kind in joined.values():
            # The live path retains the game's facing lists. Replacing them
            # with a newly permuted replay is a separate, stricter experiment.
            value = before if arm == "native" and kind == "facing" else after
            buf[2] = wrong if broken == kind else value
        write_frames()
        try:
            replay, code = geometry(private, broken or arm, bool(broken))
        except RuntimeError:
            if arm == "connected" and not broken and os.getenv("M4_DIAG_ORDER"):
                probe_order()
            raise
        if not broken:
            need(replay == original, "a different instance order changed geometry")
            print(arm, "unchanged G-buffer verdicts", [(row[1], row[-1]) for row in replay], flush=True)
        else:
            changed = sum(row[2] != prev[2] for row, prev in zip(replay, original))
            need(code == 1 and changed > 0 and replay[0] == original[0] and
                 all(row[3] == prev[3] for row, prev in zip(replay, original)),
                 f"zeroed {broken} lists did not fail at the geometry image, changed={changed}, status={code}")
            used = sum(kind == broken for *_, kind in joined.values())
            print(f"Connected {used} {broken} lists over {len(numbers)-1} consumer frames, "
                  f"zeroed {broken} lists changed {changed} pictures", flush=True)


if __name__ == "__main__":
    root = Path("../out/scene-replay")
    root.mkdir(exist_ok=True, parents=True)
    with tempfile.TemporaryDirectory(dir=root) as folder:
        main(Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve(), Path(folder).resolve())
