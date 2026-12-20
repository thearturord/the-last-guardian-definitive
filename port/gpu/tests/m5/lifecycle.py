# SPDX-License-Identifier: GPL-2.0-or-later
"""Require fresh replacement, acknowledgment and presentation after a live transition."""
import argparse
from pathlib import Path
import json
import sys
sys.path.append(str(Path(__file__).resolve().parents[1]/'m4'))
from integrated import read
from shadow_resize import check as roundtrip


def need(test,text):
    if not test:
        raise ValueError(text)


def visit(log,rows,kind):
    def sent(r):
        return r.get('seal',{}).get('sent',0)
    def clean(r):
        return all((d:=r.get('verdict',{}).get(k,{})).get('drew')=='native' and
                   min(d['ours'],d['ours_gpu'])>0 and not (d['game'] or d['game_gpu'])
                   for k in ('shadow','second','geometry'))
    result={}
    if kind=='extent':
        result['transition']=roundtrip(log.splitlines(keepends=True),rows)
        a=log.index(b'm4-resize previous=2048')
        b=log.index(b'm4-resize previous=4096 requested=2048 applied=2048')
        prior=[s for s in rows if s['more'].get('log_at',a)<a]
        after=[s for s in rows if s['more'].get('log_at',0)>b]
    else:
        start=next(i for i,s in enumerate(rows) if 'restart' in s['events'])
        loaded=next(i for i,s in enumerate(rows) if s['events'].get('loaded')=='s02_01_Care_Step1_001')
        need(start<loaded and b'Lua: warp error' not in log,'bad jump')
        prior=rows[:start+1]
        after=rows[loaded+1:]
        head=log[:rows[loaded]['more']['log_at']]
        for marker in (b'Lua: warp jump s02_TricosCave s02_01_Care_Step1_001',
                       b'blocking overlay started',b'blocking overlay ended',
                       b'Lua: warp stat stage=s02_TricosCave scene=s02_01_Care_Step1_001'):
            _,found,head=head.partition(marker)
            need(found,'unverified restart')
    need(prior and sent(prior[-1]['more']) and len(after)>=2,'missing bracketing samples')
    first,last=after[0]['more'],after[-1]['more']
    for row in rows:
        rec=row['more']
        if not rec.get('seal'): continue
        z=rec['seal']
        need(z['mode']==4 and not (z['failed'] or z['changed'] or z['after'] or rec['early']
                                  or rec['scheduler']['fallback'] or rec['scheduler']['differences']),'release violation')
    def delta(k,c):
        return last[k][c]-first[k][c]
    result.update(seconds=[after[0]['seconds'],after[-1]['seconds']],
                  clean_windows=sum(clean(r['more']) for r in after[1:]),
                  before=sent(prior[-1]['more']),
                  sent=delta('seal','sent'),ack=delta('seal','ack'),
                  missing=last['seal']['missing']-prior[-1]['more']['seal']['missing'],
                  fog=after[-1]['others']['m4_fog']['ours_whole']-after[0]['others']['m4_fog']['ours_whole'],
                  display={k:delta('conversion',k) for k in ('published','acquired','frame_submitted','sample_completed','fence_completed')})
    need(result['clean_windows'] and result['fog']>0 and result['sent']>0 and result['ack']>0
         and abs(result['sent']-result['ack'])<=1 and min(result['display'].values())>0,'no fresh receipts')
    need(not any(last['conversion'][k] for k in ('wrong_buffer','unavailable','skipped','replaced')),
         'display exception')
    for key in ('one','two'):
        need(last[key]['taken']>first[key]['taken'] and not last[key]['lost_views']
             and not last[key]['recovery']['slots_cleared'],'no complete handback')
    return result


if __name__=='__main__':
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('folder',type=Path)
    parser.add_argument('kind',choices=['extent','reload'])
    args=parser.parse_args()
    digest,log,rows=read(args.folder)
    print(json.dumps(dict(build=digest,**visit(log,rows,args.kind))))
