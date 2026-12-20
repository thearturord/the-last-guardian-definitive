# SPDX-License-Identifier: GPL-2.0-or-later
"""Cave shadow accesses after the first masks, from submitted Vulkan work.

Run on the directory produced by submitted.py (layouts11). No assumption
that a bound sampler actually fetches. Index gaps end a lifetime witness.
"""
import argparse
import json
from collections import Counter, defaultdict
from pathlib import Path

from occlusion_lifetime import contiguous_bounds
from submitted import descriptors, extract
from rows import require


def identify(root):
    images, views, handles, singles, depth_layers = {}, defaultdict(list), {}, {}, {}
    with (root / 'commands.jsonl').open('rb') as src:
        for line in src:
            if b'"vkCmdBeginRendering"' in line:
                cmd = json.loads(line)
                depth = cmd['function']['args']['pRenderingInfo'].get('pDepthAttachment')
                if depth and depth['imageView'] in singles:
                    depth_layers[cmd['index']] = singles[depth['imageView']]
                continue
            if b'"vkCreateImage"' not in line and b'"vkCreateImageView"' not in line:
                continue
            a = json.loads(line)['function']['args']
            t = a['pCreateInfo']
            if 'pView' in a:
                handles[a['pView']] = t['image']
            if 'pImage' in a and t['format'] == 'VK_FORMAT_D32_SFLOAT' and (
                    t['extent'] == dict(width=2048, height=2048, depth=1)):
                require(t['mipLevels'] == 1, 'unexpected shadow mip count')
                images[a['pImage']] = t['arrayLayers']
            if 'pView' in a and t['image'] in images:
                r = t['subresourceRange']
                require(int(r['aspectMask'], 0) == 2 and r['baseMipLevel'] == 0 and
                        r['levelCount'] == 1, 'unexpected depth view')
                views[t['image']].append((r['baseArrayLayer'], r['layerCount']))
                if images[t['image']] == 4 and r['layerCount'] == 1:
                    singles[a['pView']] = r['baseArrayLayer']
    require(sorted(images.values()) == [1, 1, 1, 1, 4], 'ambiguous shadow family')
    sun, = [h for h in images if images[h] == 4]
    require({(0, 4), *((i, 1) for i in range(4))} <= set(views[sun]), 'missing array or layer')
    return sun, images, handles, depth_layers


def set_reads(root, images, handles):
    # A set can be reused. Retain the union of possible readers, never
    # infer which version or array element a draw actually sampled.
    sets, updates = defaultdict(set), 0
    with (root / 'states.jsonl').open('rb') as src:
        for line in src:
            if b'"vkUpdateDescriptorSets"' not in line:
                continue
            a = json.loads(line)['function']['args']
            require(not a['descriptorCopyCount'], 'untracked descriptor copy')
            for w in a['pDescriptorWrites']:
                updates += 1
                for d in descriptors([w], handles):
                    if d[1] in images:
                        require(d[0] == 'SAMPLED_IMAGE', 'set may write shadow')
                        sets[w['dstSet']].add(d[1])
    return sets, updates


def distinct(memory, images):
    for h in images:
        mem, start, n = memory[str(h)]
        require(mem and n > 0, 'unbacked depth image')
        for other, (m, lo, size) in memory.items():
            require(int(other) == h or m != mem or start + n <= lo or lo + size <= start,
                    ('alias requires separate tracking', h, other))


def events(row, images):
    _, _, _, op, a = row
    if op == 'EndRendering':
        return
    if op == 'BeginRendering':
        for t in a:
            if t and t[0] in images:
                require(t[1:] == ['LOAD', 'STORE'], 'unknown attachment lifetime')
        return
    for d in a.get('descriptors', []):
        if d[1] in images:
            require(d[0] == 'SAMPLED_IMAGE', 'unexpected descriptor rights')
            yield d[1], 'compute' if op.startswith('Dispatch') else 'sample'
    for t in a.get('targets') or ():
        if t and t[0] in images:
            require(op.startswith('Draw'), 'unexpected target')
            yield t[0], 'draw'
    if a.get('image') in images:
        require(op == 'ClearDepthStencilImage', 'unexpected clear')
        r, = a['pRanges']
        layers = images[a['image']]
        require(int(r['aspectMask'], 0) == 2 and r['baseMipLevel'] == 0 and r['levelCount'] in (1, 0xffffffff),
                'different clear')
        depth = a['pDepthStencil']['depth']
        require(depth in (0, 1), 'unrecognised clear')
        if layers == 4 and r['layerCount'] == 1:
            require(0 <= r['baseArrayLayer'] < layers, 'invalid layer')
            yield a['image'], ('one' if depth else 'zero') + str(r['baseArrayLayer'])
        else:
            require(not r['baseArrayLayer'] and r['layerCount'] in (layers, 0xffffffff), 'partial clear')
            yield a['image'], 'clear' if depth else 'zero'
    require(a.get('dstImage') not in images, 'other shadow writer')
    if a.get('srcImage') in images:
        require(op == 'CopyImageToBuffer', 'unknown transfer')
        yield a['srcImage'], 'readback'


def intervals(stream):
    """Adjacent clear -> clear only. Require a later pixel read after compute."""
    starts = [i for i, (_, _, k) in enumerate(stream) if k == 'clear']
    for l, r in zip(starts, starts[1:]):
        window = stream[l+1:r]
        uses = [k for _, _, k in window if k not in ('readback', 'set')]
        require(uses and uses[0] == 'draw' and
                uses == ['draw'] * uses.count('draw') + ['sample', 'compute', 'compute', 'sample'],
                ('incomplete or unexpected shadow chain', stream[l], Counter(uses)))
        require(stream[l][1] != window[-1][1], 'no release boundary witnessed')
        yield (stream[l], window, stream[r])


def audit_full(root, images, sets, active, sample, sun, depth_layers, export):
    # As in skin_windows, replay the submit order, not recording order.
    # The sampled rows alone cannot tell us the first producer.
    totals, last = defaultdict(Counter), {}
    seen = Counter()
    before_first, last_before_clear = Counter(), defaultdict(Counter)
    layer = None
    log = []
    def observe(row):
        nonlocal layer
        i, sub, idx, op, a = row
        if op == 'BeginRendering':
            layer = depth_layers.get(idx)
        if op == 'EndRendering':
            layer = None
        if i in sample:
            require(sample[i] == tuple(row[1:4]), 'index mismatch between streams')
            del sample[i]
        bindings = {h for s in a.get('sets') or () for h in sets.get(s, ())} if isinstance(a, dict) else set()
        for h, kind in [(h, 'set') for h in bindings] + list(events(row, images)):
            if h not in last:
                require(kind == 'zero', ('no initial clear', h, i, kind))
                print('initial clear', h, 'seq', i, 'submission', sub)
            if h == sun and kind == 'draw':
                require(layer is not None, 'no binding for layer')
                kind += str(layer)
            if export:
                log.append((i, sub, h, 'array-zero' if h == sun and kind == 'zero' else kind, op))
            if kind in ('zero', 'clear') or kind.startswith(('one', 'zero')):
                if h in last:
                    last_before_clear[h][last[h][0]] += 1
                seen[h] += 1
            elif seen[h] == 1:
                before_first[h, kind] += 1
            totals[h][kind] += 1
            last[h] = (kind, sub)
    # Dynamic state does not affect the image identities or command numbers.
    extract(root/'commands.jsonl', '/dev/null', root/'states.jsonl', observe=observe)
    require(not sample, 'sample missing from submissions')
    for h in images:
        counts = totals[h]
        print('full', h, dict(counts), 'before first redraw',
              {k:n for (key,k),n in before_first.items() if key==h},
              'last possible use before reset', dict(last_before_clear[h]))
        require(counts['zero'] == 1, 'initialization count')
        if h not in active:
            require(not counts['draw'] and not counts['clear'], 'other writer outside the sample')
    if export:
        with Path(export).open('w') as f:
            for entry in log:
                print(*entry, file=f)


def check(root, full=False, export=None):
    sun, images, handles, depth_layers = identify(root)
    rows = list(map(json.loads, (root / 'resolved.jsonl').open()))
    meta = rows.pop()
    require(len(meta['queues']) == 1, 'not a single queue')
    distinct(meta['memory'], images)
    sets, updates = set_reads(root, images, handles)
    require(updates, 'descriptor set updates missing')
    bounds = contiguous_bounds(rows)
    chains, counts, programs = defaultdict(list), defaultdict(Counter), Counter()
    for i, row in enumerate(rows):
        if isinstance(row[4], dict):
            for h in {h for s in row[4].get('sets') or () for h in sets.get(s, ())}:
                counts[h]['set'] += 1
                chains[h, bounds[i][0]].append((row[0], row[1], 'set'))
        for h, kind in events(row, images):
            chains[h, bounds[i][0]].append((row[0], row[1], kind))
            counts[h][kind] += 1
            if kind == 'compute':
                programs[h, row[4]['pipeline']] += 1
    require(set(counts) == set(images) and set(counts[sun]) - {'set'} == {'compute'}, 'cave array not read-only')
    active = {h for h in images if counts[h]['clear']}
    require(len(active) == 2 and {h for h in images if counts[h]['draw']} == active, 'wrong spot set')
    for h in images:
        complete = [chain for (key, _), v in chains.items() if h == key for chain in intervals(v)]
        if h in active:
            require(complete, 'no complete chain')
        print(h, images[h], 'layers', dict(counts[h]), 'clear-to-clear', len(complete),
              'last possible use', dict(Counter(w[-1][-1] for _, w, _ in complete)),
              'compute pipelines', sorted((p, n) for (k, p), n in programs.items() if k == h))
    print('contiguous segments', len(set(bounds)), 'set writes', updates,
          'sets referencing these images', len(sets))
    if full or export:
        audit_full(root, images, sets, active, {r[0]:tuple(r[1:4]) for r in rows},
                   sun, depth_layers, export)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('root', type=Path)
    parser.add_argument('--full', action='store_true', help='also reconstruct earlier submitted work')
    parser.add_argument('--export', type=Path, help='save the entire ordered access list')
    check(**vars(parser.parse_args()))
