# SPDX-License-Identifier: GPL-2.0-or-later
"""Validate actual backend tickets for the six recorded cave passes.
Constants in the private path have their own replay checks. Marker
coverage does not prove that the game's mapped constant ring is safe.
"""
from pathlib import Path
from collections import Counter
import json
import sys

# Slots replaced with private constants in the scoped replay.
constants={'9c667237':{},'d3bcee20':{2:176},'63375a84':{0:176},
           'c7bc26c4':{1:688,2:192},'f3d1253d':{1:192,3:688},'775d0654':{0:688,2:192}}


def check(r):
    w=r['whole']
    b=w['device_borrow']
    p=r['program'][-8:]
    if not b['held'] or not b['stale_refused']:
        raise ValueError('borrow or stale control failed')
    if not 0<b['release']==b['submit']<=b['completed']:
        raise ValueError('release or completion mismatch')
    images={('image',i) for i in range(len(w['images']))}
    buffers={('buffer',i) for i,x in enumerate(r['bindings']) if x[0]}
    if w['indirect']:
        buffers.add(('buffer',len(r['bindings'])))
    rows=b['rows']
    if {(k,i) for k,i,*_ in rows}!=images|buffers or len(rows)!=len(images|buffers):
        raise ValueError('binding coverage')
    if b['count']!=sum(int(x[-1]) for x in rows):
        raise ValueError('ticket coverage')
    missing=[]
    for k,i,owner,stamp,match in rows:
        if k=='buffer' and i in constants[p]:
            if r['bindings'][i][1]!=constants[p][i] or r['bindings'][i][2]:
                raise ValueError('unexpected constant')
            continue
        if not owner or not match:
            missing.append((p,k,i))
    return missing


def main(root):
    seen=set()
    missed=Counter()
    total=0
    faults=0
    for line in (root/'dispatches.jsonl').open():
        r=json.loads(line)
        p=r['program'][-8:]
        if 'whole' not in r or p not in constants:
            continue
        w=r['whole']
        seen.add((w['frame'],p))
        missed.update(check(r))
        b=w['device_borrow']
        total+=b['count']
        for field,bad in [('completed',b['submit']-1),('held',False),('stale_refused',False),('rows',b['rows'][:-1])]:
            old=b[field]
            b[field]=bad
            try:
                check(r)
            except ValueError:
                faults+=1
            else:
                raise ValueError('accepted corrupted '+field)
            b[field]=old
    if seen!={(i,p) for i in range(12) for p in constants} or faults!=288 or missed:
        raise ValueError(('incomplete coverage',len(seen),missed))
    print('PASS 72 dispatches with release and completion values,',total,'pinned bindings,',faults,'rejected controls')


if __name__=='__main__':
    main(Path(sys.argv[1]))
