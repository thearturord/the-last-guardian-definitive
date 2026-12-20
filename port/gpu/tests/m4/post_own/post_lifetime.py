# SPDX-License-Identifier: GPL-2.0-or-later
"""Who produces, overwrites and reads what depth of field, Post 1 and Post 2 touch, in a GFXReconstruct capture.

The method of tests/vulkan_trace/fog_lifetime.py and occlusion_lifetime.py: every bound range of device memory of every dispatch of the four
programs is followed through the submitted commands (the last writer before, the readers after it up to the next writer). Write rights of
compute come from the shaders. Draws read what they push and write their targets. An image is followed as all of its memory (all its mips).
Nothing is run, nothing is timed. Stream positions are not frame numbers.

    post_lifetime.py INDEXED_CAPTURE_DIR MODULES OUT_DIR

OUT_DIR may hold rights2.json from fog_lifetime.py or occlusion_lifetime.py on the same capture (the same rights; reading the
commands again takes minutes).
"""
from collections import Counter, defaultdict
import json
from pathlib import Path
import re
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "vulkan_trace"))
from camera_compute import physical  # noqa: E402
from occlusion_lifetime import check_output_sets, contiguous_bounds, follow, rights, touch  # noqa: E402
from rows import require  # noqa: E402

NAMES = {'0cb316f0': 'dof y', '0d3c17fd': 'dof x', '1ebf41f2': 'post 1', 'cc9d059f': 'post 2', '4a263042': 'bloom y',
         '01a5ccff': 'bloom x', '9ec12df2': 'bloom add', '1bc04615': 'bright', '252f2091': 'exposure', '8d146043': 'fog aberration',
         '8bcef68b': 'fog rasterize', '572b61b9': 'fog volume'}
# Images in the order each program pushes them (tests/m4/post_trace.py; frame_passes/post.h), the post block first
ROLES = {'dof y': ('post block', 'lit colour', 'depth', 'dof y target'),
         'dof x': ('post block', 'dof y target', 'depth', 'dof x target'),
         'post 1': ('post block', 'T', 'dof x target', 'motion', 'depth', 'fog picture'),
         'post 2': ('post block', 'T', 'AA colour', 'bloom', 'remap 0', 'remap 1')}
OUTPUT = {'dof y': 'dof y target', 'dof x': 'dof x target', 'post 1': 'T', 'post 2': 'T'}


def programs(root, modules):
    """pipeline -> program name"""
    out = {}
    for line in (root / 'compute.jsonl').open():
        a = json.loads(line)['function']['args']
        for key, info in zip(a['pPipelines'], a['pCreateInfos'], strict=True):
            data = (modules / ('sh%d' % info['stage']['module'])).read_bytes()
            names = {f'{int(x, 16):08x}' for x in re.findall(rb'0x([0-9a-fA-F]{1,16})\x00', data)} & NAMES.keys()
            if len(names) == 1:
                out[key] = NAMES[names.pop()]
    return out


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
    pipe = programs(root, modules)
    name = lambda i: (pipe.get(rows[i][4].get('pipeline')) or rows[i][3] + ' ' + str(rows[i][4].get('pipeline'))) if isinstance(rows[i][4], dict) else rows[i][3]
    disp = [i for i, r in enumerate(rows) if r[3] == 'Dispatch' and isinstance(r[4], dict) and pipe.get(r[4]['pipeline']) in ROLES]
    require({name(i) for i in disp} == set(ROLES), 'incomplete post program coverage')
    stats = defaultdict(Counter)
    outputs = set()
    for i in disp:
        prog = name(i)
        d = rows[i][4]['descriptors']
        roles = ROLES[prog]
        images = [x for x in d if x[0] in ('STORAGE_IMAGE', 'SAMPLED_IMAGE')]
        buffers = [x for x in d if x[0] == 'STORAGE_BUFFER']
        require(len(buffers) == 1 and len(images) == len(roles) - 1, f'{prog}: unexpected bindings')
        writes = may_write.get(i)
        require(writes is not None and len(writes) == len(d) and sum(writes) == 1, f'{prog}: expected one output')
        for role, x in zip(roles, buffers + images, strict=True):
            span = physical(memory, x)
            f = follow(touched, i, i, span, bounds=bounds)
            written = writes[next(n for n, y in enumerate(d) if y is x)]
            if written:
                require(role == OUTPUT[prog], f'{prog} writes {role}')
                outputs.add((role, span))
                readers = [name(j) for j in f['readers']]
                stats[f'{prog} {role}: read by'][', '.join(sorted(set(readers))) or 'nobody'] += 1
                stats[f'{prog} {role}: next written by'][name(f['next_writer']) if f['next_writer'] is not None else 'none to the end'] += 1
            else:
                stats[f'{prog} {role}: made by'][name(f['producer']) if f['producer'] is not None else 'nothing recorded'] += 1
                if role in ('bloom', 'AA colour', 'fog picture', 'lit colour', 'depth', 'motion'):
                    nw = f['next_writer']
                    stats[f'{prog} {role}: next written by'][name(nw) if nw is not None else 'none to the end'] += 1
    # The rules a native stage stands on (each counted where the capture has the next command; its end and gaps are no evidence)
    bad = Counter()
    def rule(key, allowed):
        for value, n in stats.get(key, {}).items():
            if value not in allowed and value not in ('nothing recorded', 'none to the end'):
                bad[f'{key}: {value}'] += n
    rule('dof y dof y target: read by', {'dof x'})
    rule('dof y dof y target: next written by', {'dof y'})
    rule('dof x dof x target: read by', {'post 1'})
    rule('dof x dof x target: next written by', {'dof x'})
    rule('post 1 dof x target: made by', {'dof x'})
    rule('dof x dof y target: made by', {'dof y'})
    rule('post 1 T: next written by', {'post 2'})
    rule('post 2 T: next written by', {'post 1', 'post 2'})
    rule('post 2 bloom: made by', {'bloom y'})
    rule('post 2 bloom: next written by', {'bloom y'})
    rule('post 1 fog picture: made by', {'fog aberration'})
    for key in ('post 1 T: read by', 'post 2 T: read by'):  # (only draws: AA, the display conversion)
        for value, n in stats.get(key, {}).items():
            if any(not x.startswith('Draw') for x in value.split(', ')):
                bad[f'{key}: {value}'] += n
    for value, n in stats.get('post 2 AA colour: made by', {}).items():
        if value != 'nothing recorded' and not value.startswith('Draw'):
            bad[f'post 2 AA colour made by {value}'] += n
    for key, producer in [('post 2 bloom: made by', 'bloom y'), ('post 1 fog picture: made by', 'fog aberration'),
                          ('post 1 dof x target: made by', 'dof x'), ('dof x dof y target: made by', 'dof y')]:
        require(stats[key][producer] > 0, 'no uninterrupted evidence for ' + key)
    check_output_sets(root, memory, rows, outputs, out)
    (out / 'post-lifetime.json').write_text(json.dumps({k: dict(v) for k, v in stats.items()}, indent=1))
    print('post dispatches', Counter(name(i) for i in disp))
    for k, c in sorted(stats.items()):
        print(k)
        for v, n in sorted(c.items(), key=lambda x: -x[1]):
            print('   ', v, f'({n})')
    for k, n in bad.items():
        print('FAIL', k, f'({n})')
    require(not bad, 'a post resource with another producer, reader or writer than the stage declares')
    print('PASS post lifetimes:', ', '.join(f'{n} {p}' for p, n in sorted(Counter(name(i) for i in disp).items())),
          '- the two scratch targets live inside the stage, T is read by draws only (AA after Post 1, the display conversion after Post 2) and',
          'written in turn by Post 1 and Post 2, the bloom Post 2 reads is the bloom chain\'s and is written again only by it, the fog picture is',
          'the fog aberration\'s')


if __name__ == '__main__':
    main(Path(sys.argv[1]), Path(sys.argv[2]), Path(sys.argv[3]))
