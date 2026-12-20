# SPDX-License-Identifier: GPL-2.0-or-later
"""Predict a dependency anchor from prepared GPU bindings in Hold order.

No release, grant, clock, game submit or recorded access enters predict().
It selects a mandatory member of the retained external queue prefix. The
whole prefix remains required, including every opaque producer and wait.
"""
import argparse
from collections import Counter, defaultdict
from pathlib import Path
import json

import imports
import receipts
import release_audit as r
import versions as v

ALLOWED={r.ENQ,r.HOLD,v.PREPARED_USE,v.PREPARED}


def predict(events):
    jobs,prepared,inputs={},set(),defaultdict(list)
    writes=defaultdict(list)
    held=set()
    complete=set()
    draws={}
    parent={}
    for i,k,a,b,c in events:
        if k not in ALLOWED:
            raise ValueError('retrospective data entered the graph')
        if not i:
            continue
        if k==r.ENQ:
            if i in jobs:
                raise ValueError('duplicate job')
            jobs[i]=a&0xffffff
        if k==v.PREPARED_USE:
            if i in prepared or i in held:
                raise ValueError('late access')
            inputs[i].append(v.decode(a,b,c,{}))
        if k==v.PREPARED:
            if i in prepared or i in held or len(inputs[i])!=b:
                raise ValueError('unpaired access')
            prepared.add(i)
            if c==1:
                complete.add(i)
            if a:
                if a not in (1,2) or c!=1 or jobs.get(i)!=0:
                    raise ValueError('unsupported draw')
                draws[i]=a
        if k!=r.HOLD or i not in jobs:
            continue
        if i in held:
            raise ValueError('duplicate hold')
        held.add(i)
        if jobs[i]==v.DISPATCH and i in complete:
            # Positive overlaps only. No independence inferred for different
            # handles. Later oracle checks real uses and mapped alias ranges.
            for key,lo,hi,w in inputs.pop(i,()):
                if w and key[0]=='buffer':
                    writes[key].append((len(held),lo,hi,i))
        elif i in draws:
            hits=[]
            for key,lo,hi,w in inputs.pop(i,()):
                if w or key[0]!='buffer':
                    continue
                for rank,x,y,j in reversed(writes[key]):
                    if x<hi and y>lo:
                        hits.append((rank,j,key[1]))
                        break
            if hits:
                order=max(row[0] for row in hits)
                parent[i]=(max(hits)[1],
                           {h for rank,_,h in hits if rank==order})
    return draws,parent


def verify(raw, original=False):
    draws,parents=predict((i,k,a,b,c) for _,a,b,c,i,k,_,_ in r.EVENT.iter_unpack(raw) if k in ALLOWED)
    grant,release,added,admit,held,packet,native={},{},{},{},{},{},{}
    for n,(_,a,b,c,i,k,_,_) in enumerate(r.EVENT.iter_unpack(raw)):
        if not i:
            continue
        if k==r.HOLD:
            held[i]=n
        elif k==receipts.GRANT:
            grant[i]=(n,a,b)
        elif k==r.RELEASE:
            release[i]=n
        elif k==r.ADD:
            added[i]=(n,a)
        elif k==receipts.ADMITTED:
            if i in admit:
                raise ValueError('duplicate draw')
            admit[i]=(n,a,b,c)
        elif k==receipts.PACKET:
            packet[i]=(a,b)
        elif k==r.NATIVE:
            native[i]=a
    if not native or set(native)!={i for i in draws if i in added}:
        raise ValueError('unmatched native work')
    if original and admit:
        raise ValueError('expected external path')
    if not original and set(native)!={i for i in admit if i in added}:
        raise ValueError('wrong active path or fallback')
    counts=Counter()
    for i,tag in native.items():
        if i not in parents or draws[i]!=tag:
            raise ValueError('no prepared writer')
        j,handles=parents[i]
        if j not in grant or grant[j][1]!=0 or not held[j]<held[i]<grant[j][0]:
            raise ValueError('stale or absent external producer')
        if original:
            if grant[i][1:]!=grant[j][1:]:
                raise ValueError('cannot drop independent grant')
        else:
            when,actual,t,h=admit[i]
            if i in grant or actual!=j or t!=tag or h not in handles or not held[i]<when<grant[j][0]:
                raise ValueError('incorrect producer or double authority')
        if not grant[j][0]<release[j]<release[i] or not added[j]<added[i]:
            raise ValueError('escaped the external prefix')
        if added[j][1]>added[i][1] or packet.get(i)!=(added[i][1],tag):
            raise ValueError('missing or reversed packet')
        counts['camera' if tag==2 else 'spot']+=1
    if counts['camera']<40 or counts['spot']!=2*counts['camera']:
        raise ValueError('incomplete takeover')
    return dict(observation='old-grant comparison' if original else 'renderer admission',
                counts=counts,external_draw_grants=len(set(grant)&set(native)),
                unsubmitted_tail=len(set(draws)-set(native)))


if __name__=='__main__':
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('folder',type=Path)
    p.add_argument('--original',action='store_true')
    a=p.parse_args()
    raw,_=imports.load(a.folder)
    print(json.dumps(verify(raw,a.original),indent=2))
