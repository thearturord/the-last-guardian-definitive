# SPDX-License-Identifier: GPL-2.0-or-later
"""Judge an M5 single-prefix trial. Keep timestamp diagnostics separate from pacing."""
import argparse
import json
from pathlib import Path
import statistics
import parallel
import judge
from seal import require


def timings(points):
    # All times in steady nanoseconds. A submit completion marker can lag the
    # actual start of GPU work. Clamp only intersections, never raw samples.
    values={}
    def add(key,ns):
        values.setdefault(key,[]).append(ns/1e6)
    staged=0
    for p in points:
        decision,begin,end,sent,previous,a,b,g,h,n=(p[k] for k in (
            'decision','begin','end','sent','previous','stage0','stage1','gpu0','gpu1','next'))
        require(0<decision<=begin<=end<=sent and 0<previous and 0<g<=h and n>0,'broken timing')
        require((not a and not b) or 0<a<=b,'partial staging')
        first=a or g
        staged+=bool(a)
        add('decision_to_worker',begin-decision)
        add('worker_span',end-begin)
        add('worker_to_submit_notice',sent-end)
        add('decision_to_submit_notice',sent-decision)
        add('decision_to_first_gpu',first-decision)
        add('previous_to_first_gpu',max(0,first-previous))
        add('before_decision',max(0,min(decision,first)-previous))
        add('recording_outside_stamps',max(0,min(end,first)-max(begin,previous)))
        add('after_submit_notice',max(0,first-max(previous,sent)))
        add('staging',b-a)
        add('gpu_first',h-g)
        add('following_gap',max(0,n-h))
        add('both_gaps',max(0,n-h)+max(0,first-previous))
    require(len(points)>=30,'insufficient timing evidence')
    return dict(samples=len(points),staged=staged,
                median_ms={k:statistics.median(v) for k,v in values.items()},
                mean_ms={k:statistics.mean(v) for k,v in values.items()})


def validate(data,weight,timed):
    rows=parallel.check(data,False)
    frames={}
    low=max((p['frame'] for p in data['before']['head']['rows']),default=0)
    for r in [data['before'],*rows,data['after']]:
        x=r['head']
        require(x['weight']==weight and x['timing']==timed,'wrong experiment')
        if not timed:
            require(not x['rows'],'unexpected timing')
        for p in x['rows']:
            if p['frame']<=low: continue
            require(frames.setdefault(p['frame'],p)==p,'conflicting receipt')
    for w in rows:
        wanted=w['seal']['sent'] if weight else 0
        require(w['head']['cuts']-w['head_start']==wanted,'missed or extra first cut')
    return timings(list(frames.values())) if timed else None


def read(path,weight,timed):
    judge.report(path,'native')
    data=json.loads((path/'pace.json').read_text())
    stamps=validate(data,weight,timed)
    return data['windows'],stamps


def report(paths,weight,timed):
    require(len(paths)==1 or (not timed and len(paths)==4 and weight>0),'use one diagnostic or four pace runs')
    require(len(set(p.resolve() for p in paths))==len(paths),'duplicate run')
    require(len({(p/'lib.sha256').read_text().split()[0] for p in paths})==1,'different binaries')
    rows=[]
    for p,w in zip(paths,[weight] if len(paths)==1 else [0,weight,weight,0]):
        intervals,stamps=read(p,w,timed)
        rows.append(intervals)
    result=dict(names=[p.name for p in paths],weight=weight,runs=list(map(parallel.summary,rows)))
    if timed:
        result['diagnostic']=stamps
    if len(paths)==4:
        result.update(baseline=parallel.summary(rows[0]+rows[3]),trial=parallel.summary(rows[1]+rows[2]))
    return result


if __name__=='__main__':
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('paths',nargs='+',type=Path)
    parser.add_argument('--weight',required=True,type=int,choices=[0,16,32,64,96])
    parser.add_argument('--timed',action='store_true')
    a=parser.parse_args()
    print(json.dumps(report(a.paths,a.weight,a.timed),indent=2))
