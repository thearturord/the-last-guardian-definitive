# SPDX-License-Identifier: GPL-2.0-or-later
"""Device-only imports throughout the six lighting jobs. Single-queue traces only.
The interval begins with tile clear. This cannot attest to earlier producers.
"""
from collections import Counter
import json
from pathlib import Path
import sys
from host_access import allocations
from handoffs import history, writers
from rows import require


def check(rows, memory, exposed, jobs, records):
    roles,targets,_=history(rows,jobs[3])
    producers=writers(roles,targets)
    previous={}
    owners = {}
    ranges = set()
    count = Counter()
    require(len(jobs)==len(records)==6, 'missing dispatch')
    for j,d in zip(jobs,records,strict=True):
        b=rows[j][4]
        w=d['whole']
        require(not b['sets'], 'unresolved set')
        images=[x for x in b['descriptors'] if 'IMAGE' in x[0]]
        buffers=[x for x in b['descriptors'] if x[0]=='STORAGE_BUFFER']
        require(len(images)==len(w['images']) and len(buffers)==len(d['bindings']), 'incomplete layout')
        if w['indirect']:
            buffers.append(('INDIRECT',b['buffer'],b['offset'],12))
        for kind,index,owner,stamp,held in w['device_borrow']['rows']:
            if not held:
                continue
            require(owner, 'unknown owner')
            if not stamp:
                count['zero stamp']+=1
            if kind=='image':
                typ,key=images[index]
                img=w['images'][index]
                require(img['texture']==owner and (typ=='STORAGE_IMAGE')==img['written'], 'image role')
                if not stamp:
                    require(key in roles and producers[roles.index(key)] in ('overlay','geometry'),
                            'no recorded attachment producer')
                    require(img['before'] and previous.get(owner,img['before'])==img['before'],
                            'discontinuous image content')
                    previous[owner]=img['after'] if img['written'] else img['before']
                    require(previous[owner], 'missing content after write')
                    count['attachment history']+=1
                offset,length=0,memory[str(key)][2]
            else:
                require(kind=='buffer','unknown ticket kind')
                typ,key,offset,length=buffers[index]
                if not stamp:
                    require(typ=='STORAGE_BUFFER' and length==32768 and not d['bindings'][index][2],
                            'unknown zero-stamp buffer')
                    require(d['bindings'][index][3],'unrecorded buffer contents')
                    count['spot table']+=1
                if typ!='INDIRECT':
                    require(length==d['bindings'][index][1], 'binding length')
            alloc,base,n=memory[str(key)]
            require(alloc and alloc not in exposed and 0<=offset<offset+length<=n,'unsafe range')
            require(owners.setdefault((kind,owner),key)==key,'owner changed backing')
            item=(alloc,base+offset,base+offset+length,kind,owner)
            for m,lo,hi,k,o in ranges:
                require(m!=alloc or lo>=item[2] or hi<=item[1] or (kind,owner)==(k,o),
                        'overlapping distinct owners')
            ranges.add(item)
            count[kind]+=1
    # The only unrelated commands permitted inside this captured interval
    # are diagnostic copies. Check their entire destination allocations.
    held={m for m,*_ in ranges}
    first,last=jobs[0],jobs[-1]
    require(rows[last][0]-rows[first][0]==last-first,'missing commands')
    for j in range(first,last+1):
        if j in jobs:
            continue
        op,b=rows[j][3:]
        require(op in ('CopyImageToBuffer','CopyBuffer'),'unclassified command')
        require(memory[str(b['dstBuffer'])][0] not in held,'intervening device writer')
        count['copies']+=1
    require(count['image']+count['buffer']==61 and count['copies'], 'incomplete evidence')
    return count


def main(dataset,root):
    rows=list(map(json.loads,(root/'resolved.jsonl').open()))
    meta=rows.pop()
    require(len(meta['queues'])==1,'multiple queues')
    memory=meta['memory']
    exposed=allocations(root/'mappings.jsonl')[1]
    frames=[d for d in map(json.loads,(dataset/'dispatches.jsonl').open()) if 'whole' in d]
    total=Counter()
    for i,(_,_,_,kind,a) in enumerate(rows):
        if kind!='DispatchIndirect' or a['offset']!=12 or sum(
                x[3]=='CopyImageToBuffer' for x in rows[max(i-49,0):i])<3:
            continue
        ops=[j for j in range(max(0,i-120),min(len(rows),i+160)) if rows[j][3].startswith('Dispatch')]
        k=ops.index(i)
        jobs=ops[k-3:k+3]
        f=total['frames']
        records=frames[f*8:f*8+6]
        require(all(d['whole']['frame']==f for d in records),'wrong frame')
        total.update(check(rows,memory,exposed,jobs,records))
        # A different buffer name over an allocation held by the first
        # dispatch must be detected even when its original destination was safe.
        dst=next(rows[j][4]['dstBuffer'] for j in range(jobs[0],jobs[-1]) if j not in jobs)
        source=rows[jobs[0]][4]['descriptors'][0][1]
        bad=memory.copy()
        bad[str(dst)]=memory[str(source)]
        try:
            check(rows,bad,exposed,jobs,records)
        except ValueError as exc:
            require(str(exc)=='intervening device writer','unrelated failure')
            total['faults']+=1
        else:
            raise ValueError('aliased copy escaped')
        total['frames']+=1
    require(total['frames']==12 and total['faults']==12,'missing windows')
    print('PASS physical range isolation from tile clear through last deferred dispatch',dict(total))
    if total['zero stamp']:
        print('OPEN zero-stamp spot table needs ordered device import. Image history verified in recording only.')


if __name__=='__main__':
    main(*map(Path,sys.argv[1:]))
