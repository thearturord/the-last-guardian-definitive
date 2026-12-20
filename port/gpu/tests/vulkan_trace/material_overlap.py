# SPDX-License-Identifier: GPL-2.0-or-later
"""Which adjacent mapped intersections match published material ranges?"""
from borrow_exposure import allocations,read,spans,overlap
from collections import defaultdict,Counter
from rows import require
from pathlib import Path
import json
import sys


def placed(source):
    bases={}
    for line in source.open():
        fn=json.loads(line)['function']
        if fn['name']!='vkMapMemory2KHR':
            continue
        a=fn['args']['pMemoryMapInfo']
        ext=a.get('pNext') or {}
        if 'pPlacedAddress' in ext:
            base=ext['pPlacedAddress']-a['offset']
            require(bases.setdefault(a['memory'],base)==base,'remapped')
    return bases


def main(root,file):
    size,exposed,_=allocations(root/'mappings.jsonl')
    bases=placed(root/'mappings.jsonl')
    materials=defaultdict(dict)
    identities=set()
    for line in file.read_text().splitlines():
        f,obj,slot,addr,value=line.split()
        identity=(int(f),int(obj),int(slot))
        require(identity not in identities and identity[2] in (0,1),'duplicate or invalid material slot')
        identities.add(identity)
        block=bytes.fromhex(value)
        require(0<len(block)<=160 and int(addr)>0,'invalid material block')
        k=(int(addr),len(block))
        materials[int(f)].setdefault(k,set()).add((int(obj),int(slot),block))
    require(set(materials)==set(range(12)),'incomplete material sources')
    inputs=defaultdict(list)
    for name in ['camera-inputs','compute-inputs','indexed','bounds','sources']:
        for f,items in read(root/(name+'.txt'),size).items():
            inputs[f].extend(items)
    counts=Counter()
    for m in {x[0] for group in inputs.values() for x in group} & exposed:
        merged=[list(spans(x for x in inputs[f] if x[0]==m)) for f in range(12)]
        for f in range(11):
            a,b=merged[f:f+2]
            expected=overlap(a,b)
            if not expected:
                continue
            base=bases[m]
            counts['overlap bytes']+=expected
            previous={(o,j):value for block in materials[f].values() for o,j,value in block}
            matched=[]
            for addr,n in materials[f].keys() | materials[f+1].keys():
                lo=addr-base
                if lo<0 or lo+n>size[m]:
                    continue
                interval=[(m,lo,lo+n)]
                if overlap(a,interval)!=n or overlap(b,interval)!=n:
                    continue
                matched.append((m,lo,lo+n))
                x=materials[f].get((addr,n),set())
                y=materials[f+1].get((addr,n),set())
                if x:
                    counts['current']+=n
                if len(y)==1 and not x:
                    obj,j,value=next(iter(y))
                    counts['next only']+=n
                    old=previous.get((obj,j))
                    counts['no predecessor' if old is None else 'changed' if old!=value else 'unchanged']+=n
                elif y:
                    counts['ambiguous']+=n
            merged_matches=list(spans(matched))
            require(sum(hi-lo for _,lo,hi in merged_matches)==sum(hi-lo for _,lo,hi in matched),
                    'overlapping published blocks')
            counts['unidentified']+=expected-sum(hi-lo for _,lo,hi in merged_matches)
    print(dict(counts))
    require(counts['overlap bytes'] and counts['next only']==counts['overlap bytes']
            and not counts['unidentified'] and not counts['no predecessor'],
            'not all intersections explained by next-sample material blocks')
    print('PASS physical attribution only. GPU contents and completion order are separate checks.')


if __name__=='__main__':
    main(*map(Path,sys.argv[1:]))
