# SPDX-License-Identifier: GPL-2.0-or-later
"""Dependencies and lifetimes of the 42 compute programs without a work.h rule, from a GFXReconstruct capture (light11).

Reuses tests/vulkan_trace: pipeline names from the SPIR-V (skin_lifetime.names), write rights from the SPIR-V
(occlusion_lifetime.rights), every access of the capture (touch) and the range follower (follow), memory ranges (camera_compute.physical),
submissions (fog_followers.submissions). Nothing is run or timed. A capture holds no present calls in its index: a frame is counted by
the tile cull's depth range d3bcee20, which runs once a frame.

For up to SAMPLE dispatches of each program, spread over the capture, and each of its bindings:
  read:    who wrote that range last (program, draw or copy), and how many frames ago;
  written: who reads it before it is written again, how many frames later, and who writes it next.
Per program it reports these as counts, and per family the program-to-program edges. JSON in OUT/compute-lifetime.json.

    compute_lifetime.py INDEXED_CAPTURE_DIR MODULES OUT_DIR [SAMPLE]
"""
from bisect import bisect_right
from collections import Counter, defaultdict
import json
from pathlib import Path
import sqlite3
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'vulkan_trace'))
from camera_compute import physical  # noqa: E402
from fog_followers import submissions  # noqa: E402
from occlusion_lifetime import contiguous_bounds, follow, rights, touch  # noqa: E402
from rows import require  # noqa: E402
from skin_lifetime import names  # noqa: E402

TARGETS = ('54b67dbe cda6fb39 e15f3156 48ff2aab 9a6cbac7 f9a5a832 96d32d22 ee29a0b1 9369a7f3 63375a84 9c667237 d3bcee20 3720723f 270e7baa '
           'c7bc26c4 f3d1253d 576b40da 9878bcc6 368c02c1 91e828e6 950403da 1d99a308 703f6ea8 b664417a b83c7cee c47e2cf0 775d0654 a213a5b9 '
           'd73a8ecd 8da019a4 13c0900c 144587bf c8ea8671 cd3a202a 759de64b 42ea4492 5d756296 65e17b1c 2222f99c e0a98145 2c06b143 e9523c39').split()
ANCHOR = 'd3bcee20'


def main(root, modules, out, sample=12):
    out.mkdir(parents=True, exist_ok=True)
    with (root / 'resolved.jsonl').open() as f:
        rows = list(map(json.loads, f))
    memory = rows.pop()['memory']
    program = names(root, modules)
    kb = Path(__file__).resolve().parents[7] / 'kb' / 'engine.db'
    family = {}
    if kb.is_file():
        db = sqlite3.connect(f'file:{kb}?mode=ro', uri=True)
        family = {h: (db.execute("select family from gpu_shaders where orb_hash=? and stage='cs' limit 1", (h,)).fetchone() or ['?'])[0] for h in set(program.values())}
    may_write = rights(root, modules, rows, out / 'rights.json')
    touched, unfollowed = touch(rows, memory, may_write)
    bounds = contiguous_bounds(rows)
    subs = submissions(root)
    queue = lambda i: subs.get(rows[i][1], (None,))[0]

    def name(i):
        r = rows[i]
        if r[3].startswith('Dispatch') and isinstance(r[4], dict):
            p = program.get(r[4].get('pipeline'))
            return p or f'dispatch {r[4].get("pipeline")}'
        return r[3] + (f' {r[4]["pipeline"]}' if isinstance(r[4], dict) and 'pipeline' in r[4] else '')

    anchors = [i for i, r in enumerate(rows) if r[3].startswith('Dispatch') and isinstance(r[4], dict) and program.get(r[4].get('pipeline')) == ANCHOR]
    require(anchors, 'no anchor dispatch: frames cannot be counted')
    frame = lambda i: bisect_right(anchors, i)
    by = defaultdict(list)
    for i, r in enumerate(rows):
        if r[3].startswith('Dispatch') and isinstance(r[4], dict) and program.get(r[4].get('pipeline')) in TARGETS:
            by[program[r[4]['pipeline']]].append(i)
    report, edges = {}, defaultdict(Counter)
    for p in TARGETS:
        found = by.get(p, [])
        entry = {'family': family.get(p, '?'), 'dispatches': len(found), 'frames': len({frame(i) for i in found}), 'queues': dict(Counter(str(queue(i)) for i in found))}
        if not found:
            report[p] = entry
            continue
        step = max(1, len(found) // sample)
        picked = found[::step][:sample]
        bindings = defaultdict(lambda: {'read': Counter(), 'readers': Counter(), 'next_writer': Counter(), 'kind': Counter()})
        for i in picked:
            for k, d in enumerate(rows[i][4]['descriptors']):
                try:
                    span = physical(memory, d)
                except Exception:  # noqa: BLE001 (an unbound or unknown descriptor)
                    bindings[k]['kind']['not followed'] += 1
                    continue
                b = bindings[k]
                written = bool(may_write.get(i, [False] * (k + 1))[k]) if k < len(may_write.get(i, [])) else False
                b['kind']['written' if written else 'read'] += 1
                x = follow(touched, i, i, span, bounds=bounds)
                if written:
                    for j in x['readers']:
                        b['readers'][f'{name(j)} (+{frame(j) - frame(i)} frames)'] += 1
                        if rows[j][3].startswith('Dispatch'):
                            edges[p][name(j)] += 1
                    nw = x['next_writer']
                    b['next_writer'][f'{name(nw)} (+{frame(nw) - frame(i)} frames)' if nw is not None else 'nothing in this part of the capture'] += 1
                else:
                    pr = x['producer']
                    b['read'][f'{name(pr)} (-{frame(i) - frame(pr)} frames)' if pr is not None else 'nothing in this part of the capture'] += 1
                    if pr is not None and rows[pr][3].startswith('Dispatch'):
                        edges[name(pr)][p] += 1
        entry['sampled'] = len(picked)
        entry['bindings'] = {k: {key: dict(v) for key, v in b.items() if v} for k, b in sorted(bindings.items())}
        report[p] = entry
    result = {'frames': len(anchors), 'unfollowed_set_binds': dict(unfollowed), 'programs': report, 'edges': {k: dict(v) for k, v in edges.items()}}
    (out / 'compute-lifetime.json').write_text(json.dumps(result, indent=1))
    print('frames (anchor', ANCHOR + ')', len(anchors), '; programs found', sum(1 for p in TARGETS if by.get(p)), 'of', len(TARGETS))
    for p in TARGETS:
        e = report[p]
        print(f"{p} {e['family'][:44]:44} dispatches {e['dispatches']:5} frames {e['frames']:3} queues {e['queues']}")
    print('PASS compute lifetime survey written to', out / 'compute-lifetime.json')


if __name__ == '__main__':
    main(Path(sys.argv[1]), Path(sys.argv[2]), Path(sys.argv[3]), int(sys.argv[4]) if len(sys.argv) > 4 else 12)
