# SPDX-License-Identifier: GPL-2.0-or-later
"""Join submitted table writes and dispatches to backend leases.
One graphics timeline only. No credit for two events at similar times.
"""
from collections import defaultdict, Counter
import json
from pathlib import Path
import sys
from rows import events, require


def match(b,signal):
    require(signal>0 and b['held'] and b['submit']==b['release']==signal,
            'wrong release')
    require(b['completed']>=signal,'early completion')


def run(dataset,root):
    submitted=events(root)[0]
    rows=list(map(json.loads,(root/'resolved.jsonl').open()))
    require(len(rows.pop()['queues'])==1,'multiple queues')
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
                totals['reads']+=1
            totals['dispatches']+=1
        require(len(versions)==4 and not seen.intersection(versions),'stale table')
        seen.update(versions)
        totals['deferred spans multiple releases']+=values[3]!=values[5]
        totals['frames']+=1
    require(len(sem)==1 and totals['frames']==12 and totals['reads']==96,'missing coverage')
    print('PASS physical table identities and dispatch releases',dict(totals))


if __name__=='__main__':
    run(*map(Path,sys.argv[1:]))
