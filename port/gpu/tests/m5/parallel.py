# SPDX-License-Identifier: GPL-2.0-or-later
"""Measure deferred flip, shorter graphics batches or extra recorders with the same independent release and native passes in both arms."""
import argparse
import json
from pathlib import Path
import compare_pace
import judge
import seal
from seal import require


def check(data, active, split=False, workers=False):
    first,last=data['before'],data['after']
    seal.counters(first['seal'],last['seal'],'1')
    seal.check_pace(data,'1')
    for s in (first,last):
        if workers or 'workers' in s:
            require(s['workers']==(4 if workers and active else 2),'wrong recorder count')
        require(not s['ahead']['level'] and s['display']['enabled'],'mixed schedule')
        require(not any(s['display'][k] for k in ('wrong_buffer','unavailable','skipped','replaced')),
                'display failure')
    for k in ('published','acquired','frame_submitted','sample_completed','fence_completed'):
        require(last['display'][k]>first['display'][k],'missing display receipt')
    rows=data['windows']
    for w in rows:
        t=w['turn']
        require(not any(w['ahead_levels']) and w['gfx_ms']>0,'missing or mixed graphics')
        require(min(t.values())>=0 and abs(t['asked']-t['done'])<=1,'incomplete flips')
        if split or workers:
            require(w['splits']>=0 and not any(t.values()),'mixed cut experiment')
            cuts=w['splits']/w['seal']['sent']
            require(cuts>=2 if split and active else cuts<=1,'wrong split rate')
        elif active:
            # Flip and release deltas share a published stats interval. Frame durations are fetched separately.
            require(t['asked']==t['done']==w['seal']['sent'] and not t['at_once'],
                    'inactive or partial flip switch')
        else:
            require(not any(t.values()),'mixed baseline')
    if split or workers:
        require(sum(w['splits'] for w in rows)<=last['splits']-first['splits'],'split counter reset')
    for k in ('asked','done','waited_us'):
        require(sum(w['turn'][k] for w in rows)<=last['turn'][k]-first['turn'][k],
                'window counters exceed launch')
    return rows


def summary(rows):
    out=compare_pace.stats(rows)
    for k in ('gfx_ms','gpu_busy','cpu_ms','other_cpu_ms'):
        out[k]=sum(w[k]*w['count'] for w in rows)/out['frames']
    out['gfx_pct']=100*sum(w['gfx_ms']*w['count'] for w in rows)/sum(sum(w['ms']) for w in rows)
    out['turn']={k:sum(w['turn'][k] for w in rows) for k in rows[0]['turn']}
    if 'splits' in rows[0]:
        out['splits_per_release']=sum(w['splits'] for w in rows)/sum(w['seal']['sent'] for w in rows)
    return out


def compare(paths,split=False,workers=False):
    require(len(paths)==4 and len(set(p.resolve() for p in paths))==4,'need four distinct runs')
    builds=set()
    runs=[]
    for p,active in zip(paths,(False,True,True,False)):
        judge.report(p,'native')
        builds.add((p/'lib.sha256').read_text().split()[0])
        runs.append(check(json.loads((p/'pace.json').read_text()),active,split,workers))
    require(len(builds)==1,'mixed builds')
    return dict(build=builds.pop(),names=[p.name for p in paths],runs=list(map(summary,runs)),
                experiment='workers' if workers else 'split' if split else 'deferred',
                baseline=summary(runs[0]+runs[3]),trial=summary(runs[1]+runs[2]))


if __name__=='__main__':
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('paths',nargs=4,type=Path)
    modes=parser.add_mutually_exclusive_group()
    modes.add_argument('--split',action='store_true')
    modes.add_argument('--workers',action='store_true')
    args=parser.parse_args()
    print(json.dumps(compare(args.paths,args.split,args.workers),indent=2))
