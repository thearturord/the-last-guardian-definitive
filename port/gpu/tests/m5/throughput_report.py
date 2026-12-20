# SPDX-License-Identifier: GPL-2.0-or-later
"""Use native ownership proofs alongside per-experiment deltas. One result per launch."""
import argparse
import json
from pathlib import Path
import sys
import first_batch
import parallel
from seal import require

sys.path.insert(0,str(Path(__file__).resolve().parents[1]/'m4'))
import particle_report


def delta(s,e,k):
    d=e[k]-s[k]
    require(d>=0,'counter reset '+k)
    return d


def check(s,e,arm):
    q=s['lane']
    z=e['lane']
    n=delta(q,z,'units_of_the_game')
    if 'q' in arm:
        require(z['gate']=='passed' and z['dedicated'] and z['takes_the_games_queries'] and
                n>0 and delta(q,z,'frame_seals')>0 and not z['with_an_image'],'inactive query lane')
    else:
        require(not n and not z['queue_made'],'mixed lane')
    a=s['particles']
    b=e['particles']
    require(a['mode']==b['mode']==(2 if set(arm)&set('xy') else 3),'wrong particle mode')
    for layer in ('full','reduced','chain','chain_low'):
        require(not any(b[layer][k] for k in ('wrong','split','blind')),'failed '+layer)
    fields=('queued','ready','resolved','fused','rows','publish_ns','published')
    d={k:delta(a,b,k) for k in fields}
    for key,flag in [('queued','p'),('resolved','p'),('fused','m'),('rows','r')]:
        require((d[key]>0)==(flag in arm),'unexpected use of '+key)
    for k in ('draws','taken','gpu','gpu_ns','cpu_ns','fallbacks'):
        d[k]=sum(delta(a[name],b[name],k) for name in ('full','reduced'))
    require(d['gpu']>0 and d['draws']>0 and d['published']>0,'no particle work')
    d['queries']=n
    return d


def report(path):
    data=json.loads((path/'throughput.json').read_text())
    arm=data['arm']
    require('failed' not in data,'driver failure')
    if 'q' in arm:
        test=data['test']['test']
        require(data['guard']['gate']=='untested' and not data['guard']['units'] and
                test['right'] and test['ran'] and test['found_on_the_lane']==32,'selftest')
    if 'x' in arm:
        p=data['end0']['particles']
        particle_report.chain_check(p,True)
    if 'y' in arm:
        particle_report.checked(data['end0']['particles'],True)
    result={'name':path.name,'arm':arm}
    pace=path/'pace.json'
    if pace.exists():
        windows,_=first_batch.read(path,0,False)
        result.update(parallel.summary(windows))
    else:
        windows=[None]
    counts=[check(data['start'+str(i)],data['end'+str(i)],arm) for i in range(len(windows))]
    totals={k:sum(c[k] for c in counts) for k in counts[0]}
    result.update(queries=totals['queries'],issued=totals['draws'],rows=totals['rows'],
                  taken=totals['taken'],fallbacks=totals['fallbacks'],fused=totals['fused'],
                  ready=totals['ready'],resolved=totals['resolved'],
                  scene_us=totals['publish_ns']/totals['published']/1000,
                  cpu_pair_us=2*totals['cpu_ns']/totals['taken']/1000,
                  gpu_pair_us=2*totals['gpu_ns']/totals['gpu']/1000)
    return result


if __name__=='__main__':
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('paths',nargs='+',type=Path)
    paths=p.parse_args().paths
    require(len({(f/'lib.sha256').read_text().split()[0] for f in paths})==1,'mixed libraries')
    print(json.dumps([report(f) for f in paths],indent=2))
