# SPDX-License-Identifier: GPL-2.0-or-later
"""Require real work and timely completion. This judge never launches the game."""
import argparse
import json
from pathlib import Path
import re
import sys
import hashlib
import release_audit as r
import receipts

sys.path.insert(0,str(Path(__file__).resolve().parents[1]/'m4'/'display_stage'))
from live import judge as display_judge


def report(folder,mode,picture=False,draw_graph=False):
    mode={'legacy':0,'check':1,'native':2}[mode]
    result={}
    def need(ok,why):
        if not ok:
            raise ValueError(why)
    def read(name):
        return json.loads((folder/(name+'.json')).read_text())
    log=(folder/(folder.name+'.log')).read_text(errors='replace')
    need(log and not re.search(r'Fault: exception|assert|fatal|VUID|VK_ERROR_DEVICE_LOST|GPU reset',log,re.I),'game log fault')
    lib=(folder/'lib.sha256').read_text().strip().split('  ',1)
    need(hashlib.sha256(Path(lib[1]).read_bytes()).hexdigest()==lib[0], 'changed binary')
    result['build']=lib[0][:10]
    passes=read('passes')
    need('stopped' not in passes and passes['gate'] and passes['windows'],'missing takeover')
    for v in [passes['gate'],*passes['windows']]:
        need(all(v[k]['drew']=='native' for k in ('shadow','second','geometry')) and
             v.get('ok',True),'unproven pass')
    if (folder/'pace.json').exists():
        data=read('pace')
        before,after=data['before'],data['after']
        need(len(data['windows'])==len(passes['windows']) and all(w['ok'] for w in data['windows']),
             'unqualified measurement')
        result['pace']=[{k:round(v,3) if isinstance(v,float) else v
                         for k,v in row.items() if k!='ms'} for row in data['windows']]
    else:
        def meters(stats):
            s=stats['vkb']['compute']['stream']['recorder']['release_at_submit']
            need(s['on'] and not s['cross_queue']['flips_with_device_work_still_waiting'],'missing release guard')
            return {'m5':s['m5'],'early':s['released_early'],'display':stats['vkb_objects']['conversion_lifetime']}
        first,last=read('before')['stats'],read('after')['stats']
        before,after=meters(first),meters(last)
        result['display']=display_judge(last['vkb']['compute']['m4_post'],'verify' if picture else 'own')
        need(not result['display']['problems'], str(result['display']))
        trace=read('capture')
        need(trace['status']['dropped']==0 and trace['dump']['dropped']==0 and
             not trace['status']['frames_left'] and trace['arm']['frames']==40,'incomplete trace')
        path=Path(trace['dump']['written'])
        raw=path.read_bytes()
        need(path.name==folder.name+'.bin' and len(raw)==trace['dump']['events']*r.EVENT.size,'wrong trace')
        audit=r.audit(r.EVENT.iter_unpack(raw))
        result['release']=audit
        need(audit['reproduced'],str(audit))
        v=receipts.audit(r.EVENT.iter_unpack(raw),mode)
        result['receipts']=v
        need(not v['errors'],str(v))
        for name in ['predicted','signal_edges','delayed','callbacks','delayed_callbacks','lookups',
                     'retired_after_read','waited_units','timeline_wait_seen']+([] if picture else ['complete_displays']):
            need(v['counts'][name]>0,'missing '+name)
        need(bool(v['counts']['packets'])==(mode==2),'wrong packet mode')
    need(not after['early'] and not after['m5']['differences'] and not after['m5']['fallback'],'fallback or dispute')
    need(before['m5']['mode']==after['m5']['mode']==mode,'wrong mode')
    need(all(row['m5'].get('draw_graph',False)==draw_graph for row in (before,after)),
         'wrong draw admission mode')
    delta={k:v-before['m5'][k] for k,v in after['m5'].items() if k not in ('mode','draw_graph')}
    if draw_graph:
        need(mode==2 and delta['draw_admitted']>0 and delta['draw_external']==0,'partial draw admission')
        if 'receipts' in result:
            import admission
            result['admission']=admission.verify(raw)
        else:
            need(all(w['ahead']==0 for w in data['windows']),'conflicting camera driver')
    result['m5']=delta
    if mode==1:
        need(delta['compared']==delta['plans']>0 and not delta['packets'] and not delta['selected'],'inactive comparison')
    elif mode==2:
        need(delta['selected']>0 and delta['plans']>0 and delta['packets']>0,'inactive takeover')
    else:
        need(not any(delta.values()),'active baseline')
    if not picture:
        life=after['display']
        # PublishObjects samples once every 64 calls. For shorter traces
        # require actual matched tick receipts rather than two polls.
        advanced=all(life[k]>before['display'][k] for k in
            ('published','acquired','sample_completed','frame_submitted','fence_completed'))
        result['display_poll_advanced']=advanced
        need(life['enabled'] and (advanced or
            (before['display']==life and 'receipts' in result and
             result['receipts']['counts']['complete_displays']>0)),
            'display not active')
        need(not any(life[k] for k in ('wrong_buffer','unavailable','skipped','replaced')), 'display exception')
    return result


if __name__=='__main__':
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('folder',type=Path)
    p.add_argument('mode',choices=('legacy','check','native'))
    p.add_argument('--picture',action='store_true')
    p.add_argument('--draw-graph',action='store_true')
    a=p.parse_args()
    print(json.dumps(report(a.folder,a.mode,a.picture,a.draw_graph),indent=2))
