# SPDX-License-Identifier: GPL-2.0-or-later
"""Compare intervening draw signatures in two independent assisted captures.
Only compare stable properties, never equate GPU handles across launches.
"""
from collections import Counter
import json
import sys


def inspect(path):
    rows = list(map(json.loads,open(path)))
    mem=rows.pop()['memory']
    counts=Counter()
    shapes=Counter()
    signatures=[]
    for i,(_,_,_,op,args) in enumerate(rows):
        if op!='DispatchIndirect' or args['offset']!=12:
            continue
        if sum(x[3]=='CopyImageToBuffer' for x in rows[i-49:i]) < 3:
            continue
        start=next(j for j in range(i-1,i-100,-1) if rows[j][3]=='ClearColorImage')
        early=next(j for j in range(start-1,i-600,-1) if rows[j][3]=='CopyImage')
        if rows[i][0]-rows[early][0]!=i-early:
            raise ValueError('gap')
        sig=[]
        for j in range(early+1,i):
            _,_,_,kind,b=rows[j]
            if kind!='DrawIndexed' or len(b['targets'])!=2:
                continue
            role='after mask' if j>start else 'before mask'
            sig.append((role,b['firstIndex'],b['indexCount'],b['instanceCount'],b['vertexOffset']))
            if b['sets']:
                if b['descriptors']:
                    raise ValueError('stale push descriptors')
                counts[role,'table']+=1
                continue
            if not b['descriptors']:
                raise ValueError('no binding')
            counts[role,'direct']+=1
            shape=[]
            for d in b['descriptors']:
                if d[0]=='STORAGE_BUFFER':
                    _,handle,offset,size=d
                    limit=mem[str(handle)][2]
                    if size==(1<<64)-1:
                        size=limit-offset
                    if size<=0 or offset+size>limit:
                        raise ValueError('binding out of memory')
                    shape.append(size)
                else:
                    shape.append(d[0])
            shapes[role,tuple(shape)]+=1
        signatures.append(Counter(sig))
    if len(signatures)!=12 or any(not s for s in signatures):
        raise ValueError('incomplete frames')
    print(path,counts)
    for (role,shape),n in shapes.most_common():
        print(' ',n,role,shape)
    return signatures,counts


if __name__=='__main__':
    first,a=inspect(sys.argv[1])
    second,b=inspect(sys.argv[2])
    if not a['after mask','table'] or b['after mask','table'] or not b['after mask','direct']:
        raise ValueError('did not exercise both binding modes')
    if first!=second:
        for sample,(left,right) in enumerate(zip(first,second,strict=True)):
            if left!=right:
                print('sample',sample,'only in indexed',left-right,'only in direct',right-left)
        sys.exit('OPEN different draw signatures across runs. Do not substitute direct bindings.')
    print('PASS matching index ranges and instance counts only. Indexed selections remain unverified.')
