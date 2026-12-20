# SPDX-License-Identifier: GPL-2.0-or-later
"""The display stage in a GFXReconstruct capture: identities, formats, order, submissions and lifetimes of what SMAA, Post 2, the overlays and
the HDR conversion touch, and what the port's presenter does with the display image.

The method of tests/m4/post_own/post_lifetime.py and tests/vulkan_trace/occlusion_lifetime.py: every bound range of device memory is followed
through the submitted commands (last writer before, readers after up to the next writer; a walk stops at a gap of the capture). Compute write
rights come from the shaders; draws read what they bind and write their targets. Programs are named by the shader hashes of their pipelines
(states.jsonl, SPIR-V modules), never by a recorded order. Image and view formats come from vkCreateImage and vkCreateImageView; the
viewport, scissor and attachment view in effect at each draw from the dynamic-state index (dynamic.jsonl). Nothing is run, nothing is timed.

    display_lifetime.py INDEXED_CAPTURE_DIR MODULES OUT_DIR

OUT_DIR may hold rights2.json from post_lifetime.py, fog_lifetime.py or occlusion_lifetime.py on the same capture. The pipeline, image and
dynamic-state tables are cached there (display-tables.json) after the first run.
"""
from collections import Counter, defaultdict
import json
from pathlib import Path
import re
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "vulkan_trace"))
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "post_own"))
from camera_compute import physical  # noqa: E402
from occlusion_lifetime import contiguous_bounds, follow, rights, touch  # noqa: E402
from post_lifetime import programs  # noqa: E402
from rows import require  # noqa: E402

SMAA = {('0ea3ec8b', '248ce988'): 'edges', ('0a449aef', 'f485cf34'): 'weights', ('0811cca2', '9337244f'): 'blend'}
HDR = ('1568d230', 'd1884a19')


def shader(modules, module):
    names = {f'{int(s, 16):08x}' for s in re.findall(rb'0x([0-9a-fA-F]{1,16})\x00', (modules / f'sh{module}').read_bytes())}
    return names.pop() if len(names) == 1 else 'unknown'


def tables(root, modules, rows, cache):
    """Graphics pipelines -> shader pair; images -> creation; views -> image and format; draw index -> viewport, scissor, attachment views."""
    if cache.exists():
        t = json.loads(cache.read_text())
        return ({int(k): v for k, v in t['pipelines'].items()}, {int(k): v for k, v in t['images'].items()},
                {int(k): v for k, v in t['views'].items()}, {int(k): v for k, v in t['draws'].items()})
    pipes = {}
    with (root / 'states.jsonl').open('rb') as f:
        for line in f:
            if b'"vkCreateGraphicsPipelines"' not in line:
                continue
            a = json.loads(line)['function']['args']
            for key, info in zip(a['pPipelines'], a['pCreateInfos'], strict=True):
                pipes[key] = [shader(modules, s['module']) for s in info['pStages']]
    images, views = {}, {}
    with (root / 'commands.jsonl').open('rb') as f:
        for line in f:
            if b'"vkCreateImage"' in line:
                a = json.loads(line)['function']['args']
                c = a['pCreateInfo']
                images[a['pImage']] = {'format': c['format'], 'extent': c['extent'], 'mips': c['mipLevels'], 'flags': c['flags'], 'usage': c['usage']}
            elif b'"vkCreateImageView"' in line:
                a = json.loads(line)['function']['args']
                c = a['pCreateInfo']
                views[a['pView']] = {'image': c['image'], 'format': c['format'], 'levels': c['subresourceRange']['levelCount']}
    wanted = {r[2] for r in rows if r[3] == 'Draw'}
    draws, state = {}, defaultdict(dict)
    with (root / 'dynamic.jsonl').open('rb') as f:
        for line in f:
            e = json.loads(line)
            fn, a = e['function']['name'], e['function']['args']
            s = state[a.get('commandBuffer')]
            if fn == 'vkCmdBeginRendering':
                s['attachments'] = [x['imageView'] for x in a['pRenderingInfo']['pColorAttachments'] or ()]
                s['area'] = a['pRenderingInfo']['renderArea']['extent']
            elif fn in ('vkCmdSetViewportWithCount', 'vkCmdSetViewport'):
                v = a['pViewports'][0]
                s['viewport'] = [v['x'], v['y'], v['width'], v['height']]
            elif fn in ('vkCmdSetScissorWithCount', 'vkCmdSetScissor'):
                r = a['pScissors'][0]
                s['scissor'] = [r['offset']['x'], r['offset']['y'], r['extent']['width'], r['extent']['height']]
            elif fn == 'vkCmdDraw' and e['index'] in wanted:
                draws[e['index']] = dict(s)
    cache.write_text(json.dumps({'pipelines': pipes, 'images': images, 'views': views, 'draws': draws}))
    return pipes, images, views, draws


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
    comp = programs(root, modules)
    pipes, images, views, dyn = tables(root, modules, rows, out / 'display-tables.json')

    def kind(i):
        r = rows[i]
        a = r[4] if isinstance(r[4], dict) else {}
        if r[3] == 'Dispatch':
            return comp.get(a.get('pipeline'), 'dispatch')
        if r[3] == 'Draw':
            pair = tuple(pipes.get(a.get('pipeline'), ['?', '?']))
            return SMAA.get(pair) or ('hdr' if pair == HDR else 'draw ' + '/'.join(pair))
        return r[3]

    def img(i, k):
        return [d[1] for d in rows[i][4]['descriptors'] if 'IMAGE' in d[0]][k]

    def target(i):
        return rows[i][4]['targets'][0][0]

    def span(image):
        return physical(memory, ('SAMPLED_IMAGE', image))

    stats, bad = defaultdict(Counter), Counter()
    found = []
    for i, r in enumerate(rows):
        if kind(i) != 'post 2':
            continue
        lo, hi = bounds[i]
        t = img(i, 0)  # (u0: Post 2 binds its output first; post_trace.py)
        s_in = img(i, 1)
        # the AA trio: the last three draws before Post 2 in the same stretch of the capture
        aa = [j for j in range(i - 1, lo - 1, -1) if rows[j][3] == 'Draw'][:3][::-1]
        # the conversion: the first HDR draw after Post 2
        hdr = next((j for j in range(i + 1, hi) if kind(j) == 'hdr'), None)
        if len(aa) < 3 or hdr is None:
            stats['interval']['AA or conversion outside the capture stretch'] += 1
            continue
        e, w, b = aa
        rec = {'post2': i, 'aa': aa, 'hdr': hdr, 'submits': [rows[j][1] for j in (*aa, i, hdr)]}
        ok = [kind(e) == 'edges', kind(w) == 'weights', kind(b) == 'blend', img(e, 0) == t, img(w, 0) == target(e),
              [img(b, 0), img(b, 1)] == [target(w), t], target(b) == s_in, img(hdr, 0) == t]
        stats['AA, Post 2 and the conversion: programs and identities'][str(all(ok))] += 1
        if not all(ok):
            bad['identities ' + str(ok)] += 1
        stats['one submission for AA, Post 2 and the conversion'][str(len(set(rec['submits'])) == 1)] += 1
        # T: who wrote it before the edges, and between Post 2 and the conversion
        before = follow(touched, e, e, span(t), bounds=bounds)
        stats['T as the edges read it: made by'][kind(before['producer']) if before['producer'] is not None else 'nothing recorded'] += 1
        after = follow(touched, i, i, span(t), bounds=bounds)
        between = [j for j in range(i + 1, hdr) if any(wr for m, s0, e0, wr, rd in touched[j] if m == span(t)[0] and s0 < span(t)[2] and span(t)[1] < e0)]
        overlays = [kind(j) for j in between]
        stats['writers of T between Post 2 and the conversion (S26..S28)'][', '.join(overlays) or 'none'] += 1
        stats['commands between Post 2 and the conversion'][', '.join(rows[j][3] for j in range(i + 1, hdr))] += 1
        stats['T after Post 2: read by'][', '.join(sorted({kind(j) for j in after['readers']})) or 'nobody'] += 1
        stats['T after Post 2: next written by'][kind(after['next_writer']) if after['next_writer'] is not None else 'none to the end'] += 1
        if after['next_writer'] is not None and kind(after['next_writer']) != 'post 1' and after['next_writer'] < hdr:
            bad['T written between Post 2 and the conversion'] += 1
        # S and the AA scratch images
        for name, j, image, reader in (('S', b, target(b), 'post 2'), ('edges', e, target(e), 'weights'), ('weights', w, target(w), 'blend')):
            f = follow(touched, j, j, span(image), bounds=bounds)
            rd = sorted({kind(x) for x in f['readers']})
            stats[f'{name}: read by'][', '.join(rd) or 'nobody'] += 1
            stats[f'{name}: next written by'][kind(f['next_writer']) if f['next_writer'] is not None else 'none to the end'] += 1
            stats[f'{name}: made before by'][kind(f['producer']) if f['producer'] is not None else 'nothing recorded'] += 1
            if rd and rd != [reader]:
                bad[f'{name} read by {rd}'] += 1
        # the display image
        d = target(hdr)
        f = follow(touched, hdr, hdr, span(d), bounds=bounds) if str(d) in memory else None
        if f is None:
            stats['display image'][f'no memory in the capture (image {d})'] += 1
        else:
            stats['display image: made before by'][kind(f['producer']) if f['producer'] is not None else 'nothing recorded'] += 1
            readers = [(kind(x), rows[x][1] - rows[hdr][1]) for x in f['readers']]
            stats['display image: read by (submissions later)'][', '.join(f'{k} (+{n})' for k, n in readers) or 'nobody'] += 1
            stats['display image: next written by'][kind(f['next_writer']) if f['next_writer'] is not None else 'none to the end'] += 1
            if any(n == 0 for _, n in readers):
                bad['display read in the conversion\'s own submission'] += 1
            for x in f['readers']:
                if rows[x][3] == 'Draw':
                    stats['presenter draw: target image format'][images.get(target(x), {}).get('format', '?')] += 1
        stats['display image: format, flags, usage'][json.dumps({k: images.get(d, {}).get(k) for k in ('format', 'flags', 'usage', 'extent')})] += 1
        stats['T image: format, mips, usage'][json.dumps({k: images.get(t, {}).get(k) for k in ('format', 'mips', 'usage')})] += 1
        stats['S image: format'][images.get(target(b), {}).get('format', '?')] += 1
        stats['edges, weights image formats'][f"{images.get(target(e), {}).get('format')}, {images.get(target(w), {}).get('format')}"] += 1
        # state at each draw
        for name, j in (('edges', e), ('weights', w), ('blend', b), ('conversion', hdr)):
            st = dyn.get(rows[j][2], {})
            att = [views.get(v, {}).get('format', '?') for v in st.get('attachments', [])]
            stats[f'{name}: viewport, scissor, attachment view format, load'][json.dumps([st.get('viewport'), st.get('scissor'), att, rows[j][4]['targets'][0][1]])] += 1
        found.append(rec)
    require(found, 'no Post 2 with its AA and conversion in the capture')
    # the verdict rules a native display stage stands on (only where the capture has the commands; ends and gaps are no evidence)
    def only(key, allowed):
        for v, n in stats.get(key, {}).items():
            if v not in allowed:
                bad[f'{key}: {v}'] += n
    only('AA, Post 2 and the conversion: programs and identities', {'True'})
    only('T as the edges read it: made by', {'post 1', 'post 2', 'nothing recorded'})
    only('writers of T between Post 2 and the conversion (S26..S28)', {'none'})
    only('S: read by', {'post 2'})
    only('edges: read by', {'weights'})
    only('weights: read by', {'blend'})
    (out / 'display-lifetime.json').write_text(json.dumps({'intervals': found, 'stats': {k: dict(v) for k, v in stats.items()}}, indent=1))
    for k, c in sorted(stats.items()):
        print(k)
        for v, n in sorted(c.items(), key=lambda x: -x[1]):
            print('   ', v, f'({n})')
    for k, n in bad.items():
        print('FAIL', k, f'({n})')
    require(not bad, 'a display stage resource with another producer, reader, writer or identity than the stage declares')
    print(f'PASS display lifetimes: {len(found)} intervals with the AA trio, Post 2 and the conversion; T, S, the edges, the weights and the display '
          'image as declared')


if __name__ == '__main__':
    main(Path(sys.argv[1]), Path(sys.argv[2]), Path(sys.argv[3]))
