# SPDX-License-Identifier: GPL-2.0-or-later
"""Check L3 takeover, separately from image agreement or FPS."""
import json
import math
from pathlib import Path
import sys
from private_lighting import review


def require(condition, why):
    if not condition:
        raise ValueError(why)


def trial(lines):
    evidence = review(lines)
    require(evidence['status'] == 'PASS' and evidence['ordinary'] == 24
            and evidence['controls'] == 8, 'incomplete private reference')
    frames = [dict(p.split('=', 1) for p in line.split()[1:])
              for line in lines if line.startswith('light-check serial=')]
    require({int(f['serial']) for f in frames} == set(range(1, 33)), 'missing serial')
    selected = [f for f in frames if f['camera'] == '1' and f['producers'] == '7']
    require(len({int(f['atlas']) for f in selected}) == len(selected)
            and all(int(f['atlas']) > 0 for f in selected), 'reused or absent atlas')
    for f in frames:
        require(int(f['control']) == int(int(f['serial']) % 4 == 0), 'wrong control schedule')
    ordinary = [int(f['serial']) for f in selected if f['control'] == '0']
    controls = [int(f['serial']) for f in selected if f['control'] == '1']
    require(len(selected) >= 8 and ordinary and controls, 'no fully native comparison or control')
    return dict(raw=evidence, ordinary=ordinary, controls=controls)


def depth_copy(mode, start, end, samples):
    counts = {k:end[k]-start[k] for k in ('native','game','invalid','matched','recorded','submitted')}
    native = mode in ('own','late')
    active, other = ('native','game') if native else ('game','native')
    n=counts[active]
    require(n>=5 and abs(samples-n)<=3 and counts[other]==counts['invalid']==0,
            'lost, mixed or invalid camera copy')
    if native:
        require(all(counts[k]>=5 and abs(counts[k]-n)<=3 for k in ('matched','recorded','submitted')),
                'camera copy unproven')
        require(end['last']>start['last'] and end['completed']>=start['last']
                and end['completed']>start['completed'], 'camera timeline did not advance')
    else:
        require(not counts['matched'] and not counts['recorded'] and not counts['submitted'],
                'unexpected native camera copy')
    return counts


def camera_clears(mode, before, after, samples):
    names=('depth_stencil','velocity','surface2','surface3')
    require(len(before)==len(after)==len(names),'missing camera clear')
    result={}
    for name,a,b in zip(names,before,after):
        d={k:b[k]-a[k] for k in ('native','game','recorded','submitted','refused')}
        native=mode=='own'
        n=d['native' if native else 'game']
        require(n>=5 and abs(samples-n)<=3 and not d['refused']
                and not d['game' if native else 'native'], 'wrong camera clear route '+name)
        if native:
            require(all(d[k]>=5 and abs(d[k]-n)<=3 for k in ('recorded','submitted'))
                    and b['last']>a['last'] and b['completed']>=a['last']
                    and b['completed']>a['completed'], 'unproven camera clear '+name)
        else:
            require(not d['recorded'] and not d['submitted'], 'duplicate camera clear '+name)
        result[name]=d
    return result


def clears_drained(final):
    require(len(final)==4 and all(s['native']==s['recorded']==s['submitted']>0
                and s['completed']>=s['last']>0 for s in final),'unfinished camera clears')


def forward_comparison(end):
    keys=('equal','changed','control','wrong','failed','issued','recorded')
    counts={k:end[k] for k in keys}
    require(end['mode'] in (1,2) and end['equal']>=12 and
            5<=end['control']==end['changed']<=end['equal']
            and end['wrong']==end['failed']==0, 'unproven S6 extra draws')
    require(end['mode']==2 or end['issued']==end['recorded']==0,'check replaced a pass')
    return counts


def forward_depth(w, samples):
    """S6 has its own CPU and stream counters independent of the early copy."""
    a, b = (s['forward_depth'] for s in w['geometry'])
    mode = w['mode']
    require(a['mode']==b['mode']==2, 'S6 extra draws not enabled for replacement')
    for s in (a, b):
        forward_comparison(s)
    counts = {k:b[k]-a[k] for k in ('issued','recorded','early','late','refused')}
    active = dict(game=(),own=('issued','recorded'),early=('early',),late=('late',))[mode]
    for key,n in counts.items():
        if key in active:
            require(n>=5 and abs(samples-n)<=3, 'missing S6 '+key)
        else:
            require(n==0, 'unexpected S6 '+key)
    if mode=='own':
        require(b['last']>a['last'] and b['completed']>=a['last']
                and b['completed']>a['completed'], 'S6 timeline stalled')
    return counts


def forward_drained(end):
    require(end['issued']==end['recorded']>0 and end['completed']>=end['last']>0
            and not end['failed'] and not end['wrong'], 'unfinished S6 extra draws')


def drained(camera):
    # The final original-path interval issues no more native copies. Unlike
    # per-window deltas, these totals cannot hide work still on the CPU or GPU.
    require(camera['invalid']==0 and camera['matched']>0 and
            camera['native']==camera['recorded']==camera['submitted']>0 and
            camera['completed']>=camera['last']>0, 'unfinished camera copy')


def window(w, check=True):
    mode = w['mode']
    path = dict(game='game', own='native', early='recovery', late='recovery')[mode]
    a, b = w['before'], w['after']
    require(a['mode'] == b['mode'] == mode, 'wrong arm')
    require(a['refused'] == b['refused'], 'refusal in window')
    for p in ('shadow', 'second', 'geometry'):
        d = w['passes'][p]
        require(d['live'] and d['ours_gpu'] >= 5 and d['ours'] >= 5
                and d['game'] == d['game_gpu'] == 0, 'producer fallback or no work')
    for p in ('game', 'native', 'recovery'):
        diff = {k: b[p][k]-a[p][k] for k in ('gpu', 'dispatches', 'ns')}
        require(w[p] == diff, 'counter transcription')
        if p != path:
            require(not any(diff.values()), 'mixed lighting')
    r = w[path]
    n = r['gpu']
    # Asynchronous timer answers can cross the polling boundary. Each
    # successful answer spans all three commands. Reject an unbounded gap.
    require(n >= 5 and r['ns'] > 0 and r['dispatches'] >= 15 and
            abs(r['dispatches'] - 3*n) <= 9, 'GPU and CPU counts disagree')
    if mode in ('early', 'late'):
        require(b[mode] - a[mode] >= 5, 'fault not exercised')
    if check:
        q = w['query']
        require(q['closed'] and q['matches'] and not q['unknown'] and q['delivery']['checked']
                and not q['errors'], 'query delivery unproven')
    row = dict(mode=mode, samples=n, us=r['ns']/n/1000)
    if 'camera_depth' in a or 'camera_depth' in b:
        row['depth']=depth_copy(mode,a['camera_depth'],b['camera_depth'],n)
    if 'mask' in a or 'mask' in b or 'graph_ok' in w:
        mask = {k: v-a['mask'][k] for k,v in b['mask'].items()}
        require(not b['mask']['wrong'] and not mask['refused'], 'mask refusal or mismatch')
        if check:
            require(b['mask']['checks']==32, 'private mask check incomplete')
        m = 'native' if path=='native' else 'game'
        other = 'game' if m=='native' else 'native'
        count = mask[m+'_gpu']
        require(count>=5 and mask[m]>=5 and abs(count-mask[m])<=3 and mask[m+'_ns']>0
                and not (mask[other] or mask[other+'_gpu'] or mask[other+'_ns']), 'mixed or absent mask')
        if path=='recovery':
            require(mask[mode]>=5, 'mask fault not exercised')
            fault='tile_'+mode
            require(b[fault]-a[fault]>=5, 'tile fault not exercised')
        row['mask_us']=mask[m+'_ns']/count/1000
        for p in ('game','native','recovery'):
            d={k:b['tiles'][p][k]-a['tiles'][p][k] for k in ('gpu','ns','dispatches')}
            if p==path:
                require(d['gpu']>=5 and d['dispatches']>=15 and d['ns']>0 and
                        abs(3*d['gpu']-d['dispatches'])<=9, 'missing tile work')
                row['tile_us']=d['ns']/d['gpu']/1000
            else:
                require(not any(d.values()), 'mixed tiles')
        start, end = [entry['bypass'] for entry in w['geometry']]
        exits=end['native_exits']-start['native_exits']
        require(exits>=5 and abs(exits-w['passes']['geometry']['ours'])<=3 and
                end['exit_refusals']==start['exit_refusals'], 'geometry exit missing')
        row['total_us']=row['us']+row['mask_us']+row['tile_us']
    return row


def await_reports(snapshot, mode, read, sleep):
    """Wait only for timers for commands already counted at the switch.
    Never retry a measured window or wait for a clean run of frames.
    """
    path = dict(game='game', own='native', early='recovery', late='recovery')[mode]
    targets = {p: (snapshot[p]['dispatches'] + 2)//3
               for p in ('native','game','recovery') if p != path}
    state = snapshot
    for attempt in range(9):
        require(state['mode'] == mode, 'mode changed during settle')
        if all(state[p]['gpu'] >= n for p, n in targets.items()):
            return dict(targets=targets, polls=attempt)
        if attempt < 8:
            sleep(.05)
            state = read()
    raise ValueError('prior GPU results incomplete')


def timer_only(w):
    # A pass generates at most one GPU result per three commands. The
    # counters are polled asynchronously. Never turn this into a pass.
    out = {}
    for path in ('native', 'game', 'recovery'):
        a, b = w['before'][path], w['after'][path]
        reported = b['gpu'] - a['gpu']
        if (b['dispatches'] == a['dispatches'] and a['dispatches'] % 3 == 0
                and 0 < reported <= a['dispatches']//3 - a['gpu']
                and b['ns'] > a['ns']):
            out[path] = reported
    return out


def paired(windows, rows, order):
    # Freeze pairs before excluding windows. A missing interval must not
    # cause a later one to move up and stand in for it.
    good = {w['index'] for w in rows}
    pairs = []
    require(len(windows) <= len(order), 'unexpected timing window')
    for i, w in enumerate(windows):
        require((order[i], w['mode']) in {('a','own'), ('g','game')}, 'wrong timing order')
        ms = w['ms']
        require(len(ms) == w['n'] >= 6 and all(math.isfinite(x) and x > 0 for x in ms),
                'invalid frame intervals')
        if i%2 and {i-1, i} <= good:
            require(order[i-1] != order[i], 'same arm twice')
            pairs.append([i-1, i])
    return pairs


def inspect(root, camera=False, forward=False, comparison=False, clears=False):
    camera = camera or forward or comparison or clears
    data = json.loads((root/'lighting.json').read_text())
    lines = (root/(root.name+'.log')).read_text(errors='replace').splitlines()
    require('error' not in data, str(data.get('error')))
    require(not any(s in line for s in ('VUID-', 'Fault: exception', 'DeviceLost',
                                         'device lost', 'GPU reset', 'Assertion failed')
                    for line in lines), 'launch fault')
    bench = bool(data['bench'])
    pictures = None if bench else trial(lines)
    rows, refused, delayed = [], [], {}
    for i, w in enumerate(data['windows']):
        if camera:
            require(all('camera_depth' in w[k] and 'mask' in w[k] for k in ('before','after')),
                    'missing camera depth report')
        try:
            row = dict(index=i, **window(w, not bench))
            if forward:
                row['forward_depth'] = forward_depth(w,row['samples'])
            if clears:
                row['clears']=camera_clears(w['mode'], w['before']['camera_clears'],
                                            w['after']['camera_clears'],row['samples'])
            rows.append(row)
        except ValueError as exc:
            refused.append([i, str(exc)])
            old = timer_only(w)
            if old:
                delayed[i] = old
    modes = [w['mode'] for w in rows]
    pairs = paired(data['windows'], rows, data['bench']) if bench else []
    if bench:
        ok = bool(pairs)
    else:
        ok = (not refused and modes == ['game', 'own', 'early', 'late', 'own', 'game'])
        if ok and (camera or any('depth' in row for row in rows)):
            require(all('depth' in row for row in rows), 'incomplete camera evidence')
            drained(data['windows'][-1]['after']['camera_depth'])
            if forward:
                forward_drained(data['windows'][-1]['geometry'][1]['forward_depth'])
            if clears:
                clears_drained(data['windows'][-1]['after']['camera_clears'])
    result=dict(status='PASS' if ok else 'OPEN', pictures=pictures,
                windows=rows, excluded=refused, timer_only=delayed, pairs=pairs)
    if comparison or forward:
        end=data['windows'][-1]['geometry'][1]['forward_depth']
        result['forward_comparison']=forward_comparison(end)
        result['forward_replacement']='PASS' if forward and ok else 'OPEN'
    return result


if __name__ == '__main__':
    try:
        verdict = inspect(Path(sys.argv[1]), '--camera-depth' in sys.argv[2:],
                          '--forward-depth' in sys.argv[2:], '--forward-check' in sys.argv[2:],
                          '--camera-clears' in sys.argv[2:])
    except (OSError, KeyError, ValueError, TypeError, IndexError) as exc:
        verdict = dict(status='FAIL', reason=str(exc))
    print(json.dumps(verdict))
    sys.exit(0 if verdict['status']=='PASS' else 1)
