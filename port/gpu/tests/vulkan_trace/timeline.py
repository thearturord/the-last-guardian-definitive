# SPDX-License-Identifier: GPL-2.0-or-later
"""Join submitted table writes and dispatches to backend leases.
One graphics timeline only. No credit for two events at similar times.
"""
from collections import defaultdict, Counter
import json
from image_alias import exclude_images
from pathlib import Path
import sys
from rows import events, require


def match(b,signal):
    require(signal>0 and b['held'] and b['submit']==b['release']==signal,
            'wrong release')
    require(b['completed']>=signal,'early completion')


def uninterrupted(rows,memory,target,uses):
    # tables.py checks the producer to first consumer. Continue through
    # every later use, including a change of submission. No sampling.
    def span(k,off,size):
        alloc,start,n=memory[str(k)]
        if size==2**64-1:
            size=n-off
        require(alloc and 0<=off<off+size<=n,'invalid buffer span')
        return alloc,start+off,start+off+size
    m,lo,hi=span(*target)
    def exclude(k,off,n):
        mm,a,b=span(k,off,n)
        require(mm!=m or a>=hi or b<=lo,'intervening table access')
    first,last=min(uses),max(uses)
    require(rows[last][0]-rows[first][0]==last-first,'missing table history')
    for j in range(first,last+1):
        op,a=rows[j][3:]
        exclude_images(op,a,memory,(m,lo,hi))
        if op=='UpdateBuffer':
            exclude(a['dstBuffer'],a['dstOffset'],a['dataSize'])
        elif op=='FillBuffer':
            exclude(a['dstBuffer'],a['dstOffset'],a['size'])
        elif op=='CopyBuffer':
            for r in a['pRegions']:
                exclude(a['dstBuffer'],r['dstOffset'],r['size'])
        elif op=='CopyImageToBuffer':
            exclude(a['dstBuffer'],0,2**64-1)
        elif op.startswith(('Draw','Dispatch')):
            require(not a['sets'],'unresolved late descriptor')
            buffers=[x for x in a['descriptors'] if 'BUFFER' in x[0]]
            for slot,x in enumerate(buffers):
                require(x[0]=='STORAGE_BUFFER','unexpected late binding')
                if j in uses and slot==uses[j]:
                    require(tuple(x[1:])==target,'wrong table range')
                else:
                    exclude(*x[1:])
        else:
            require(op in ('BeginRendering','EndRendering','ClearDepthStencilImage',
                           'ClearColorImage','CopyImage','CopyBufferToImage','BlitImage'),
                    'unknown late command '+op)


def run(dataset,root):
    submitted=events(root)[0]
    rows=list(map(json.loads,(root/'resolved.jsonl').open()))
    meta=rows.pop()
    require(len(meta['queues'])==1,'multiple queues')
    frames=defaultdict(list)
    for d in map(json.loads,(dataset/'dispatches.jsonl').open()):
        if 'whole' in d:
            frames[d['whole']['frame']].append(d)
    require(set(frames)==set(range(12)),'frame coverage')
    sem=set()
    seen=set()
    totals=Counter()
    def value(j):
        _,sub,when,_,_=rows[j]
        later,s,v=submitted[sub]
        require(later>when,'submitted before recorded')
        sem.add(s)
        return v
    for i,(_,_,_,kind,a) in enumerate(rows):
        if kind!='DispatchIndirect' or a['offset']!=12 or sum(
                x[3]=='CopyImageToBuffer' for x in rows[max(i-49,0):i])<3:
            continue
        frame=totals['frames']
        ops=[j for j in range(max(0,i-120),min(len(rows),i+160))
             if rows[j][3].startswith('Dispatch')]
        k=ops.index(i)
        jobs=ops[k-3:k+3]
        require(len(jobs)==6 and len(frames[frame])==8,'job coverage')
        values=[value(j) for j in jobs]
        require(values==sorted(values),'timeline regressed')
        versions={}
        consumers=defaultdict(dict)
        for j,d in zip(jobs,frames[frame][:6],strict=True):
            whole=d['whole']
            b=whole['device_borrow']
            tick=value(j)
            match(b,tick)
            for broken,why in [(dict(b,release=tick+1),'wrong release'),
                               (dict(b,completed=tick-1),'early completion')]:
                try:
                    match(broken,tick)
                except ValueError as e:
                    require(str(e)==why,'unexpected failure')
                    totals['faults']+=1
                else:
                    raise ValueError('fault escaped')
            buffers=[x for x in rows[j][4]['descriptors'] if x[0]=='STORAGE_BUFFER']
            held={slot:(key,stamp) for typ,slot,key,stamp,ok in b['rows'] if typ=='buffer' and ok}
            for slot,serial,pub,rec,private in whole['upload_versions']:
                _,key,off,n=buffers[slot]
                address,size,w,actual=d['bindings'][slot]
                require(n==size and not w and pub==rec==actual and private,'unfrozen input')
                identity=(address,held[slot],key,off,n,actual)
                require(versions.setdefault(serial,identity)==identity,'table identity changed')
                require(j not in consumers[serial],'duplicate consumer')
                consumers[serial][j]=slot
                totals['reads']+=1
            totals['dispatches']+=1
        require(len(versions)==4 and not seen.intersection(versions),'stale table')
        for serial,uses in consumers.items():
            target=versions[serial][2:5]
            uninterrupted(rows,meta['memory'],target,uses)
            if len(uses)<2:
                continue
            totals['reused']+=1
            totals['cross release']+=value(min(uses))!=value(max(uses))
            # Insert a word write via a distinct handle, keeping both consumers.
            key,off,n=target
            alloc,start,_=meta['memory'][str(key)]
            altered=dict(meta['memory'],alias=(alloc,start+off,n))
            first,last=min(uses),max(uses)
            injected=[x.copy() for x in rows[first:last+1]]
            injected.insert(1,rows[first][:3]+['UpdateBuffer',dict(dstBuffer='alias',dstOffset=n-4,dataSize=4)])
            for seq,x in enumerate(injected):
                x[0]=seq
            shifted={j-first+int(j>first):slot for j,slot in uses.items()}
            try:
                uninterrupted(injected,altered,target,shifted)
            except ValueError as e:
                require(str(e)=='intervening table access','wrong alias rejection')
                totals['aliases refused']+=1
            else:
                raise ValueError('late alias escaped')
            # An independent image name straddles the last word.
            altered['image-alias']=(alloc,start+off+n-4,8)
            injected[1][3:]=['ClearColorImage',dict(image='image-alias')]
            try:
                uninterrupted(injected,altered,target,shifted)
            except ValueError as e:
                require(str(e)=='image overlaps table','wrong image alias rejection')
                totals['image aliases refused']+=1
            else:
                raise ValueError('image alias escaped')
            altered['image-alias']=(alloc,start+off+n,8)
            uninterrupted(injected,altered,target,shifted)
        seen.update(versions)
        totals['deferred spans multiple releases']+=values[3]!=values[5]
        totals['frames']+=1
    require(len(sem)==1 and totals['frames']==12 and totals['reads']==96,'missing coverage')
    require(totals['reused']==totals['aliases refused']==36,'repeated table coverage')
    print('PASS physical table identities and dispatch releases',dict(totals))


if __name__=='__main__':
    run(*map(Path,sys.argv[1:]))
