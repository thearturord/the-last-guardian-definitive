# SPDX-License-Identifier: GPL-2.0-or-later
"""Optional live companion to pace and capture. No switches in the game by default."""
import os
import json
from pathlib import Path
import time
from common import get, text, out

folder=Path(out)
report={}
lane_on=False
arm=os.environ['M5_THROUGHPUT']
trace=os.environ.get('M5_QUERY_CHECK')=='1'

def save():
    (folder/'throughput.json').write_text(json.dumps(report,indent=2))

def require(ok,msg):
    if not ok:
        text('test_delay?query_lane=0')
        report['failed']=msg
        save()
        raise RuntimeError(msg)

def lane():
    return (get('query_lane') or {}).get('lane',{})

def start():
    global lane_on
    report['arm']=arm
    initial=report['initial']=lane()
    require(initial.get('gate')=='untested' and not initial['units'] and not initial['asked_for']
            and not initial['takes_the_games_queries'],'lane already open')
    if 'q' in arm:
        require(initial['dedicated'] and initial['queue_made'],'no dedicated queue')
        text('test_delay?query_lane=1')
        time.sleep(.15)
        guard=report['guard']=lane()
        require(guard.get('gate')=='untested' and guard['asked_for'] and not guard['units']
                and not guard['takes_the_games_queries'],'manual override')
        text('test_delay?query_lane=0')
        answer=report['test']=get('query_lane?selftest=1')
        t=(answer or {}).get('test',{})
        require(t.get('ran') and t['right'] and not t['control'] and t['expected_units']==32
                and t['units_put_on_the_compute_queue']==32 and answer['lane']['gate']=='passed','lane selftest')
        text('test_delay?query_lane=1')
        lane_on=True
        time.sleep(.5)
    if trace:
        get('query_trace?reset=1')
    sample('start',0)

def sample(which,n):
    snap=report[which+str(n)]=dict(lane=lane(),particles=get('m4_s21'))
    l=snap['lane']
    save()
    require(l and l['takes_the_games_queries']==lane_on and not l['with_an_image'],'lane unavailable')
    require(snap['particles'],'no particle counters')
    if which!='end':
        return
    a=report['start'+str(n)]
    units=l['units_of_the_game']-a['lane']['units_of_the_game']
    require((units>0)==lane_on and (not lane_on or l['frame_seals']>a['lane']['frame_seals']),
            'no real query or no concurrent seals')
    for layer in ('full','reduced','chain','chain_low'):
        p=snap['particles'][layer]
        require(not (p['split'] or p['wrong'] or p['blind']),'particle correctness '+layer)
    if trace:
        q=report['queries']=get('query_trace')
        save()
        require(q and q['units'] and q['closed'] and
                not any(q['delivery'].get(k) for k in ('unpicked','unmatched_pickup','changed','missing','retained_reads'))
                and not q['consumers']['different'] and not q['explicit_ids']['reader_unit_differs'],'query result')
