# SPDX-License-Identifier: GPL-2.0-or-later
"""Who produces, overwrites and reads what the ambient occlusion touches.

The occlusion is two dispatches a view: the tile cull (cs_saotilecull) and the
occlusion itself (cs_ambientocclusion). For every pair of an assisted Vulkan
capture this follows each bound range of device memory through the submitted
commands: the last writer before the pair, any write between the two, the
readers after it and the next writer. Write rights of compute come from the
shaders, as in camera_compute.py. Nothing is run and no time is measured.

    occlusion_lifetime.py INDEXED_CAPTURE_DIR MODULES OUT_DIR

Draws are taken to read what they push and to write their targets. A dispatch
whose shader could not be read is taken to write every storage binding. Draws that bind descriptor
sets are not followed command by command: instead every descriptor set update
of the capture is checked for a reference to one of the followed ranges.
"""
from collections import Counter, defaultdict
import json
from pathlib import Path
import sys
from camera_compute import interface, physical, pushes
from host_access import allocations
from rows import require
from submitted import descriptors

CONSTANTS, LIST = 4416, 480
CULL = ('constants', 'tile list', 'block of 128', 'target', 'half depth')
OCCLUSION = ('tile list', 'constants', 'block of 32', 'target', 'half depth', 'normals', 'table 1', 'table 2')


def rights(root, modules, rows, cache):
    """Row number -> one flag a descriptor: the shader may write it."""
    if cache.exists():
        return {int(k): v for k, v in json.loads(cache.read_text()).items()}
    shaders = {}
    for line in (root / 'compute.jsonl').open():
        a = json.loads(line)['function']['args']
        for k, ci in zip(a['pPipelines'], a['pCreateInfos'], strict=True):
            shaders[k] = ci['stage']['module']
    plans = {}
    wanted = {r[2]: i for i, r in enumerate(rows) if r[3].startswith('Dispatch') and not r[4]['sets']}
    out = {}
    for idx, layout, actual, slots in pushes(root / 'commands.jsonl', wanted, indirect=True):
        i = wanted[idx]
        b = rows[i][4]
        require(b['descriptors'] == actual and len(slots) == len(actual), 'wrong push contents')
        if b['pipeline'] not in plans:
            try:
                plans[b['pipeline']] = interface(modules / f"sh{shaders[b['pipeline']]}")
            except (ValueError, KeyError, FileNotFoundError):
                plans[b['pipeline']] = None
        plan = plans[b['pipeline']]
        if plan is not None and set(slots) <= set(plan):
            out[i] = [bool(plan[s][1]) for s in slots]
    cache.write_text(json.dumps(out))
    return out


def accesses(memory, row, may_write):
    """(memory, first byte, end, written, read) of one submitted command."""
    op, a = row[3], row[4]

    def image(key):
        # (an image the capture gives no memory for, the swapchain's, shares none with anything followed here)
        mem, start, n = memory.get(str(key), (-key, 0, 1))
        return mem, start, start + n

    def buffer(key, off, size):
        return physical(memory, ('STORAGE_BUFFER', key, off, size)) if str(key) in memory else (-key, 0, 1)

    if op in ('Draw', 'DrawIndexed', 'DrawIndexedIndirect', 'Dispatch', 'DispatchIndirect'):
        for k, d in enumerate(a['descriptors']):
            storage = d[0].startswith('STORAGE_')
            if op.startswith('Dispatch'):
                write = may_write[k] if may_write is not None else storage
            else:
                write = False
            # (a resource the capture gives no memory for is followed by its handle alone)
            yield (*(physical(memory, d) if str(d[1]) in memory else (-d[1], 0, 1)), write, True)
        for t in a.get('targets') or ():
            if t:
                yield (*image(t[0]), True, True)
    elif op == 'BeginRendering':
        for t in a:
            if t and t[1] != 'LOAD':
                yield (*image(t[0]), True, False)
    elif op == 'CopyBuffer':
        for r in a['pRegions']:
            yield (*buffer(a['srcBuffer'], r['srcOffset'], r['size']), False, True)
            yield (*buffer(a['dstBuffer'], r['dstOffset'], r['size']), True, False)
    elif op in ('CopyImage', 'BlitImage'):
        yield (*image(a['srcImage']), False, True)
        yield (*image(a['dstImage']), True, False)
    elif op == 'CopyImageToBuffer':
        yield (*image(a['srcImage']), False, True)
        yield (*image(a['dstBuffer']), True, False)  # (the whole buffer: the packed size is not in the row)
    elif op == 'CopyBufferToImage':
        yield (*image(a['srcBuffer']), False, True)
        yield (*image(a['dstImage']), True, False)
    elif op in ('ClearColorImage', 'ClearDepthStencilImage'):
        yield (*image(a['image']), True, False)
    elif op == 'UpdateBuffer':
        yield (*buffer(a['dstBuffer'], a['dstOffset'], a['dataSize']), True, False)
    elif op == 'FillBuffer':
        yield (*buffer(a['dstBuffer'], a['dstOffset'], a['size']), True, False)
    else:
        require(op == 'EndRendering', 'unknown command ' + op)


def who(rows, i):
    r = rows[i]
    return r[3] + (' ' + str(r[4]['pipeline']) if isinstance(r[4], dict) and 'pipeline' in r[4] else '')


def touch(rows, memory, may_write):
    """Every access of the capture, once, and the commands that bind descriptor sets."""
    touched, unfollowed = [], Counter()
    for i, r in enumerate(rows):
        if isinstance(r[4], dict) and r[4].get('sets'):
            unfollowed[r[3]] += 1
        touched.append(list(accesses(memory, r, may_write.get(i) if r[3].startswith('Dispatch') else None)))
    return touched, unfollowed


def contiguous_bounds(rows):
    """For every index, the half-open slice with no missing submitted command."""
    bounds = []
    for i in range(1, len(rows)):
        require(rows[i][0] > rows[i-1][0], 'repeated or reversed submission index')
        if rows[i][0] != rows[i-1][0] + 1:
            bounds.extend([(len(bounds), i)] * (i - len(bounds)))
    bounds.extend([(len(bounds), len(rows))] * (len(rows) - len(bounds)))
    return bounds


def follow(touched, first, last, span, *, bounds=None):
    """One range around the commands first..last: the last writer before, writers between, readers after and the next writer."""
    mem, lo, hi = span

    def hits(i):
        return [(w, rd) for m, s, e, w, rd in touched[i] if m == mem and s < hi and lo < e]

    begin, end = bounds[first] if bounds is not None else (0, len(touched))
    require(begin <= first <= last < end, 'chain crosses a gap in the capture')
    before = next((j for j in range(first - 1, begin - 1, -1) if any(w for w, _ in hits(j))), None)
    between = [j for j in range(first + 1, last) if any(w for w, _ in hits(j))]
    readers, after = [], None
    for j in range(last + 1, end):
        h = hits(j)
        if any(w for w, _ in h):
            after = j
            break
        if h:
            readers.append(j)
    return {'span': span, 'producer': before, 'between': between, 'readers': readers, 'next_writer': after}


def study(rows, memory, may_write):
    """Follow every range of every pair. Returns the pairs with their findings."""
    pairs, pending = [], None
    for i, r in enumerate(rows):
        if r[3] != 'Dispatch':
            continue
        d = r[4]['descriptors']
        if len(d) not in (len(CULL), len(OCCLUSION)) or not any(x[0] == 'STORAGE_BUFFER' and x[3] == CONSTANTS for x in d):
            continue
        if len(d) == len(CULL):
            require(pending is None, 'two tile culls in a row')
            pending = i
        else:
            require(len(d) == len(OCCLUSION) and pending is not None, 'occlusion without its tile cull')
            pairs.append((pending, i))
            pending = None
    require(pairs and pending is None, 'no complete pair')
    cull_pipe, ao_pipe = {rows[c][4]['pipeline'] for c, _ in pairs}, {rows[a][4]['pipeline'] for _, a in pairs}
    require(len(cull_pipe) == 1 and len(ao_pipe) == 1 and cull_pipe != ao_pipe, 'more than one program')
    touched, unfollowed = touch(rows, memory, may_write)
    for c, a in pairs:
        require(c in may_write and a in may_write, 'no shader rights for the pair')
        require(may_write[c] == [False, True, False, False, False], 'the tile cull writes something other than its list')
        require(may_write[a] == [False, False, False, True, False, False, False, False], 'the occlusion writes something other than its target')

    found = []
    for n, (c, a) in enumerate(pairs):
        roles = {}
        for name, d in zip(CULL, rows[c][4]['descriptors']):
            roles[name] = physical(memory, d)
        for name, d in zip(OCCLUSION, rows[a][4]['descriptors']):
            span = physical(memory, d)
            require(roles.setdefault(name, span) == span, name + ' differs between the cull and the occlusion')
        facts = {}
        for name, span in roles.items():
            facts[name] = follow(touched, c, a, span)
        found.append({'cull': c, 'occlusion': a, 'roles': facts})
    return found, unfollowed, cull_pipe.pop(), ao_pipe.pop()


def set_references(root, memory, spans, cache):
    """Descriptor sets of the capture that refer to one of the spans: {set: roles}. A dynamic buffer counts with its whole buffer."""
    if cache.exists():
        views = {int(k): v for k, v in json.loads(cache.read_text()).items()}
    else:
        views = {}
        with (root / 'commands.jsonl').open('rb') as f:
            for line in f:
                if b'"vkCreateImageView"' in line:
                    a = json.loads(line)['function']['args']
                    views[a['pView']] = a['pCreateInfo']['image']
        cache.write_text(json.dumps(views))
    hit, updates = defaultdict(set), 0
    with (root / 'states.jsonl').open('rb') as f:
        for line in f:
            if b'"vkUpdateDescriptorSets"' not in line:
                continue
            a = json.loads(line)['function']['args']
            require(not a['descriptorCopyCount'], 'descriptor copies are not followed')
            for w in a['pDescriptorWrites']:
                updates += 1
                for d in descriptors([w], views):
                    if str(d[1]) not in memory:
                        continue
                    mem, lo, hi = physical(memory, d)
                    if d[0].endswith('_DYNAMIC'):
                        _, lo, n = memory[str(d[1])]
                        hi = lo + n
                    for name, (m, s, e) in spans:
                        if m == mem and s < hi and lo < e:
                            hit[w['dstSet']].add(name)
    return hit, updates


def check_output_sets(root, memory, rows, spans, out):
    """Conservative supplement for passes that write images through pushed descriptors.

    Set updates have no version in these tables. Even a possible additional
    user prevents a claim about a private image's final consumer.
    """
    sets, updates = set_references(root, memory, sorted(spans), out / 'views.json')
    bound = Counter(role for r in rows if isinstance(r[4], dict)
                    for key in r[4].get('sets') or () for role in sets.get(key, ()))
    print('descriptor writes', updates, 'sets possibly naming outputs', len(sets),
          'potential consumers through bound sets', dict(bound))
    require(updates or not any(isinstance(r[4], dict) and r[4].get('sets') for r in rows),
            'no updates for submitted descriptor sets')
    require(not bound, 'unresolved set reference to a stage output')


def verdict(rows, found, cull_pipe, ao_pipe, exposed=None):
    """What must hold for the pair to be taken over as it is submitted today."""
    for n, f in enumerate(found):
        for name, x in f['roles'].items():
            require(not x['between'], f'{name} is written between the tile cull and the occlusion at row {x["between"][:1]}')
            # Without a writer among the commands, the bytes can only have come through a host mapping.
            # (The first list and target, and the two tables, were written before the indexed commands begin.)
            if name in ('constants', 'block of 128'):
                require(exposed is None or x['producer'] is not None or x['span'][0] in exposed, name + ' has neither a writer nor a host mapping')
            if name in ('half depth', 'normals', 'block of 32'):
                require(x['producer'] is not None, name + ' has no writer in the capture')
        lst, tgt = f['roles']['tile list'], f['roles']['target']
        pipe = lambda j: rows[j][4].get('pipeline') if isinstance(rows[j][4], dict) else None
        require(lst['producer'] is None or pipe(lst['producer']) == cull_pipe, 'the tile list has another writer')
        require(lst['next_writer'] is None or pipe(lst['next_writer']) == cull_pipe, 'the tile list has another writer afterwards')
        require(all(rows[j][3] == 'CopyBuffer' and j in f['copies_out'] for j in lst['readers']), 'the tile list has another reader')
        require((n == 0 and tgt['producer'] is None) or pipe(tgt['producer']) == ao_pipe, 'the target was written by something other than the occlusion')
        require(tgt['next_writer'] is None or pipe(tgt['next_writer']) == ao_pipe, 'the target is written by something other than the next occlusion')
        require(all(rows[j][3].startswith('Draw') or pipe(j) == cull_pipe or j in f['copies_out'] for j in tgt['readers']),
                'the target has a reader that is neither a draw nor the next tile cull')


def group(rows, f):
    """The occlusion's whole group in the submitted order: depth draw, tile cull, occlusion, a second occlusion draw, two blur
    dispatches that pass its target to and fro, and the draw that joins both results. Returns the last one's target."""
    c, a = f['cull'], f['occlusion']
    work = [j for j in range(a + 1, min(len(rows), a + 60)) if rows[j][3].startswith(('Draw', 'Dispatch'))][:4]
    before = next(j for j in range(c - 1, -1, -1) if rows[j][3].startswith(('Draw', 'Dispatch')))
    require(len(work) == 4 and all(rows[j][1] == rows[c][1] for j in (before, *work)), 'the group is not in one submission')
    images = lambda j: [d[1] for d in rows[j][4]['descriptors'] if not d[0].endswith('_BUFFER')]
    targets = lambda j: sorted({t[0] for t in rows[j][4].get('targets') or () if t})
    target, depth, normals = (rows[a][4]['descriptors'][k][1] for k in (3, 4, 5))
    first, blur_x, blur_y, join = work
    require(before == f['roles']['half depth']['producer'] and rows[before][3] == 'Draw' and targets(before) == [depth],
            'the half depth is not drawn directly before the tile cull')
    require(rows[first][3] == 'Draw' and len(targets(first)) == 1 and {depth, normals} <= set(images(first)) and target not in images(first),
            'no second occlusion draw after the occlusion')
    mine = targets(first)[0]
    require(rows[blur_x][3] == rows[blur_y][3] == 'Dispatch' and len(images(blur_x)) == 2 and images(blur_x)[0] == mine and
            images(blur_y) == [images(blur_x)[1], mine], 'no pair of blur dispatches on the second occlusion')
    require(rows[join][3] == 'Draw' and len(targets(join)) == 1 and {target, mine, depth, normals} <= set(images(join)),
            'no draw that joins the two occlusions')
    return tuple(rows[j][4]['pipeline'] for j in (before, c, a, *work))


def copies_out(rows, memory, found):
    """Readers that copy to a place no later command reads: the capture's own samples."""
    later = []
    for i, r in enumerate(rows):
        for m, s, e, w, rd in accesses(memory, r, None):
            if rd:
                later.append((m, s, e, i))
    for f in found:
        out = set()
        for x in f['roles'].values():
            for j in x['readers']:
                if not rows[j][3].startswith('Copy'):
                    continue
                dst = [(m, s, e) for m, s, e, w, rd in accesses(memory, rows[j], None) if w]
                if not any(m == dm and s < de and ds < e and i > j for dm, ds, de in dst for m, s, e, i in later):
                    out.add(j)
        f['copies_out'] = out


def main(root, modules, out):
    out.mkdir(exist_ok=True)
    with (root / 'resolved.jsonl').open() as f:
        rows = list(map(json.loads, f))
    memory = rows.pop()['memory']
    may_write = rights(root, modules, rows, out / 'rights2.json')  # (2: with the indirect dispatches)
    found, unfollowed, cull_pipe, ao_pipe = study(rows, memory, may_write)
    copies_out(rows, memory, found)
    _, exposed, _ = allocations(root / 'mappings.jsonl')
    summary = defaultdict(lambda: defaultdict(Counter))
    lines = []
    for n, f in enumerate(found):
        c, a = f['cull'], f['occlusion']
        end = found[n + 1]['cull'] if n + 1 < len(found) else len(rows)
        for name, x in f['roles'].items():
            s = summary[name]
            s['producer'][who(rows, x['producer']) if x['producer'] is not None else
                          ('no command: memory the host writes' if x['span'][0] in exposed else 'no command in the capture, memory the host cannot reach')] += 1
            if x['producer'] is not None:
                s['producer, submissions before the cull'][rows[c][1] - rows[x['producer']][1]] += 1
            for j in x['readers']:
                if j < end:
                    s['readers before the next pair']['the capture\'s own copy out' if j in f['copies_out'] else who(rows, j)] += 1
                else:
                    s['readers after the next pair began']['copy out' if rows[j][3].startswith('Copy') else who(rows, j)] += 1
            s['next writer'][who(rows, x['next_writer']) if x['next_writer'] is not None else 'none to the end of the capture'] += 1
            if x['next_writer'] is not None:
                s['next writer, submissions after the occlusion'][rows[x['next_writer']][1] - rows[a][1]] += 1
                inside = [j for j in x['readers'] if j not in f['copies_out']]
                s['next writer, submissions after the last reader'][rows[x['next_writer']][1] - rows[inside[-1] if inside else a][1]] += 1
            lines.append(' '.join(map(str, (rows[c][0], rows[a][0], name.replace(' ', '_'), *x['span'],
                                            x['producer'] if x['producer'] is not None else -1, len(x['readers']),
                                            x['next_writer'] if x['next_writer'] is not None else -1))))
    (out / 'occlusion-lifetime.txt').write_text('\n'.join(lines) + '\n')
    (out / 'occlusion-lifetime.json').write_text(json.dumps(
        {k: {q: {str(a): b for a, b in c.items()} for q, c in v.items()} for k, v in summary.items()}, indent=1))
    for name, s in summary.items():
        print(name)
        for k, v in s.items():
            print('   ', k + ':', ', '.join(f'{a} ({b})' for a, b in sorted(v.items(), key=lambda t: str(t[0]))))
    print('commands between the cull and its occlusion:', dict(Counter(
        'only the capture\'s own copies' if all(j in f['copies_out'] or rows[j][3].startswith('Copy') for j in range(f['cull'] + 1, f['occlusion'])) and f['occlusion'] - f['cull'] > 1
        else str(f['occlusion'] - f['cull'] - 1) for f in found)))
    spans = sorted({(name, tuple(x['span'])) for f in found for name, x in f['roles'].items()})
    sets, updates = set_references(root, memory, spans, out / 'views.json')
    bound = Counter()
    for r in rows:
        if isinstance(r[4], dict):
            for k in r[4].get('sets') or ():
                for name in sets.get(k, ()):
                    bound[f'{r[3]} reads {name} through a set'] += 1
    print('commands that bind descriptor sets:', dict(unfollowed), '; set updates checked:', updates,
          '; sets that refer to a followed range:', len(sets), '; such bindings by a submitted command:', dict(bound))
    verdict(rows, found, cull_pipe, ao_pipe, exposed)
    print('the group in submitted order, pipelines (pairs):', dict(Counter(group(rows, f) for f in found)))
    # The constants and the block of 128 lie in rings the host writes, and draws bind such a ring whole with a dynamic offset:
    # that says nothing about these bytes, and those two are private copies or nothing in any takeover. The rest must be free of sets.
    require(all('constants' in k or 'block of 128' in k for k in bound), 'a device-written range is read through a descriptor set')
    # Controls on a copy of the rows: each must be refused.
    c, a = found[1]['cull'], found[1]['occlusion']
    caught = 0
    for what, row, at, right in (
            ('a write to the constants between the two', 'constants', c + 1, [True]),
            ('a write to the depth between the two', 'half depth', c + 1, [True]),
            ('a foreign reader of the tile list', 'tile list', a + 1, [False]),
            ('a foreign writer of the tile list', 'tile list', a + 1, [True]),
            ('a foreign writer of the target', 'target', a + 1, [True]),
            ('a foreign compute reader of the target', 'target', a + 1, [False])):
        d = rows[c][4]['descriptors'][CULL.index(row)]
        spoiled = rows[:at] + [[rows[at][0], rows[at][1], -1, 'Dispatch', {'descriptors': [d], 'pipeline': -1, 'sets': []}]] + rows[at:]
        shifted = {(i if i < at else i + 1): v for i, v in may_write.items()}
        shifted[at] = right
        again = study(spoiled, memory, shifted)[0]
        copies_out(spoiled, memory, again)
        try:
            verdict(spoiled, again, cull_pipe, ao_pipe)
        except ValueError:
            caught += 1
            continue
        raise SystemExit('control passed: ' + what)
    print('PASS occlusion lifetime', len(found), 'pairs,', len(rows), 'commands, cull pipeline', cull_pipe, 'occlusion pipeline', ao_pipe,
          'controls caught', caught)


if __name__ == '__main__':
    main(Path(sys.argv[1]), Path(sys.argv[2]), Path(sys.argv[3]))
