# SPDX-License-Identifier: GPL-2.0-or-later
"""Report whole-map worker omissions. Never change the ordinary verdict.
Use TLG_SHADOW_PACKED_PROBE=unlearned or versions. Sequence numbers are local to a light.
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
        if tag not in ('unlearned-draw','unlearned-pass','unlearned-test','packed-region','section-depth','version-test','version-draw','packed-probe'):
            continue
        if tag=='packed-probe' and 'view=' not in line:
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
            # Current logs name the light. An old log can be joined only
            # when all other tests at this sequence explicitly failed and
            # exactly one pass named this many skipped primitives.
            n=len(named)
            tagged=any('light' in x for x in events['unlearned-test',seq])
            tests=rows('unlearned-test') if tagged else events['unlearned-test',seq]
            unique_pass=len(events['unlearned-pass',seq])==1
            if not tagged and n and not unique_pass and len(tests)>1:
                positive=[x for x in tests if x['matched']=='1']
                unique_pass=(len(positive)==1 and len(tests)==len(events['unlearned-pass',seq])
                             and sum(int(x['named'])==n for x in events['unlearned-pass',seq])==1
                             and all(x['named']==x['removed']=='0' for x in tests if x['matched']=='0'))
                tests=positive
            matched=(n>0 and len(identities)==n and len(passes)==1
                     and (tagged or unique_pass)
                     and int(passes[0]['total'])==int(passes[0]['named'])==n
                     and len(tests)==1 and tests[0]['matched']=='1'
                     and int(tests[0]['removed'])==int(tests[0]['named'])==n
                     and len(ordinary)==len(copied)==1 and ordinary[0]['exact']=='0'
                     and copied[0]['exact']=='1' and len(checks)==1
                     and (not light or ordinary[0]['ref']==copied[0]['ref']))
            # No omitted draw may be combined with a material intervention.
            # Older reports have no light key on the internal test. Ambiguous
            # sequence numbers must remain unresolved.
            versions=rows('version-test') if tagged else events['version-test',seq]
            changes=rows('version-draw') if tagged else events['version-draw',seq]
            side_reports=[r for r in events['packed-probe',seq] if r.get('view')==f'{0x6f001+light:x}']
            unique={(r['object'],r['section']) for r in changes}
            version_match=(not n and len(passes)==1 and (tagged or unique_pass)
                    and passes[0]['total']==passes[0]['named']=='0'
                    and len(versions)==len(tests)==len(checks)==len(side_reports)==1
                    and versions[0]['ambiguous']=='0'
                    and int(versions[0]['examined'])>=int(versions[0]['changed'])==len(changes)==len(unique)>0
                    and all(r['from']!=r['to'] for r in changes)
                    and tests[0]['matched']=='1' and tests[0]['removed']==tests[0]['named']=='0'
                    and side_reports[0]['equal_without']=='1'
                    and len(ordinary)==len(copied)==1 and ordinary[0]['exact']=='0'
                    and copied[0]['exact']=='1' and (not light or ordinary[0]['ref']==copied[0]['ref']))
            yield dict(light=light,seq=seq,frame=raw['frame'],texels=raw['texels'],
                       material_changes=len(checks[0]['materials_moved']) if len(checks)==1 else None,
                       skipped=n,changed_bindings=len(changes),version_match=version_match,whole_map_restored=matched or version_match)


if __name__=='__main__':
    root=Path(sys.argv[1])
    data=json.loads((root/'costs.json').read_text())['checked']
    rows=list(review(data,(root/(root.name+'.log')).read_text().splitlines()))
    for r in rows:
        print(json.dumps(r))
    if not rows or any(not r['whole_map_restored'] for r in rows):
        raise SystemExit('OPEN missing evidence or further differences')
    print('All observed raw differences reproduced by worker omissions or bound versions in this sample')
