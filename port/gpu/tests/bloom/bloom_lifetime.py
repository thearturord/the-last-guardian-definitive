# SPDX-License-Identifier: GPL-2.0-or-later
"""The bloom chain's storage through a whole capture: aliasing, foreign writers, and how long the bloom lives.

Same method as tests/vulkan_trace/fog_lifetime.py (every bound memory range followed through the submitted commands, write
rights from the SPIR-V; nothing is run, nothing timed). For every bright pass (two 16-byte blocks, seven images) and the eleven
blurs and adds after it:
  - the four pyramids B (bright), X (blur x), A (add) and Y (blur y, the bloom) are four separate ranges of memory;
  - inside the chain nothing but the chain writes them;
  - after the chain: who reads each pyramid before the next chain writes it again (the bloom: the next interval's Post 2), and
    on which queue;
  - the bright pass's three inputs: who wrote them last.
The capture's memory is followed per image, not per level: a write of one level counts as a write of the image.

    bloom_lifetime.py INDEXED_CAPTURE_DIR MODULES OUT_DIR
"""
from collections import Counter, defaultdict
import json
from pathlib import Path
import sys
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "vulkan_trace"))
from camera_compute import physical
from fog_followers import submissions
from occlusion_lifetime import check_output_sets, contiguous_bounds, follow, rights, touch, who
from rows import require
from skin_lifetime import names as shader_ids

PATTERN = 'xyaxyaxyaxy'  # after the bright pass: blur x, blur y, then (add, blur x, blur y) for mips 2, 1, 0


def kinds(r):
    d = r[4]['descriptors']
    sizes = tuple(x[3] for x in d if len(x) > 3)
    images = [x for x in d if len(x) == 2]
    return sizes, images


def main(root, modules, out):
    out.mkdir(exist_ok=True)
    with (root / 'resolved.jsonl').open() as f:
        rows = list(map(json.loads, f))
    meta = rows.pop()
    require(len(meta['queues']) == 1, 'needs separate cross-queue analysis')
    memory = meta['memory']
    bounds = contiguous_bounds(rows)
    may_write = rights(root, modules, rows, out / 'rights2.json')
    touched, _ = touch(rows, memory, may_write)
    subs = submissions(root)
    shaders = shader_ids(root, modules)
    def program(i):
        return shaders.get(rows[i][4].get('pipeline')) if rows[i][3] == 'Dispatch' else None
    ids = {'x': '01a5ccff', 'y': '4a263042', 'a': '9ec12df2'}
    links = 0
    queue = lambda i: subs[rows[i][1]][0] if rows[i][1] in subs else None
    disp = [i for i, r in enumerate(rows) if r[3] == 'Dispatch' and isinstance(r[4], dict)]
    brights = [i for i in disp if kinds(rows[i])[0] == (16, 16) and len(kinds(rows[i])[1]) == 7]
    require(brights == [i for i in disp if program(i) == '1bc04615'], 'bright-pass shape and program disagree')
    require(brights, 'no bright pass in the capture')
    stats = defaultdict(Counter)
    chains = []
    outputs = set()
    for b in brights:
        after = [i for i in disp if b < i < bounds[b][1] and kinds(rows[i])[0] == (16,)][:11]
        shape = ''.join('a' if len(kinds(rows[i])[1]) == 3 else 'x' for i in after)
        if len(after) < 11:
            stats['chains']['a bright pass without its eleven blurs and adds (the capture\'s end)'] += 1
            continue
        require(shape == PATTERN.replace('y', 'x'), 'unexpected bloom shape')
        require([program(i) for i in after] == [ids[c] for c in PATTERN], 'unexpected bloom order')
        steps = [(b, 'bright')] + [(i, {'x': 'blur x', 'y': 'blur y', 'a': 'add'}[p]) for i, p in zip(after, PATTERN)]
        out_span = lambda i: physical(memory, next(d for k, d in enumerate(rows[i][4]['descriptors']) if may_write[i][k]))
        spans = {'B': out_span(b), 'X': out_span(after[0]), 'Y': out_span(after[1]), 'A': out_span(after[2])}
        # every step writes the pyramid its role says
        for i, role in steps:
            want = {'bright': 'B', 'blur x': 'X', 'blur y': 'Y', 'add': 'A'}[role]
            writes = [physical(memory, d) for d, w in zip(rows[i][4]['descriptors'], may_write[i], strict=True) if w]
            require(writes == [spans[want]] * (4 if role == 'bright' else 1), f'{role} output coverage')
        outputs.update(spans.items())
        # four separate ranges of memory
        names = list(spans)
        for p in range(4):
            for q in range(p):
                (m1, s1, e1), (m2, s2, e2) = spans[names[p]], spans[names[q]]
                require(not (m1 == m2 and s1 < e2 and s2 < e1), f'pyramids {names[p]} and {names[q]} share memory')
        first, last = b, after[-1]
        chain = {i for i, _ in steps}
        for name, span in spans.items():
            x = follow(touched, first, last, span, bounds=bounds)
            foreign = [j for j in x['between'] if j not in chain]
            stats['foreign writers inside the chain'][name] += len(foreign)
            stats[f'{name} written before the chain by'][who(rows, x['producer']) if x['producer'] is not None else 'nothing in the capture'] += 1
            # after the chain: readers until the next writer
            y = follow(touched, last, last, span, bounds=bounds)
            nxt = next((c for c in brights if last < c < bounds[last][1]), None)
            for j in y['readers']:
                stats[f'{name} read after the chain by'][f"{who(rows, j)} on queue {queue(j)}, {rows[j][1] - rows[last][1]} submissions later"] += 1
            nw = y['next_writer']
            stats[f'{name} next written by'][(who(rows, nw) + (' (the next chain)' if nw in range(nxt or 0, len(rows)) and nxt is not None and nw >= nxt else ' (not the next chain)'))
                                              if nw is not None else 'nothing to the end'] += 1
            if name == 'Y' and nw is not None and nxt is not None:
                require(nw >= nxt, 'the bloom is written again before the next bright pass')
                require([program(j) for j in y['readers']] == ['cc9d059f'], 'unexpected or missing bloom reader')
                require(program(nw) == '4a263042', 'unexpected bloom overwrite')
                links += 1
        inputs = [d for k, d in enumerate(rows[b][4]['descriptors']) if len(d) == 2 and not may_write[b][k]]
        require(len(inputs) == 3, 'the bright pass reads three images')
        for role, d in zip(('input image 1', 'input image 2', 'input image 3'), inputs):
            x = follow(touched, b, b, physical(memory, d), bounds=bounds)
            stats[f'bright pass reads {role}'][who(rows, x['producer']) + f' on queue {queue(x["producer"])}' if x['producer'] is not None else 'nothing in the capture'] += 1
        stats['queues'][', '.join(sorted({str(queue(i)) for i, _ in steps}))] += 1
        chains.append(steps)
    (out / 'bloom-lifetime.json').write_text(json.dumps({k: dict(v) for k, v in stats.items()}, indent=1))
    print('bright passes', len(brights), '; chains with all twelve', len(chains))
    for name, c in stats.items():
        print(name)
        for k, v in sorted(c.items()):
            print('   ', k, f'({v})')
    require(chains and links, 'no uninterrupted bloom to Post 2 link')
    check_output_sets(root, memory, rows, outputs, out)
    print('uninterrupted bloom to Post 2 with next writer', links)
    require(sum(stats['foreign writers inside the chain'].values()) == 0, 'something outside the chain writes a pyramid while it runs')
    print('PASS bloom lifetime', len(chains), 'chains: four separate pyramids, no foreign writer inside a chain, the bloom read before the next chain writes it')


if __name__ == '__main__':
    main(Path(sys.argv[1]), Path(sys.argv[2]), Path(sys.argv[3]))
