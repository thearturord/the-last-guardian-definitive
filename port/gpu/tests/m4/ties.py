# SPDX-License-Identifier: GPL-2.0-or-later
"""Which G-buffer texels depend on the order of an instance list, and which instances meet there.

The game's own draws are replayed (tests/scene_replay/gbuffer.sh --oracle-only) over a private copy of the frame
lines in which one instance list, and for single instances its count, is changed. Depth is tested less-or-equal
and written, so with the same members only instances at exactly one depth can change a texel: the last drawn wins.
Called by ties.sh.
"""
import json, re, shutil, struct, subprocess, sys, tempfile
from pathlib import Path


def need(ok, message):
    if not ok:
        raise SystemExit("FAIL " + message)


class Private:
    def __init__(self, tool, recording, work):
        self.tool, self.recording, self.work = tool, recording, work
        self.folder = work / "private"
        self.folder.mkdir()
        for name in ("dispatches.jsonl", "dataset.json"):
            (self.folder / name).symlink_to(recording / name)
        subprocess.run(["cp", "--reflink=auto", recording / "pieces", self.folder / "pieces"], check=True)
        self.source = (recording / "frames.jsonl").read_text().splitlines()
        self.made, self.runs = {}, 0
        self.frames = sorted(json.loads(l)["n"] for l in self.source if '"pass":"gbuffer"' in l)

    def frame(self, n):
        """A fresh copy of the lines; the G-buffer row of frame n is the one to change"""
        self.lines = [json.loads(l) for l in self.source]
        rows = [r for r in self.lines if r.get("pass") == "gbuffer" and r["n"] == n]
        need(len(rows) == 1, "one G-buffer pass of frame %d" % n)
        self.row, self.n = rows[0], n
        return {k: json.loads(self.get(v)) for k, v in self.row["texts"].items()}

    def get(self, name):
        out = self.work / "got"
        subprocess.run([self.tool, "get", self.recording / "pieces", name, out], check=True)
        return out.read_bytes()

    def put(self, data):
        if data not in self.made:
            raw, new = self.work / "raw", self.work / "new"
            raw.write_bytes(data)
            new.unlink(missing_ok=True)
            text = subprocess.run([self.tool, "put", new, raw], check=True, capture_output=True, text=True).stdout
            with new.open("rb") as src, (self.folder / "pieces").open("ab") as dst:  # (the private copy only)
                need(src.read(8) == b"TLGPCS1\n", "piece type")
                shutil.copyfileobj(src, dst)
            self.made[data] = text.split()[-1]
        return self.made[data]

    def buffer(self, address, size):
        match = [b for b in self.row["device"]["buffers"] if b[0] == address and b[1] == size]
        need(len(match) == 1, f"one device buffer {address}+{size} in the frame")
        return match[0]

    def replay(self, texel=None):
        with (self.folder / "frames.jsonl").open("w") as f:
            for row in self.lines:
                print(json.dumps(row, separators=(",", ":")), file=f)
        cmd = ["bash", "tests/scene_replay/gbuffer.sh", self.folder, "--frames", f"{self.n}-{self.n}", "--oracle-only"]
        if texel:
            cmd += ["--probe", "%d,%d" % texel]
        out = subprocess.run(cmd, capture_output=True, text=True).stdout
        self.runs += 1
        need("oracle: drawn from the capture alone" in out and "FAIL oracle: drawn" not in out and "G-buffer replay:" in out,
             "the replay did not draw:\n" + out[-1500:])
        probe = {}
        for line in out.splitlines():
            m = re.match(r"PROBE frame \d+ (\w+) pass at \d+,\d+:(.*) \(the draws", line)
            if m:
                planes, name = {}, []
                for w in m.group(2).split():
                    if "/" in w:
                        planes[" ".join(name)], name = w.split("/")[0], []
                    else:
                        name.append(w)
                probe[m.group(1)] = planes
        return probe, [l for l in out.splitlines() if l.startswith("FAIL oracle")]


class List:
    """One instance list of the frame in hand and the draws that read it"""

    def __init__(self, p, texts, address):
        self.p, self.address = p, address
        users = [d for t in texts.values() for d in t["draws"] if d["kind"] == 2 and List.Of(d) and List.Of(d)[0] == address]
        need(users, "a draw that reads the list")
        self.size = List.Of(users[0])[1]
        self.args = sorted({tuple(d["args"][1:]) for d in users})
        self.draws = len(users)
        self.lbuf = p.buffer(address, self.size)
        self.list0 = p.get(self.lbuf[2])
        self.abufs = {(a, b): p.buffer(a, b) for a, b, _ in self.args}
        self.args0 = {k: p.get(v[2]) for k, v in self.abufs.items()}
        counts = {struct.unpack_from("<I", self.args0[(a, b)], off + 4)[0] for a, b, off in self.args}
        self.count = counts.pop() if len(counts) == 1 else None  # (several sections with other counts: left alone)
        if self.count is not None and self.count * 4 <= self.size:
            self.ids = list(struct.unpack_from(f"<{self.count}I", self.list0))
        else:
            self.ids = None
        self.user = users[0]

    @staticmethod
    def Of(draw):
        views = [b for b in draw["vs"]["buffers"] if b[0] == "view"]
        return (views[0][2], views[0][3]) if views and views[0][3] % 4 == 0 else None

    def set(self, order, n=None):
        n = len(order) if n is None else n
        body = struct.pack(f"<{len(order)}I", *order)
        self.lbuf[2] = self.p.put(body + self.list0[len(body):])
        for a, b, off in self.args:
            new = bytearray(self.args0[(a, b)])
            struct.pack_into("<I", new, off + 4, n)
            self.abufs[(a, b)][2] = self.p.put(bytes(new))


def census(p, first, last):
    total = {"lists": 0, "sensitive": 0, "texels": 0, "skipped": 0, "depth": 0}
    for n in p.frames:
        if not first <= n <= last:
            continue
        texts = p.frame(n)
        probe, fails = p.replay()
        need(not fails, f"frame {n}: the unchanged private copy gives the game's targets")
        addresses = sorted({List.Of(d)[0] for t in texts.values() for d in t["draws"] if d["kind"] == 2 and List.Of(d)})
        for address in addresses:
            texts = p.frame(n)
            l = List(p, texts, address)
            if l.ids is None or len(set(l.ids)) != l.count:
                total["skipped"] += 1
                print(f"frame {n} list {address}+{l.size}: left alone ({len(l.args)} argument records, count {l.count})", flush=True)
                continue
            l.set(l.ids[::-1])
            probe, fails = p.replay()
            total["lists"] += 1
            where = ""
            if fails:
                planes = re.findall(r"(surface|normal|material a|material b|velocity|depth|stencil) (\d+) texels in (\d+,\d+)\.\.(\d+,\d+)", " ".join(fails))
                texels = max(int(c) for _, c, _, _ in planes)
                total["sensitive"] += 1; total["texels"] += texels
                total["depth"] += any(name in ("depth", "stencil") for name, *_ in planes)
                where = f": {texels} texels, " + "; ".join(f"{a} {c} in {b}..{e}" for a, c, b, e in planes)
            print(f"frame {n} list {address}+{l.size}: {l.count} instances in {l.draws} draws, backwards{where or ': every texel as the game drew it'}", flush=True)
    print(f"CENSUS {total['lists']} lists drawn backwards, {total['sensitive']} change the picture, {total['texels']} texels together, "
          f"{total['depth']} with a depth or stencil change, {total['skipped']} left alone; {p.runs} replays")
    need(total["depth"] == 0, "an order changed depth or stencil: not a tie at one depth")


def texel(p, n, at, address):
    texts = p.frame(n)
    l = List(p, texts, address)
    need(l.ids is not None and len(set(l.ids)) == l.count, "one count and every instance once")
    ids, count = l.ids, l.count
    print(f"list {address}+{l.size}: {count} of {l.size // 4} instances in {l.draws} draws")

    def show(order, k=None):
        l.set(order, k)
        return p.replay(at)

    def colour(probe):
        return tuple(sorted(probe["colour"].items()))

    base, fails = show(ids)
    need(not fails, "the unchanged private copy gives the game's targets")
    want, depth = colour(base), base["colour"]["depth"]
    print("the game's order:", base["colour"], flush=True)
    none = show(ids, 0)[0]
    print("none of its instances: depth pass", none["depth"]["depth"], "(the colour pass starts from the game's own depth)", flush=True)
    lo, hi = 0, count  # the last writer: the shortest start of the game's order that already gives the game's texel
    while hi - lo > 1:
        mid = (lo + hi) // 2
        lo, hi = (lo, mid) if colour(show(ids, mid)[0]) == want else (mid, hi)
    tied, rest = [ids[hi - 1]], [i for i in ids if i != ids[hi - 1]]
    print(f"last writer: instance {tied[0]} at place {hi - 1}", flush=True)
    while True:  # everyone else who reaches that depth: leave the known ones out and look again
        got = show(rest)[0]["colour"]
        if got["depth"] != depth or got == none["colour"]:
            print(f"without {tied}: {got}", flush=True)
            break
        lo, hi = 0, len(rest)
        while hi - lo > 1:
            mid = (lo + hi) // 2
            lo, hi = (lo, mid) if colour(show(rest, mid)[0]) == tuple(sorted(got.items())) else (mid, hi)
        tied.append(rest[hi - 1]); rest.remove(tied[-1])
        print(f"then: instance {tied[-1]} at place {ids.index(tied[-1])}", flush=True)
        need(len(tied) < 8, "more than eight at one depth: stop")
    for i in tied:
        alone = show([i])[0]
        print(f"  instance {i} alone: depth pass {alone['depth']['depth']}; colour pass {alone['colour']}")
    need(len(tied) >= 2, "one instance alone at that depth: the order of this list does not decide the texel")
    a, b = tied[0], tied[1]
    first, second = show([b, a])[0]["colour"], show([a, b])[0]["colour"]
    print(f"  [{b},{a}] -> {first}\n  [{a},{b}] -> {second}")
    swapped = list(ids); ia, ib = swapped.index(a), swapped.index(b); swapped[ia], swapped[ib] = swapped[ib], swapped[ia]
    probe, fails = show(swapped)
    print(f"  the whole list with {a} and {b} changing places: {probe['colour']}\n   {fails or 'every texel as the game drew it'}")
    need(first != second and first["depth"] == second["depth"] == depth and first["stencil"] == second["stencil"], "two orders, one depth, two colours")
    views = [v for v in l.user["vs"]["buffers"] if v[0] == "view"]
    if len(views) > 2 and views[2][3] % (l.size // 4) == 0:
        data, step = p.get(p.buffer(views[2][2], views[2][3])[2]), views[2][3] // (l.size // 4)
        for i in (a, b):
            print(f"  record {i}: place {[round(f, 4) for f in struct.unpack_from('<12f', data, i * step)][3::4]}")
    print(f"TIE frame {n} texel {at[0]},{at[1]}: instances {tied} of list {address} at depth {depth}; {p.runs} replays")


def main():
    tool, mode, recording = Path(sys.argv[1]).resolve(), sys.argv[2], Path(sys.argv[3]).resolve()
    root = Path("../out/scene-replay"); root.mkdir(exist_ok=True, parents=True)
    with tempfile.TemporaryDirectory(dir=root) as folder:
        p = Private(tool, recording, Path(folder).resolve())
        if mode == "census":
            first, last = (map(int, sys.argv[4].split("-")) if len(sys.argv) > 4 else (0, 1 << 30))
            census(p, first, last)
        elif mode == "texel":
            texel(p, int(sys.argv[4]), tuple(map(int, sys.argv[5].split(","))), int(sys.argv[6]))
        else:
            need(False, "census or texel")


main()
