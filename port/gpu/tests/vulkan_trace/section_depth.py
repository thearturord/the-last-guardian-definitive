# SPDX-License-Identifier: GPL-2.0-or-later
"""Report the exact counterfactual at (1030,1052), separately from the whole map."""
from pathlib import Path
import json
import re
import sys


def judge(report, lines):
    checks={x['seq']:x for x in report['checked']['second_light']['checks'] if not x['control']}
    pixels, objects, issued = {}, {}, set()
    for line in lines:
        if not line.startswith(('section-depth ','section-object ','packed-reference ')):
            continue
        row=dict(re.findall(r'(\w+)=(\w+)',line))
        seq=int(row['seq'])
        if seq not in checks:
            continue
        if line.startswith('section-object '):
            key=(seq,int(row['slot']))
            if key in objects:
                raise ValueError('duplicate draw identity')
            objects[key]=row['object']
        elif line.startswith('packed-reference ') and row.get('issued')=='1':
            issued.add((seq,row['object'],int(row['first'])))
        elif line.startswith('section-depth '):
            slot=int(row['slot']) if int(row['omitted']) else -1
            if (seq,slot) in pixels:
                raise ValueError('duplicate readback')
            pixels[seq,slot]=(row['ref'],row['candidate'],int(row['exact']))
    for seq in sorted(checks):
        if (seq,-1) not in pixels:
            continue
        ref,original,_=pixels[seq,-1]
        trials=[]
        for slot in range(3):
            if (seq,slot) not in pixels:
                continue
            other,after,exact=pixels[seq,slot]
            if other!=ref or (exact and after!=ref):
                raise ValueError('inconsistent reference or verdict')
            obj=objects[seq,slot] if slot else 'posed'
            trials.append(dict(slot=slot,object=obj,issued=(seq,obj,48) in issued if slot else None,
                               after=after,changes_pixel=original!=after,whole_map_equal=bool(exact)))
        yield dict(seq=seq,ref=ref,native=original,mismatch=ref!=original,trials=trials)


if __name__=='__main__':
    root=Path(sys.argv[1])
    rows=list(judge(json.loads((root/'costs.json').read_text()),(root/(root.name+'.log')).read_text().splitlines()))
    if not rows:
        raise SystemExit('OPEN no matched second-light readbacks')
    for r in rows:
        if r['mismatch'] or any(t['slot'] and t['changes_pixel'] for t in r['trials']):
            print(json.dumps(r))
    print(len(rows),'ordinary reads,',sum(len(r['trials'])==3 for r in rows),'complete triples,',
          sum(r['mismatch'] for r in rows),'pixel differences')
