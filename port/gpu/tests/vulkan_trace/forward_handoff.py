# SPDX-License-Identifier: GPL-2.0-or-later
"""Judge M4 sorted forward ownership. Optional two timing runs change only
the sorted list, keeping lighting, camera clears and S6 native in both arms.
"""
import json
import math
from pathlib import Path
from statistics import mean, median
import sys

from lighting_handoff import (require, inspect, window, forward_depth, camera_clears)


def counters(w, native, leading=False):
    a, b = [item['leading_colour' if leading else 'forward_colour'] for item in w['geometry']]
    require(5 <= a['visible'] <= a['checks'] and a['checks'] >= 12, 'no pre-handoff proof')
    require(a['checks'] == b['checks'] and not b['wrong'], 'mixed check or mismatch')
    require(a['refused'] == b['refused'], 'unexpected refusal')
    d = {key: b[key]-a[key] for key in ('issued', 'recorded', 'game', 'early', 'late')}
    for k in ('early', 'late'):
        require(d[k] >= 5 if w['mode']==k else d[k]==0, 'fault route '+k)
    active = 'native' if native else 'game'
    other = 'game' if native else 'native'
    require(d['game']==0 if native else d['issued']==d['recorded']==0, 'both paths ran')
    n = d['issued'] if native else d['game']
    require(n >= 5 and abs(d['recorded']-d['issued']) <= 2, 'missing forward work')
    if leading:
        require(a['fallback']==b['fallback'], 'leading draw fallback')
        require(a['reservations']>=2*a['checks'], 'unchecked leading flat fields')
        require(a['materials']>0, 'missing binding audit')
        require(abs((b['draws']-a['draws'])-15*d['recorded'])<=15, 'incomplete leading draws')
        if native:
            require(b['reservations']-a['reservations']==2*n, 'wrong reservation count')
    if native:
        require(b['last'] > a['last'] and b['last'] > 0, 'missing submission')
    for backend in ('gpu', 'cpu'):
        key = active+'_'+backend
        require(b[other+'_'+backend] == a[other+'_'+backend], 'mixed '+backend)
        count = b[key]['n']-a[key]['n']
        ns = b[key]['ns']-a[key]['ns']
        require(count >= 5 and abs(count-n)<=3 and ns>0, 'missing '+key)
        d[backend+'_us'] = ns / count / 1000
    return d


def read(directory, bench, leading=False):
    state = json.loads((directory/'lighting.json').read_text())
    require('error' not in state and bool(state['bench']) == bench, 'wrong run or driver error')
    settings = dict(x.split() for x in (directory/'switches.txt').read_text().splitlines()[1:])
    for name in ('GBUFFER_OWN','GBUFFER_VARIANTS','SHADOW_OWN','LIGHT_OWN','LIGHT_EXIT',
                 'LIGHT_GRAPH','LIGHT_PUBLISH','CAMERA_DEPTH','CAMERA_CLEARS','FORWARD_DEPTH','FORWARD_COLOUR'):
        require(settings[name]=='1', 'disabled '+name)
    require(settings['RESOLUTION']=='320x180' and settings['SHADOW_LIGHTS']=='2', 'different scene settings')
    require(settings['LIGHT_CHECK']==settings['QUERY_TRACE']==('unset' if bench else '1'), 'instrumentation')
    log = (directory/(directory.name+'.log')).read_text(errors='replace')
    require(not any(x in log for x in ('VUID-', 'Fault: exception', 'DeviceLost', 'GPU reset',
                                        'Assertion failed', 'device lost')), 'driver fault')
    require('sorted_colour PASS' in (directory/'replayed.txt').read_text(), 'missing S16 offline test')
    if leading:
        require(settings['FORWARD_LEADING']=='1', 'leading switch')
        require('leading_colour PASS' in (directory/'replayed.txt').read_text(), 'missing leading replay')
    return state


def judge(check, runs, leading=False):
    required = inspect(check, forward=True, clears=True)
    require(required['status']=='PASS', 'upstream checks failed '+str(required['excluded']))
    windows = read(check, False, leading)['windows']
    proof = [dict(mode=w['mode'], **counters(w,w['mode']=='own',leading)) for w in windows]
    final = windows[-1]['geometry'][-1]
    end = final['leading_colour' if leading else 'forward_colour']
    if leading:
        require(end['draws']==15*end['recorded'], 'partial first list')
        for w in windows:
            counters(w,w['mode']=='own')
    require(end['issued']==end['recorded'] and final['forward_depth']['completed']>=end['last']>0,
            'forward submissions outstanding')
    result = dict(status='PASS', checks=end['checks'], controls=end['visible'], windows=proof)
    if not runs:
        return result
    require(len({check,*runs})==3 and len(runs)==2, 'need two different timing launches')
    pairs, exclusions, orders = [], [], []
    for root in runs:
        for name in ('lib.sha256','replayed.txt'):
            require((root/name).read_bytes()==(check/name).read_bytes(), 'different build or replay')
        data = read(root,True,leading)
        arms = data['bench']
        orders.append(arms)
        accepted = {}
        for i,w in enumerate(data['windows']):
            arm=w['leading_arm' if leading else 'sorted_arm']
            require(w['mode']=='own' and arms[i]==arm and arm in 'ag', 'wrong timing arm')
            try:
                samples=window(w,False)['samples']
                forward_depth(w,samples)
                camera_clears('own',w['before']['camera_clears'],w['after']['camera_clears'],samples)
                for g in w['geometry']:
                    require(g['bypass']['parts']==(3 if arm=='a' else (19 if leading else 11)), 'wrong bypass')
                if leading:
                    counters(w,True)
                c=counters(w,arm=='a',leading)
                require(w['n']==len(w['ms'])>=6 and all(math.isfinite(x) and x>0 for x in w['ms']), 'bad intervals')
            except ValueError as exc:
                exclusions.append([root.name,i,str(exc)])
                continue
            accepted[i]=(arm,w,c)
        for i in range(0,len(data['windows'])-1,2):
            if i in accepted and i+1 in accepted:
                require(arms[i]!=arms[i+1], 'same arm twice')
                pairs.append({arm:(w,c) for arm,w,c in [accepted[i],accepted[i+1]]})
    require(orders[0][0]!=orders[1][0] and pairs, 'no reversed runs or no matched pair')
    result.update(excluded=exclusions, pairs=len(pairs), fps_change=[p['a'][0]['fps']-p['g'][0]['fps'] for p in pairs])
    for arm in 'ga':
        rows=[p[arm] for p in pairs]
        frames=sorted(v for w,_ in rows for v in w['ms'])
        result[arm]=dict(fps=1000/mean(frames), median_ms=median(frames), p95_ms=frames[int(.95*len(frames))],
                         p99_ms=frames[int(.99*len(frames))], **{k:mean(w[k] for w,_ in rows) for k in ('cpu','busy','clk','others')},
                         **{k:mean(c[k] for _,c in rows) for k in ('cpu_us','gpu_us')})
    return result


if __name__=='__main__':
    try:
        leading=sys.argv[1]=='--leading'
        offset=2 if leading else 1
        report=judge(Path(sys.argv[offset]),[Path(p) for p in sys.argv[offset+1:]],leading)
    except (ValueError,TypeError,KeyError,OSError,IndexError) as error:
        print(json.dumps(dict(status='FAIL', reason=str(error))))
        sys.exit(1)
    print(json.dumps(report,indent=2))
