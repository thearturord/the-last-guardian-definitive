# SPDX-License-Identifier: GPL-2.0-or-later
"""Physical extent of possible host exposure. No evidence of actual mutation.
Unlike a Vulkan handle pin, a private snapshot needs its own retained backing.
"""
from collections import defaultdict
from pathlib import Path
import sys
from host_access import allocations
from row_memory import spans
from rows import require


def read(path,size):
    frames=defaultdict(list)
    for line in path.read_text().splitlines():
        f,m,a,b=map(int,line.split())
        require(m in size and 0<=a<b<=size[m], 'unverified physical span')
        frames[f].append((m,a,b))
    require(set(frames)==set(range(12)),'incomplete sample')
    return frames


def overlap(left,right):
    # Both inputs have been sorted and merged within each allocation.
    i=j=n=0
    while i<len(left) and j<len(right):
        m,a,b=left[i]
        k,x,y=right[j]
        if m==k:
            n+=max(0,min(b,y)-max(a,x))
        if (m,b)<(k,y):
            i+=1
        else:
            j+=1
    return n


def main(root):
    size,exposed,_=allocations(root/'mappings.jsonl')
    require(overlap([(1,2,12)],[(1,0,2),(1,3,7),(1,9,13),(2,2,12)])==7,'overlap control')
    groups=['camera-inputs','compute-inputs','indexed','bounds','sources','compute-writes']
    inputs=defaultdict(list)
    for name in groups:
        frames=read(root/(name+'.txt'),size)
        mapped=[r for ranges in frames.values() for r in ranges if r[0] in exposed]
        print(name,'potentially exposed ranges',len(mapped),'of',sum(map(len,frames.values())),
              'allocations',sorted({m for m,_,_ in mapped}))
        if name=='compute-writes':
            continue
        for f,items in frames.items():
            inputs[f].extend(items)
    for m in sorted({m for items in inputs.values() for m,_,_ in items} & exposed):
        merged=[list(spans(r for r in inputs[f] if r[0]==m)) for f in range(12)]
        sizes=[sum(b-a for _,a,b in items) for items in merged]
        common=[overlap(a,b) for a,b in zip(merged,merged[1:])]
        print('memory',m,'bytes per sample',min(sizes),max(sizes),
              'consecutive overlap',min(common),max(common),'of 11 pairs')
    print('Inventory only. Mapped ranges require separate ownership evidence.')


if __name__=='__main__':
    main(Path(sys.argv[1]))
