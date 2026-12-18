# SPDX-License-Identifier: GPL-2.0-or-later
"""Report the exact counterfactual at (1030,1052), separately from the whole map."""
from pathlib import Path
import json
import re
import sys


def judge(report, lines):
    checks={}
    for x in report['checked']['second_light']['checks']:
        if x['control'] or not x['read']:
            continue
        if x['seq'] in checks:
            raise ValueError('duplicate comparison sequence')
        checks[x['seq']]=x
    pixels, objects, issued = {}, {}, set()
    pending, skipped, keys = {}, set(), {}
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
        elif line.startswith('packed-reference '):
            if 'variant' in row:
                pending[seq]=row['object']
                keys[seq,row['object']]=row['key']
            elif row.get('issued')=='1':
                pending.pop(seq,None)
                issued.add((seq,row['object'],int(row['first'])))
            elif row.get('skipped')=='unlearned' and seq in pending:
                skipped.add((seq,pending.pop(seq)))
        elif line.startswith('section-depth '):
            slot=int(row['slot']) if int(row['omitted']) else -1
            if (seq,slot) in pixels:
                raise ValueError('duplicate readback')
            pixels[seq,slot]=(row['ref'],row['candidate'],int(row['exact']))
    for seq in sorted(checks):
        if (seq,-1) not in pixels:
            continue
        ref,original,equal=pixels[seq,-1]
        trials=[]
        for slot in range(3):
            if (seq,slot) not in pixels:
                continue
            other,after,exact=pixels[seq,slot]
            if other!=ref or (exact and after!=ref):
                raise ValueError('inconsistent reference or verdict')
            obj=objects[seq,slot] if slot else 'posed'
            trials.append(dict(slot=slot,object=obj,issued=(seq,obj,48) in issued if slot else None,
                               key=keys.get((seq,obj)),unlearned=(seq,obj) in skipped,
                               after=after,changes_pixel=original!=after,whole_map_equal=bool(exact)))
        yield dict(seq=seq,ref=ref,native=original,mismatch=ref!=original,
                   whole_map_equal=bool(equal),trials=trials)


def pixel_evidence(rows):
    """Only identify an individual texel. Never excuse another pixel or frame."""
    for row in rows:
        trials=row['trials']
        if not row['mismatch'] or len(trials)!=3 or len({t['object'] for t in trials})!=3:
            continue
        changed=[t for t in trials if t['changes_pixel']]
        if len(changed)!=1:
            continue
        t=changed[0]
        if not (t['slot'] and t['unlearned'] and t['key'] and not t['issued']
                and t['after']==row['ref']):
            continue
        for later in rows:
            if later['seq']<=row['seq'] or not later['whole_map_equal']:
                continue
            if any(u['object']==t['object'] and u['key']==t['key'] and u['issued']
                   and not u['unlearned'] and not u['whole_map_equal'] for u in later['trials']):
                yield row['seq'],t['object'],later['seq']
                break


if __name__=='__main__':
    root=Path(sys.argv[1])
    rows=list(judge(json.loads((root/'costs.json').read_text()),(root/(root.name+'.log')).read_text().splitlines()))
    if not rows:
        raise SystemExit('OPEN no matched second-light readbacks')
    for r in rows:
        if r['mismatch'] or any(t['slot'] and t['changes_pixel'] for t in r['trials']):
            print(json.dumps(r))
    for seq,obj,later in pixel_evidence(rows):
        print('pixel only: unlearned',obj,'at',seq,'issued control at',later)
    print(len(rows),'ordinary reads,',sum(len(r['trials'])==3 for r in rows),'complete triples,',
          sum(r['mismatch'] for r in rows),'pixel differences')
