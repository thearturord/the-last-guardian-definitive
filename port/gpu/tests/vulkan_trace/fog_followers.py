# SPDX-License-Identifier: GPL-2.0-or-later
"""The fog's three dispatches together: what links them, who reads what they leave, and how the queues are ordered.

The same capture and method as fog_lifetime.py (every bound range followed through the submitted commands; nothing is run,
nothing is timed), for the stage native/fog_live issues: the volume (lightvolume 572b61b9), the rasterize (8bcef68b: the new
volume and the view's depth into a picture) and the aberration (8d146043: that picture into a second one). On top of the
ranges, the queue submissions: for every producer and consumer on different queues, the wait that orders them (a timeline or
binary semaphore the consumer's queue waits on, signalled on the producer's queue at or after the producer's submission).

    fog_followers.py INDEXED_CAPTURE_DIR MODULES OUT_DIR
"""
from collections import Counter, defaultdict
import json
from pathlib import Path
import sys
from camera_compute import physical
from fog_lifetime import ROLES, SIZES
from occlusion_lifetime import follow, rights, touch, who
from rows import require

RASTER = ('volume constants', 'view block', 'post block', 'first picture', 'depth', 'volume')
ABERRATION = ('post block', 'second picture', 'first picture')


def submissions(root):
    """sub_index -> (queue, waits [(semaphore, value)], signals [(semaphore, value)]) of every queue submission of the capture"""
    subs = {}
    with (root / 'commands.jsonl').open() as f:
        for line in f:
            if '"vkQueueSubmit' not in line:
                continue
            c = json.loads(line)['function']
            a = c['args']
            for s in a.get('pSubmits') or ():
                timeline = s.get('pNext') or {}
                waits = list(zip(s.get('pWaitSemaphores') or (), timeline.get('pWaitSemaphoreValues') or [None] * (s.get('waitSemaphoreCount') or 0)))
                signals = list(zip(s.get('pSignalSemaphores') or (), timeline.get('pSignalSemaphoreValues') or [None] * (s.get('signalSemaphoreCount') or 0)))
                subs[c['sub_index']] = (a['queue'], waits, signals)
    return subs


def ordered(subs, producer, consumer):
    """How the submission `consumer` is ordered after `producer`: 'one queue', 'waits on S', or None"""
    pq, cq = subs[producer][0], subs[consumer][0]
    if pq == cq:
        return 'one queue' if producer <= consumer else None
    signals = defaultdict(list)  # semaphore -> [(sub, value)] on the producer's queue, at or after the producer
    for s, (q, _, sig) in subs.items():
        if q == pq and s >= producer:
            for sem, value in sig:
                signals[sem].append((s, value))
    for s in sorted(subs):
        if s > consumer:
            break
        q, waits, _ = subs[s]
        if q != cq:
            continue
        for sem, value in waits:
            for at, v in signals.get(sem, ()):
                if (value is not None and v is not None and v <= value) or (value is None and at <= s):
                    return f'waits on semaphore {sem}'
    return None


def main(root, modules, out):
    out.mkdir(exist_ok=True)
    with (root / 'resolved.jsonl').open() as f:
        rows = list(map(json.loads, f))
    memory = rows.pop()['memory']
    may_write = rights(root, modules, rows, out / 'rights2.json')
    touched, _ = touch(rows, memory, may_write)
    subs = submissions(root)
    sizes = lambda r: tuple(d[3] for d in r[4]['descriptors'] if len(d) > 3)
    disp = [(i, r) for i, r in enumerate(rows) if r[3] == 'Dispatch' and isinstance(r[4], dict)]
    fogs = [i for i, r in disp if len(r[4]['descriptors']) == len(ROLES) and sizes(r)[:6] == SIZES]
    rasters = [i for i, r in disp if sizes(r) == (16, 688, 608) and len(r[4]['descriptors']) == len(RASTER)]
    aberrations = [i for i, r in disp if sizes(r) == (608,) and len(r[4]['descriptors']) == len(ABERRATION)]
    require(fogs and rasters and aberrations, 'the capture lacks one of the three')
    for name, found in (('volume', fogs), ('rasterize', rasters), ('aberration', aberrations)):
        require(len({rows[i][4]['pipeline'] for i in found}) == 1, name + ': more than one pipeline')
    pipes = {k: rows[v[0]][4]['pipeline'] for k, v in (('volume', fogs), ('rasterize', rasters), ('aberration', aberrations))}
    span = lambda i, k: physical(memory, rows[i][4]['descriptors'][k])
    sub = lambda i: rows[i][1]
    queue = lambda i: subs[sub(i)][0] if sub(i) in subs else None
    stats = defaultdict(Counter)
    stages = 0
    for n, f in enumerate(fogs):
        end = fogs[n + 1] if n + 1 < len(fogs) else len(rows)
        r = next((j for j in rasters if f < j < end), None)
        a = next((j for j in aberrations if r is not None and r < j < end), None)
        if r is None or a is None:
            stats['stage']['a fog without both followers before the next fog (the capture\'s end or gap)'] += 1
            continue
        stages += 1
        stats['queues'][f'volume {queue(f)}, rasterize {queue(r)}, aberration {queue(a)}'] += 1
        stats['submissions'][f'rasterize {sub(r) - sub(f)} after the volume, aberration {sub(a) - sub(r)} after the rasterize'] += 1
        # links: the rasterize reads the volume this fog wrote, the aberration the picture the rasterize wrote, each nothing between
        vol = span(f, ROLES.index('volume'))
        require(span(r, RASTER.index('volume')) == vol, 'the rasterize reads another volume than the fog wrote')
        rv = follow(touched, r, r, vol)
        require(rv['producer'] == f, 'the volume the rasterize reads was written by something after the fog')
        first = span(r, RASTER.index('first picture'))
        require(span(a, ABERRATION.index('first picture')) == first, 'the aberration reads another picture than the rasterize wrote')
        require(follow(touched, a, a, first)['producer'] == r, 'the picture the aberration reads was written by something after the rasterize')
        # every input of the three: who made it, on which queue, and what orders it before its reader
        for reader, roles in ((f, ROLES), (r, RASTER), (a, ABERRATION)):
            for k, role in enumerate(roles):
                x = follow(touched, reader, reader, span(reader, k))
                if x['producer'] is None or rows[reader][4]['descriptors'][k][0] == 'STORAGE_IMAGE' or role == 'volume' and reader == f:
                    continue
                p = x['producer']
                how = ordered(subs, sub(p), sub(reader)) if sub(p) in subs and sub(reader) in subs else 'submission not in the capture'
                stats[f'{who(rows, reader)} reads {role}'][f'{who(rows, p)} on queue {queue(p)}, {sub(reader) - sub(p)} submissions before: {how}'] += 1
                stats['pairs']['across queues' if queue(p) != queue(reader) else 'on one queue'] += 1
                if how is None:
                    stats['unordered'][f'{role} of {who(rows, reader)}'] += 1
        # what the three leave: every reader up to the next writer, and what orders it
        for maker, k, role in ((f, ROLES.index('volume'), 'volume'), (r, RASTER.index('first picture'), 'first picture'),
                               (a, ABERRATION.index('second picture'), 'second picture')):
            x = follow(touched, maker, maker, span(maker, k))
            for j in x['readers']:
                how = ordered(subs, sub(maker), sub(j)) if sub(maker) in subs and sub(j) in subs else 'submission not in the capture'
                where = 'before the next fog' if j < end else 'after the next fog'
                stats[f'{role} read by'][f'{who(rows, j)} on queue {queue(j)}, {where}: {how}'] += 1
                stats['pairs']['across queues' if queue(maker) != queue(j) else 'on one queue'] += 1
                if how is None:
                    stats['unordered'][f'{role} read by {who(rows, j)}'] += 1
            nw = x['next_writer']
            stats[f'{role} next written by'][(who(rows, nw) + (' before' if nw < end else ' after') + ' the next fog') if nw is not None else 'none to the end'] += 1
    (out / 'fog-followers.json').write_text(json.dumps({k: dict(v) for k, v in stats.items()}, indent=1))
    print('pipelines', pipes, '; fogs', len(fogs), 'rasterizes', len(rasters), 'aberrations', len(aberrations), '; stages with all three', stages)
    for name, c in stats.items():
        print(name)
        for k, v in sorted(c.items()):
            print('   ', k, f'({v})')
    require(stages, 'no fog with its followers')
    require(not stats['unordered'], 'a producer and its reader on two queues with nothing ordering them')
    across = stats['pairs']['across queues']
    print('PASS fog followers', stages, 'stages: each follower reads what the one before it wrote, with nothing between;', stats['pairs']['on one queue'],
          'producer and reader pairs on one Vulkan queue (ordered by submission order),', across, 'across queues' + (' (each ordered by a wait)' if across else ''))


if __name__ == '__main__':
    main(Path(sys.argv[1]), Path(sys.argv[2]), Path(sys.argv[3]))
