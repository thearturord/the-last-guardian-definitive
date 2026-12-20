# SPDX-License-Identifier: GPL-2.0-or-later
"""Report activity after an observed boundary. Never count an earlier match as recovery."""
import argparse
import json
from pathlib import Path
from display_stage.live import judge

def window(first, last):
    if last['seconds'] <= first['seconds']:
        raise ValueError('empty interval')
    def diff(a, b):
        if b < a:
            raise ValueError('counter reset')
        return b-a

    def deltas(get):
        a,b = get(first),get(last)
        if len(a)!=len(b) or not a:
            raise ValueError('counter array')
        return [diff(x,y) for x,y in zip(a,b)]

    def picture(row, i):
        p=row['post']['pictures']['by_view'][str(i)]
        if p['different'] or p['control_missed_original_changed']:
            raise ValueError('unexplained image difference')
        return p['equal_changed']

    def fog(row):
        return row['others']['m4_fog']

    display=deltas(lambda r:r['post']['triangles']['gpu'])
    draw=deltas(lambda r:r['post']['triangles']['issued'])
    recover=deltas(lambda r:[picture(r,i) for i in range(372,376)])
    matches=deltas(lambda r:[picture(r,242),picture(r,243)])
    volumes=diff(fog(first)['ours_whole'],fog(last)['ours_whole'])
    times=deltas(lambda r:[fog(r)['gpu'][s]['ours_n'] for s in ('volume','rasterize','aberration')])
    count=diff(first['others']['m4_facing']['recorded'],last['others']['m4_facing']['recorded'])
    if any(fog(last)['dropped'].values()):
        raise ValueError('missing fog dispatch')
    missing=[]
    if not volumes or not all(matches+times) or not fog(last)['live']:
        missing.append('fog')
    if not count or not last['others']['m4_facing']['live']:
        missing.append('facing')
    if not all(display+draw+recover):
        missing.append('display')
    return dict(seconds=[first['seconds'],last['seconds']], display_gpu=display, display_recovery_changed=recover,
                fog_whole=volumes, fog_changed=matches, fog_gpu=times, facing_recorded=count, missing=missing)

def report(rows, event, log):
    issues=judge(rows[-1]['post'],'recovery')['problems']
    if event=='resize':
        start=next(i for i,s in enumerate(rows) if 'c8_resize?engine=1' in s['events'])
        before=rows[start-1]['more']['resize']
        marker=rows[start]['events']['c8_resize?engine=1']
        if not start or marker['requested']!='engine' or marker['resize']['requests']!=before['requests']+1:
            raise ValueError('missing request')
        # Stats are read before issuing a switch. Wait one more sample
        # after observing the switch back and the new resize counter.
        cut=next(i for i,s in enumerate(rows) if i>start and s['more']['resize']['calls']==before['calls']+1
                 and s['others']['m4_fog']['live'] and s['others']['m4_facing']['live'])
        mid=rows[start:cut]
        for name,counter in [('m4_fog','switched_off'),('m4_facing','off')]:
            if not any(not x['others'][name]['live'] for x in mid) or (
                    rows[cut]['others'][name][counter]<=rows[start-1]['others'][name][counter]):
                issues.append('missing switch '+name)
    else:
        start=next(i for i,s in enumerate(rows) if s['events'].get('restart')=='JUMP')
        cut=next(i for i,s in enumerate(rows) if i>start and s['events'].get('loaded')=='s02_01_Care_Step1_001')
        stage='s02_TricosCave'
        scene='s02_01_Care_Step1_001'
        tail=log.split(f'Lua: warp jump {stage} {scene}')
        prefix=f'Lua: warp stat stage={stage} scene={scene} fade='
        if len(tail)!=2 or prefix not in tail[0] or 'Lua: warp error' in tail[1]:
            raise ValueError('missing or wrong scene')
        _,opened,rest=tail[1].partition('blocking overlay started')
        _,closed,rest=rest.partition('blocking overlay ended')
        if not opened or not closed or prefix not in rest:
            raise ValueError('no return to the same checkpoint in game log')
    if rows[start]['others']['m4_fog']['ours_whole']==0:
        issues.append('fog inactive before boundary')
    proof=window(rows[cut],rows[-1])
    return dict(event=event, issues=issues, after=proof)

if __name__=='__main__':
    a=argparse.ArgumentParser(description=__doc__)
    a.add_argument('folder',type=Path)
    a.add_argument('event',choices=['resize','restart'])
    args=a.parse_args()
    rows=[json.loads(line) for line in (args.folder/'samples.jsonl').read_text().splitlines()]
    try:
        result=report(rows,args.event,(args.folder/(args.folder.name+'.log')).read_text(errors='replace'))
    except (ValueError, KeyError, StopIteration, IndexError) as error:
        raise SystemExit('OPEN missing boundary, switch or picture evidence: '+str(error))
    print(json.dumps(result))
    raise SystemExit(int(bool(result['issues'] or result['after']['missing'])))
