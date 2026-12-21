# SPDX-License-Identifier: GPL-2.0-or-later
"""Three fixed M5 windows per launch. Select a mode only between samples.

Use pace.py with M5_THROUGHPUT=b, TLG_IGPU=low, TLG_IGPU_PARTICLE_TRIAL=1
and TLG_PARTICLE_WINDOWS=<three digits>. A digit is a bit mask, 1 for
private-stage fusion and 2 for immutable planning. Never use with legacy flags.
"""
import argparse
import json
from pathlib import Path
from statistics import mean
import time

import first_batch
import parallel
from seal import require


def sequence(text):
    require(len(text)==3 and all(c in '0123' for c in text),'invalid particle windows')
    return list(map(int,text))


def select(get, arm):
    # Wait for the requested mode to pass through both publication and
    # consumption before taking the first counter. Never time a cold switch.
    at = get('m4_s21?arm='+str(arm))
    require(at and at.get('trial') and at['arm']==arm,'trial disabled')
    until = time.monotonic()+1.5
    while time.monotonic()<until:
        time.sleep(.075)
        now = get('m4_s21')
        require(now and now['arm']==arm,'lost selection')
        if now['arms'][arm]-at['arms'][arm]>=6:
            return
    raise ValueError('no settled particle layers')


def check(start,end,arm):
    a,b = start['particles'],end['particles']
    for snap in (a,b):
        require(snap['mode']==3 and snap['trial'] and snap['arm']==arm,'wrong renderer')
        require(len(snap['arms'])==4,'missing layer receipts')
        for layer in ('full','reduced','chain','chain_low'):
            require(not any(snap[layer][k] for k in ('wrong','split','blind')),'bad layer')
    for s in (start,end):
        require(not s['lane']['queue_made'],'extra queue')

    def diff(key,layer=None):
        d = (b[layer][key]-a[layer][key]) if layer else b[key]-a[key]
        require(d>=0,'counter reset')
        return d

    layers = ('full','reduced')
    def both(key):
        return sum(diff(key,l) for l in layers)
    counts = [y-x for x,y in zip(a['arms'],b['arms'])]
    n = both('taken')
    require(n>=50 and all(diff('taken',l)>0 for l in layers),'missing layer')
    require(not any(c for i,c in enumerate(counts) if i!=arm) and abs(counts[arm]-n)<=1,
            'mixed particle windows')
    require(not both('fallbacks') and not both('discarded'),'particle fallback')
    require(all(abs(diff('taken',l)-diff('offered',l))<=1 for l in layers),'unpaired layers')
    for bit,counter in [(1,'fused'),(2,'resolved')]:
        require(abs(diff(counter)-n)<=1 if arm&bit else not diff(counter),'wrong '+counter)
    pubs = diff('published')
    require(pubs and diff('attempted')==pubs and not diff('rows'),'publication')
    require((diff('queued')>0)==bool(arm&2),'wrong planner')
    require(both('draws') and both('gpu'),'no GPU work')
    return dict(arm=arm,layers=n,draws=both('draws'),draw_ns=both('cpu_ns'),
                published=pubs,publish_ns=diff('publish_ns'),fused=diff('fused'),
                queued=diff('queued'),resolved=diff('resolved'),ready=diff('ready'),
                gpu_ns=both('gpu_ns'),gpu=both('gpu'))


def read(path):
    windows,_ = first_batch.read(path,0,False)
    data = json.loads((path/'throughput.json').read_text())
    require(data['arm']=='b' and 'failed' not in data,'wrong experiment')
    arms = sequence(data['particle_windows'])
    rows = []
    for i,arm in enumerate(arms):
        stats = check(data['start'+str(i)],data['end'+str(i)],arm)
        rows.append(dict(name=path.name,index=i,**stats,window=windows[i]))
    return rows


def summary(rows):
    perf = parallel.summary([r['window'] for r in rows])
    def total(k):
        return sum(r[k] for r in rows)
    return dict(**perf,windows=len(rows),layers=total('layers'),draws=total('draws'),
                us_per_draw=total('draw_ns')/total('draws')/1000,
                ms_per_pair=total('draw_ns')*2/total('layers')/1e6,
                ms_gpu_pair=total('gpu_ns')*2/total('gpu')/1e6,
                us_publish=total('publish_ns')/total('published')/1000,
                queued=total('queued'),resolved=total('resolved'),ready=total('ready'),
                fused=total('fused'))


def contrasts(windows):
    # Every triplet has one comparison for each bit holding the other fixed.
    # Require four distinct triplets and counterbalance the window positions.
    runs = {}
    for w in windows:
        run = runs.setdefault(w['run'], {})
        require(w['arm'] not in run,'repeated arm')
        run[w['arm']] = w
    require(len(runs)==4 and len(windows)==12,'need four complete runs')
    for i in range(3):
        require(sorted(w['arm'] for w in windows if w['index']==i)==[0,1,2,3],
                'position imbalance')
    keys = ('fps','median_ms','p95_ms','cpu_ms','gfx_ms','ms_per_pair','us_per_draw',
            'us_publish','clock_mhz','other_cpu_ms')
    def deltas(pairs):
        rows = []
        for a,b in pairs:
            matches = [r for r in runs.values() if a in r and b in r]
            require(len(matches)==2,'pair imbalance')
            for r in matches:
                rows.append(dict(run=r[a]['run'],before=a,after=b,
                                 **{k:r[b][k]-r[a][k] for k in keys}))
        return dict(pairs=rows,mean={k:mean(r[k] for r in rows) for k in keys})
    return dict(fusion=deltas([(0,1),(2,3)]),planning=deltas([(0,2),(1,3)]),
                both=deltas([(0,3)]))


def report(paths):
    require(len(set(p.resolve() for p in paths))==len(paths),'duplicate run')
    require(len({(p/'lib.sha256').read_text().split()[0] for p in paths})==1,'different builds')
    rows = [r for p in paths for r in read(p)]
    return dict(windows=[dict(run=r['name'],index=r['index'],arm=r['arm'],**summary([r]))
                         for r in rows],
                pooled={a:summary([r for r in rows if r['arm']==a]) for a in sorted({r['arm'] for r in rows})})


if __name__=='__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('paths',type=Path,nargs='+')
    parser.add_argument('--balanced',action='store_true',help='check four runs, e.g. 012 130 203 321')
    args = parser.parse_args()
    result = report(args.paths)
    if args.balanced:
        result['contrasts'] = contrasts(result['windows'])
    print(json.dumps(result,indent=2,allow_nan=False))
