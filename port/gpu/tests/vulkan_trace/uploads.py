# SPDX-License-Identifier: GPL-2.0-or-later
"""Compare submitted copy destinations with the ranges held in leases.cpp.
Prior-frame overlaps are pressure, not races. No CPU writes or timing inferred.
"""
from collections import Counter, defaultdict
from pathlib import Path
import json
import sys
from row_memory import spans
from rows import require


def intersect(a,b):
    return a[0]==b[0] and a[1]<b[2] and b[1]<a[2]


def run(root):
    data=list(map(json.loads,(root/'resolved.jsonl').open()))
    mem=data.pop()['memory']
    def span(k,offset,size):
        m,base,length=mem[str(k)]
        require(m and 0<=offset<offset+size<=length,'copy outside allocation')
        return (m,base+offset,base+offset+size)
    retained=defaultdict(list)
    for filename in ['indexed.txt','bounds.txt']:
        for line in (root/filename).read_text().splitlines():
            sample,*r=map(int,line.split())
            retained[sample].append(tuple(r))
    proposed=[]
    counts=Counter()
    for i,(_,_,_,kind,b) in enumerate(data):
        if kind!='DispatchIndirect' or b['offset']!=12 or sum(
                x[3]=='CopyImageToBuffer' for x in data[i-49:i])<3:
            continue
        f=counts['frames']
        counts['frames']+=1
        require(retained[f],'unknown sample')
        jobs=data[i-3750:i]
        require(len(jobs)==3750 and jobs[0][0]+3750==data[i][0],'incomplete interval')
        prev=defaultdict(list)
        for r in spans(retained[f-1]):
            prev[r[0]].append(r)
        writes=defaultdict(list)
        for seq,_,_,op,args in jobs:
            if op=='UpdateBuffer':
                r=span(args['dstBuffer'],args['dstOffset'],args['dataSize'])
                writes[r[0]].append((seq,r))
                proposed.append((f,*r))
                counts['inline updates']+=1
            if op=='CopyBuffer':
                require(args['regionCount']==len(args['pRegions']),'missing region')
                for reg in args['pRegions']:
                    r=span(args['dstBuffer'],reg['dstOffset'],reg['size'])
                    writes[r[0]].append((seq,r))
                    proposed.append((f,*r))
                    counts['regions']+=1
                    if any(intersect(r,z) for z in prev[r[0]]):
                        counts['copies into previous sample ranges']+=1
                        counts[('destination',args['dstBuffer'],reg['size'])]+=1
            if 'selected' in args and 'table' in args['selected']:
                r=span(*args['selected']['table'])
                require(not any(intersect(r,z) for _,z in writes[r[0]]),'GPU copy into row')
                counts['rows']+=1
                for d in args['descriptors']:
                    if d[0]!='STORAGE_BUFFER':
                        continue
                    src=span(*d[1:])
                    earlier=[z for _,z in writes[src[0]] if intersect(z,src)]
                    counts['buffer reads with earlier copy' if earlier else 'other buffer reads']+=1
    require(counts['frames']==12 and counts['rows'] and counts['regions'],'coverage')
    with (root/'copies.txt').open('w') as stream:
        for record in proposed:
            print(*record,file=stream)
    print('Observed copy destinations',dict(counts))


if __name__=='__main__':
    run(Path(sys.argv[1]))
