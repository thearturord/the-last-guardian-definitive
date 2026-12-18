# SPDX-License-Identifier: GPL-2.0-or-later
"""Physical reservations for the rows matched by rows.py, including aliases.
Indirect index contents are unknown. Reserve the entire bound tail for them.
Image allocations are also conservative. This does not observe CPU writes.
"""
import json
from collections import Counter
from pathlib import Path
import sys
from rows import require


def spans(items):
    current=None
    for m,lo,hi in sorted(items):
        if current and current[0]==m and lo<=current[2]:
            current=(m,current[1],max(hi,current[2]))
        else:
            if current:
                yield current
            current=(m,lo,hi)
    if current:
        yield current


def run(source,out):
    draws=list(map(json.loads,source.open()))
    memory=draws.pop()['memory']
    samples=[[] for _ in range(12)]
    counts=Counter()
    f=0
    for i,(_,_,_,kind,b) in enumerate(draws):
        if kind=='DispatchIndirect' and b['offset']==12 and sum(
                x[3]=='CopyImageToBuffer' for x in draws[max(0,i-49):i])>=3:
            require(f<12 and samples[f], 'missing sample')
            f+=1
        if 'selected' not in b:
            continue
        def add(label,key,off=0,n=None):
            m,start,length=memory[str(key)]
            if n is None:
                n=length-off
            require(m and 0<=off<off+n<=length, ('invalid span',key,off,n,length))
            samples[f].append((m,start+off,start+off+n))
            counts[label]+=1
        if 'table' in b['selected']:
            add('row',*b['selected']['table'])
        for typ,*args in b['descriptors']:
            if typ!='SAMPLER':
                require(typ in ('STORAGE_BUFFER','IMAGE'),typ)
                add(typ,*args)
        idx=b['index']
        if kind=='DrawIndexed':
            width={'VK_INDEX_TYPE_UINT16':2,'VK_INDEX_TYPE_UINT32':4}[idx['indexType']]
            add('index',idx['buffer'],idx['offset']+width*b['firstIndex'],width*b['indexCount'])
        else:
            require(kind=='DrawIndexedIndirect' and b['drawCount']==1,'unexpected indexed call')
            add('indirect',b['buffer'],b['offset'],20)
            add('index tail',idx['buffer'],idx['offset'])
    require(f==12 and counts['index'] and counts['indirect'],'missing draws')
    with out.open('w') as stream:
        for i,sample in enumerate(samples):
            for r in spans(sample):
                print(i,*r,file=stream)
    print('Reservations before merging',dict(counts))


if __name__=='__main__':
    run(*map(Path,sys.argv[1:]))
