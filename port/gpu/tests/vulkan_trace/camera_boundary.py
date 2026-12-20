# SPDX-License-Identifier: GPL-2.0-or-later
"""L3 cut at deferred A. Reconcile SPIR-V camera compute footprints with
downstream device bindings, including indirect reads and next-frame reuse.
Requires matching camera_compute.sh and verify_private.sh artifacts. Host
uploads and the history of attachments are checked separately there.
"""
from collections import Counter, defaultdict
from pathlib import Path
import json
import sys
from camera_compute import physical
from host_access import allocations
from rows import require


def meet(a,b):
    return a[0]==b[0] and a[1]<b[2] and b[1]<a[2]


def check(window,uses,imports):
    # The only declared buffer producers of deferred lighting among the camera
    # compute nodes are tile clear, cull and populate, in that order. No image
    # input of lighting may be written by camera compute here.
    clear,cull,populate=window[-3:]
    expected=Counter([(clear,*imports['indirect']),
                      (cull,*imports['indirect']),(cull,*imports['lists']),
                      (populate,*imports['lights']),(populate,*imports['probes'])])
    observed=Counter()
    for seq,slot,write,*r in uses:
        require(seq in window,'out of frame')
        if write and any(meet(r,x) for x in imports.values()):
            observed[seq,*r]+=1
    require(expected==observed,'opaque producer mismatch')
    return sum(observed.values())


def main(root,output=None):
    with (root/'resolved.jsonl').open() as f:
        rows=list(map(json.loads,f))
    meta=rows.pop()
    require(len(meta['queues'])==1,'unknown queue order')
    memory=meta['memory']
    exposed=allocations(root/'mappings.jsonl')[1]
    incoming=defaultdict(list)
    for line in (root/'compute-uses.txt').read_text().splitlines():
        frame,*row=map(int,line.split())
        incoming[frame].append(row)
    require(set(incoming)==set(range(12)),'incomplete compute evidence')
    previous=set()
    readers=[]
    hazards=[]
    total=Counter()
    for i,(seq,_,_,op,a) in enumerate(rows):
        if op!='DispatchIndirect' or a['offset']!=12 or sum(
                x[3]=='CopyImageToBuffer' for x in rows[max(i-49,0):i])<3:
            continue
        f=total['frames']
        uses=incoming[f]
        first=min(u[0] for u in uses)
        before=rows[i-(seq-first):i]
        require(before and before[0][0]==first and before[-1][0]==seq-1,'gap')
        window=[s for s,_,_,o,_ in before if o.startswith('Dispatch')]
        # A dropped binding, including a read, invalidates the interval.
        expected=Counter((s,*physical(memory,d)) for s,_,_,o,b in before
                         if o.startswith('Dispatch') for d in b['descriptors'])
        require(expected==Counter((s,*r) for s,_,_,*r in uses),'missing compute range')
        passes=[x[4] for x in rows[i:i+100] if x[3].startswith('Dispatch')][:3]
        require(len(passes)==3 and passes[1]['buffer']==a['buffer'] and
                passes[1]['offset']==0 and 'buffer' not in passes[2],'indirect mismatch')
        imports={'indirect':physical(memory,('INDIRECT_BUFFER',a['buffer'],0,24))}
        for j,b in enumerate(passes):
            for d in b['descriptors']:
                r=physical(memory,d)
                if r[0] not in exposed:
                    imports[tuple(d)]=r
            buf=[physical(memory,d) for d in b['descriptors'] if d[0]=='STORAGE_BUFFER']
            if j==0:
                imports['lists'],imports['lights']=buf[0],buf[3]
            elif j==1:
                require(buf[0]==imports['lists'] and buf[4]==imports['lights'],'changed tile input')
            else:
                imports['probes']=buf[3]
        require(len(set(imports[n] for n in ('indirect','lists','lights','probes')))==4,
                'collapsed tile storage')
        require(all(r[0] not in exposed for r in imports.values()),'mapped tile input')
        total['producers']+=check(window,uses,imports)
        # One early shader could use a different key over the same allocation.
        # This control deliberately aliases only one byte.
        m,x,y=imports['lists']
        for bad in (uses+[[window[0],0,1,m,y-1,y+1]],
                    [u for u in uses if u[0]!=window[-3]]):
            try:
                check(window,bad,imports)
            except ValueError as exc:
                require(str(exc)=='opaque producer mismatch','wrong rejection')
                total['caught']+=1
            else:
                raise ValueError('bad producer escaped')
        # Treat the gap between the capture bursts as unknown rather than
        # labelling it a consecutive frame. No concurrent queue inference.
        if f%6:
            total['adjacent pairs']+=1
            total['previous frame overlaps']+=sum(w and any(meet(r,v) for v in previous)
                    for _,_,w,*r in uses)
            for writer,_,write,*dst in uses:
                if write:
                    for reader,is_arg,r in readers:
                        if meet(dst,r):
                            hazards.append((f,reader,writer,is_arg,*r,*dst))
        readers=[]
        for j,b in enumerate(passes):
            for d in b['descriptors']:
                r=physical(memory,d)
                if r[0] not in exposed and d[0]=='STORAGE_BUFFER':
                    readers.append((j,0,r))
            if j<2:
                readers.append((j,1,physical(memory,('INDIRECT_BUFFER',b['buffer'],b['offset'],12))))
        previous=set(imports.values())
        total['bindings']+=len(uses)
        total['dispatches']+=len(window)
        total['frames']+=1
    require(total['frames']==12 and total['adjacent pairs']==10,'missing window')
    require(len({(f,w,m,x,y) for f,_,w,_,_,_,_,m,x,y in hazards})==
            total['previous frame overlaps'],'missing downstream use')
    if output:
        output.write_text(''.join(' '.join(map(str,h))+'\n' for h in hazards))
    print('PASS deferred device inputs against camera compute',dict(total))
    print('Overlaps need original inter-frame ordering. This does not authorize concurrent execution.')


if __name__=='__main__':
    main(*map(Path,sys.argv[1:]))
