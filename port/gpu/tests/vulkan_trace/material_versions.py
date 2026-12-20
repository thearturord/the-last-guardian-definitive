# SPDX-License-Identifier: GPL-2.0-or-later
"""Check physical CPU bytes at independently observed material publication points."""
from collections import Counter
import json
from pathlib import Path
import sys
from rows import require
from material_bindings import read


def main(frames,published,after,requests,dump):
    a,old=read(published)
    b,late=read(after)
    orders=[(x['memory_batches']['order'],x['memory_pass']['order'])
            for x in map(json.loads,frames.open()) if x.get('pass')=='gbuffer']
    require(len(orders)==12 and all(i<j for i,j in orders),'missing camera timeline')
    probes={tuple(map(int,line.split())) for line in requests.open()}
    require({f for f,p in probes}==set(range(12)),'incomplete frame set')
    samples={}
    for line in dump.open():
        t,f,p,h=line.split()
        t,f,p=int(t),int(f),int(p)
        require((f,p) in probes and (t,f,p) not in samples and len(h)==320,'invalid probe')
        samples[t,f,p]=bytes.fromhex(h)
    counts=Counter()
    for f,p in sorted(probes):
        k=(p,160)
        i,j=orders[f]
        stage,index,t,targets=('published',a[f],i,old[f]) if k in a[f] else (
            ('after',b[f],j,late[f]) if k in b[f] else
            ('next',a[f+1],orders[f+1][0],old[f+1]))
        require(k in index and len(index[k])==1,'missing or ambiguous identity')
        obj=next(iter(index[k]))
        value=targets[obj]
        require(samples.get((t,f,p))==value,'physical bytes differ at named moment')
        times=[u for u in range(i,t+1) if samples.get((u,f,p))==value]
        when='at publication' if i in times else 'by pass' if min(times)<=j else 'after pass'
        counts[stage,when,'same' if value==old[f][obj] else 'changed']+=1
    print(len(probes),'unique frame/address pairs',dict(counts))
    print('CPU snapshots only. No observation of the device read instant.')


if __name__=='__main__':
    main(*map(Path,sys.argv[1:]))
