# SPDX-License-Identifier: GPL-2.0-or-later
"""Report whole-map worker omissions. Never change the ordinary verdict.
Use TLG_SHADOW_PACKED_PROBE=unlearned. Sequence numbers are local to a light.
"""
from collections import defaultdict
import json
from pathlib import Path
import re
import sys


def review(data, lines):
    events=defaultdict(list)
    for line in lines:
        tag=line.split(' ',1)[0]
        if tag not in ('unlearned-draw','unlearned-pass','unlearned-test','packed-region','section-depth'):
            continue
        row=dict(re.findall(r'(\w+)=(\w+)',line))
        if tag in ('packed-region','section-depth'):
            row['light']=str(int(tag=='section-depth'))
        events[tag,int(row['seq'])].append(row)
    pics=data['pictures']
    for light,source in enumerate((data,data['second_light'])):
        view=0x60000+light
        totals=pics['by_view'][str(view)]
        failed=[r for r in pics['first_differences'] if r['view']==view]
        if len(failed)!=totals['different'] or len(set(r['instance'] for r in failed))!=len(failed):
            raise ValueError('incomplete or duplicated raw differences')
        for raw in failed:
            seq=raw['instance']
            def rows(tag):
                return [r for r in events[tag,seq] if r.get('light')==str(light)]
            side=rows('section-depth' if light else 'packed-region')
            ordinary=[r for r in side if r['omitted']=='0']
            copied=[r for r in side if r['omitted']=='1']
            named=rows('unlearned-draw')
            identities={(r['object'],r['first'],r['count']) for r in named}
            passes=rows('unlearned-pass')
            checks=[x for x in source['checks'] if x['seq']==seq and x['read'] and not x['control']]
            # The match line lacks a light index. Reject ambiguous joins.
            tests=events['unlearned-test',seq]
            n=len(named)
            matched=(n>0 and len(identities)==n and len(passes)==1
                     and len(events['unlearned-pass',seq])==1
                     and int(passes[0]['total'])==int(passes[0]['named'])==n
                     and len(tests)==1 and tests[0]['matched']=='1'
                     and int(tests[0]['removed'])==int(tests[0]['named'])==n
                     and len(ordinary)==len(copied)==1 and ordinary[0]['exact']=='0'
                     and copied[0]['exact']=='1' and len(checks)==1
                     and (not light or ordinary[0]['ref']==copied[0]['ref']))
            yield dict(light=light,seq=seq,frame=raw['frame'],texels=raw['texels'],
                       material_changes=len(checks[0]['materials_moved']) if len(checks)==1 else None,
                       skipped=n,whole_map_restored=matched)


if __name__=='__main__':
    root=Path(sys.argv[1])
    data=json.loads((root/'costs.json').read_text())['checked']
    rows=list(review(data,(root/(root.name+'.log')).read_text().splitlines()))
    for r in rows:
        print(json.dumps(r))
    if not rows or any(not r['whole_map_restored'] for r in rows):
        raise SystemExit('OPEN missing evidence or further differences')
    print('All observed raw differences reproduced by worker omissions in this sample')
