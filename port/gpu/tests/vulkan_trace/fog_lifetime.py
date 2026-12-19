# SPDX-License-Identifier: GPL-2.0-or-later
"""Who produces, overwrites and reads what the fog volume dispatch touches.

The same method as occlusion_lifetime.py, for lightvolume_cs_lightvolume: every
bound range of device memory of every fog dispatch of an assisted Vulkan capture
is followed through the submitted commands. Nothing is run, no time is measured.

    fog_lifetime.py INDEXED_CAPTURE_DIR MODULES OUT_DIR
"""
from collections import Counter, defaultdict
import json
from pathlib import Path
import sys
from camera_compute import physical
from host_access import allocations
from occlusion_lifetime import copies_out, follow, rights, set_references, touch, who
from rows import require

# In the order the dispatch pushes them (frame_passes/work.h, 0x572b61b9).
ROLES = ('view block', 'post block', 'volume constants', 'light block', 'spot lights', 'gobo lights',
         'shadow map 1', 'shadow map 2', 'shadow map 3', 'shadow map 4', 'shaft 1', 'shaft 2', 'shaft 3', 'shaft 4',
         'previous volume', 'volume')
SIZES = (688, 608, 16, 192, 1472, 94208)
HOST = ('view block', 'post block', 'volume constants', 'light block')
GAP = 20  # submissions: a frame of the capture has 9


def study(rows, memory, may_write):
    fogs = [i for i, r in enumerate(rows) if r[3] == 'Dispatch' and len(r[4]['descriptors']) == len(ROLES) and
            tuple(d[3] for d in r[4]['descriptors'][:6]) == SIZES]
    require(fogs and len({rows[i][4]['pipeline'] for i in fogs}) == 1, 'no fog dispatch, or more than one program')
    touched, unfollowed = touch(rows, memory, may_write)
    found = []
    for i in fogs:
        require(i in may_write and may_write[i] == [False] * 15 + [True], 'the fog writes something other than its volume')
        roles = {}
        for name, d in zip(ROLES, rows[i][4]['descriptors']):
            roles[name] = follow(touched, i, i, physical(memory, d))
            roles[name]['handle'] = d[1]
        found.append({'cull': i, 'occlusion': i, 'roles': roles})
    return found, unfollowed, rows[fogs[0]][4]['pipeline']


def verdict(rows, found, pipe, exposed=None):
    """What the capture shows of the fog, as rules: a change in any of them changes what a takeover must hold."""
    line = lambda j: rows[j][4].get('pipeline') if isinstance(rows[j][4], dict) else None
    for n, f in enumerate(found):
        r = f['roles']
        vol, prev = r['volume'], r['previous volume']
        require(vol['next_writer'] is None or line(vol['next_writer']) == pipe, 'the volume has a writer other than the fog')
        require(prev['producer'] is None or line(prev['producer']) == pipe, 'the previous volume was not written by the fog')
        # The two volumes change places with every fog. (Between the capture's bursts frames are missing: no rule across that gap.)
        if n and rows[f['cull']][1] - rows[found[n - 1]['cull']][1] < GAP:
            require(prev['handle'] == found[n - 1]['roles']['volume']['handle'] and vol['handle'] == found[n - 1]['roles']['previous volume']['handle'],
                    'the volumes do not change places')
            require(prev['producer'] == found[n - 1]['cull'], 'the previous volume is not the last fog\'s result')
        for name in HOST:
            require(exposed is None or r[name]['producer'] is not None or r[name]['span'][0] in exposed, name + ' has neither a writer nor a host mapping')


def main(root, modules, out):
    out.mkdir(exist_ok=True)
    with (root / 'resolved.jsonl').open() as f:
        rows = list(map(json.loads, f))
    memory = rows.pop()['memory']
    may_write = rights(root, modules, rows, out / 'rights2.json')
    found, unfollowed, pipe = study(rows, memory, may_write)
    copies_out(rows, memory, found)
    _, exposed, _ = allocations(root / 'mappings.jsonl')
    summary = defaultdict(lambda: defaultdict(Counter))
    for n, f in enumerate(found):
        i = f['cull']
        end = found[n + 1]['cull'] if n + 1 < len(found) else len(rows)
        for name, x in f['roles'].items():
            s = summary[name]
            s['producer'][who(rows, x['producer']) if x['producer'] is not None else
                          ('no command: memory the host writes' if x['span'][0] in exposed else 'no command in the capture, memory the host cannot reach')] += 1
            if x['producer'] is not None:
                s['producer, submissions before the fog'][rows[i][1] - rows[x['producer']][1]] += 1
            for j in x['readers']:
                if j in f['copies_out']:
                    continue
                s['readers before the next fog' if j < end else 'readers after the next fog'][who(rows, j)] += 1
            s['next writer'][who(rows, x['next_writer']) if x['next_writer'] is not None else 'none to the end of the capture'] += 1
            if x['next_writer'] is not None:
                s['next writer, submissions after the fog'][rows[x['next_writer']][1] - rows[i][1]] += 1
                s['next writer comes'][('before' if x['next_writer'] < end else 'after') + ' the next fog'] += 1
    (out / 'fog-lifetime.json').write_text(json.dumps(
        {k: {q: {str(a): b for a, b in c.items()} for q, c in v.items()} for k, v in summary.items()}, indent=1))
    for name, s in summary.items():
        print(name)
        for k, v in s.items():
            print('   ', k + ':', ', '.join(f'{a} ({b})' for a, b in sorted(v.items(), key=lambda t: str(t[0]))))
    spans = sorted({(name, tuple(x['span'])) for f in found for name, x in f['roles'].items()})
    sets, updates = set_references(root, memory, spans, out / 'views.json')
    bound = Counter()
    for r in rows:
        if isinstance(r[4], dict):
            for k in r[4].get('sets') or ():
                for name in sets.get(k, ()):
                    bound[f'{r[3]} reads {name} through a set'] += 1
    print('set updates checked:', updates, '; sets that refer to a followed range:', len(sets), '; such bindings by a submitted command:', dict(bound))
    verdict(rows, found, pipe, exposed)
    # The rings and the shadow maps are also bound through sets by draws. The volumes and the fog's two light tables must not be.
    require(not any(k.split(' reads ')[1].startswith(('volume through', 'previous volume', 'spot lights', 'gobo lights')) for k in bound),
            'a volume or a light table of the fog is read through a descriptor set')
    # Controls: a planted writer of the volume, and of the previous volume before the fog reads it.
    caught = 0
    at = found[2]['cull']
    for what, role, where in (('a foreign writer of the volume', 'volume', at + 1), ('a foreign writer of the previous volume', 'previous volume', at)):
        d = rows[at][4]['descriptors'][ROLES.index(role)]
        spoiled = rows[:where] + [[rows[where][0], rows[where][1], -1, 'Dispatch', {'descriptors': [d], 'pipeline': -1, 'sets': []}]] + rows[where:]
        shifted = {(i if i < where else i + 1): v for i, v in may_write.items()}
        shifted[where] = [True]
        again, _, _ = study(spoiled, memory, shifted)
        try:
            verdict(spoiled, again, pipe)
        except ValueError:
            caught += 1
            continue
        raise SystemExit('control passed: ' + what)
    print('PASS fog lifetime', len(found), 'dispatches,', len(rows), 'commands, pipeline', pipe, 'controls caught', caught)


if __name__ == '__main__':
    main(Path(sys.argv[1]), Path(sys.argv[2]), Path(sys.argv[3]))
