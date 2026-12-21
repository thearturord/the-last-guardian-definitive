# SPDX-License-Identifier: GPL-2.0-or-later
"""Attribute particle crossovers on the host clock. No GPU clock mapping required.

Use critical_capture with TLG_PARTICLE_CROSSOVER=01 or 10, TLG_FRAME_DETAIL=0.
Timing-only analysis. An optional frame_path report supplies a separate partition
by kernel queue occupancy. Never add those bins to the render-thread intervals.
"""
import argparse
import json
from pathlib import Path
from statistics import mean
import first_batch
from frame_gaps import timeline, require, overlap
import particle_windows
import preflip


def windows(data):
    require(data['pair'] in ('01','10'),'bad pair')
    previous = 0
    for letter,arm in zip('ab',data['pair']):
        a,b = (data['snapshots'][letter+i] for i in '01')
        require(previous < a['start'] <= a['end'] < b['start'] <= b['end'],'bad counter order')
        stats = particle_windows.check(a,b,int(arm))
        yield int(arm),a['end']/1e6,b['start']/1e6,stats
        previous = b['end']


def phases(a,b,kick,reply,done,hold):
    require(a<kick<=reply<=b and a<=done<=b,'ambiguous handoff')
    start,end = hold if hold else (b,b)
    require(reply<=start<=end<=b,'submit wait outside tail')
    return dict(period=b-a, to_kick=kick-a, to_reply=reply-kick,
                tail=start-reply+b-end, hold=end-start,
                completion=done-a, completion_to_flip=b-done)


def average(rows):
    require(len(rows)>=20,'short timing window')
    return dict(n=len(rows),**{k:mean(r.get(k,0) for r in rows) for k in set().union(*rows)})


def host(events,lo,hi):
    tid, = set(events['render'])
    flips = sorted(t for t,_,_ in events[3] if lo<t<hi)
    intervals = [(l,r,r,tid,None,None) for l,r in zip(flips,flips[1:])]
    hands = []
    preflip.handoffs(events,intervals,points_out=hands,graphics_only=True)
    workers = [(l,r,t) for l,r,t,label in events['workers'] if label.endswith(' Task:SceneDraw')]
    rows = []
    for (a,b,*_),h in zip(intervals,hands,strict=True):
        kick, = [t for t,q,_ in events[29] if a<t<=b and q==2]
        reply = h['reply']
        done, = [t for t,h in events['submit_done'] if a<t<=b]
        holds = [(l,r) for l,r,k in events['wait',tid] if k=='0x800c4e27f' and a<r<=b]
        require(len(holds)<=1,'multiple holds')
        row = phases(a,b,kick,reply,done,holds[0] if holds else None)
        scene = [(l,r) for l,r,k in events['wait',tid] if k=='0x800c546e9' and a<r<=b]
        l,r,_ = preflip.single_job(workers,h['SceneDraw'],h['ComputeFrame'])
        row.update(scene=overlap(kick,reply,scene),blocked=int(bool(holds)),
                   waiting_for_draw=overlap(l,r,scene),
                   waiting_before_draw=overlap(kick,max(l,kick),scene),
                   waiting_after_draw=overlap(max(kick,r),reply,scene))
        require(abs(row['scene'] - row['waiting_for_draw'] - row['waiting_before_draw']
                    - row['waiting_after_draw'])<.001,'unbalanced request')
        row.update(collect=h['collect_end']-a,
                   after_collect=h['SceneCull']-h['collect_end'],
                   cull=h['SceneDraw']-h['SceneCull'],
                   prepare=h['post']-h['SceneDraw'],
                   handover=reply-h['post'],scene_late=int(h['post']>kick))
        rows.append(row)
    return average(rows)


def graphics(report,lo,hi):
    rows = []
    for f in report['frames']:
        if not (lo<f['time'] and f['time']+f['span']<hi):
            continue
        row = dict(f['bins'])
        require(abs(sum(row.values())-f['span'])<.0001,'unbalanced bins')
        row.update(period=f['span'],stream=f['metrics']['main'],
                   flip=f['points']['flip'],query_done=f['points']['queryFence'])
        rows.append(row)
    return average(rows)


def analyze(folder,profile,report=None):
    first_batch.read(folder,0,True)
    data = json.loads((folder/'crossover.json').read_text())
    path = profile/'log'/('timeline_'+folder.name+'.bin')
    require(json.loads(path.with_suffix('.json').read_text())['lost_events']==0,'lost events')
    _,_,events = timeline(path)
    sha = (folder/'lib.sha256').read_text().split()[0]
    if report:
        require(report['summary']['name']==folder.name and report['summary']['library']==sha,
                'wrong report')
    result = dict(name=folder.name,library=sha,order=data['pair'],modes={})
    for arm,l,r,s in windows(data):
        row = dict(host=host(events,l,r), ms_pair=s['draw_ns']*2/s['layers']/1e6,
                   draws=s['draws']*2/s['layers'],us_draw=s['draw_ns']/s['draws']/1000,
                   layers=s['layers'])
        if report:
            row['graphics'] = graphics(report,l,r)
        result['modes'][str(arm)] = row
    return result


if __name__=='__main__':
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('folder',type=Path)
    p.add_argument('profile',type=Path)
    p.add_argument('--report',type=Path)
    args = p.parse_args()
    print(json.dumps(analyze(args.folder,args.profile,
                             json.loads(args.report.read_text()) if args.report else None),indent=2))
