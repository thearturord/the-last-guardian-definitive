# SPDX-License-Identifier: GPL-2.0-or-later
"""Predict upload-only cuts with no grants, submits, callbacks or recorded bindings.
Then require exact packets on the physical timeline and a completion witness.
"""
import argparse
from collections import Counter, defaultdict
from pathlib import Path
import json
import boundaries as bb
import imports
import release_audit as r
import receipts

RESOLVE, END_PACKET=3,52
LOCKED=1<<24
UNGATED=255
PROJECTION={r.ENQ,RESOLVE,r.FLIP,bb.SOURCE,bb.FROZEN,bb.PREPARED,r.HOLD}


def predict(events,*,split_unlocked=True):
    # Neither a flip nor a resolver-side unlocked Other job proves a
    # physical boundary. These are hypotheses. Check every member below.
    kinds,source,proof,draws={},{},{},set()
    batch=[]
    size=0
    stops=Counter()
    blocked=False
    proposals={}
    for _,a,b,c,i,k,_,_ in events:
        if k not in PROJECTION:
            raise ValueError('retrospective data entered predictor')
        if k==r.FLIP:
            batch=[]
            blocked=False
            size=0
        if not i:
            continue
        if k==r.ENQ:
            kinds[i]=a
        if k==bb.PREPARED and a:
            draws.add(i)
        if k==r.HOLD and i in draws:
            stops['game_draw_retained']+=1
        if k==RESOLVE:
            typ=kinds.get(i,0)
            # Unlocked work also occurs between two frozen transfers
            # without changing packets. Never split an intact prefix here.
            if split_unlocked and typ==(UNGATED<<8 | 4) and (
                    blocked or any(j not in proof for j in batch)):
                if batch:
                    stops['possible_restart']+=1
                batch=[]
                size=0
                blocked=False
            if (typ>>8)&255==UNGATED and typ&LOCKED and not typ&(1<<25):
                if typ&255!=bb.UPLOAD:
                    blocked=True
                batch.append(i)
        if k==bb.SOURCE:
            if not a or not b or c not in (0,1) or i in source:
                raise ValueError('bad source')
            source[i]=(a,b)
        if k!=bb.FROZEN:
            continue
        if (not a or b not in bb.SIZES|bb.PREFIX_SIZES or i in proof or
                i not in source or not batch or batch[-1]!=i or
                kinds[i]&0xffffff != (UNGATED<<8 | bb.UPLOAD)):
            raise ValueError('invalid publication')
        proof[i]=(a,b,c)
        if blocked or any(j not in proof for j in batch):
            blocked=True
            stops['unsafe_prefix']+=1
            continue
        size+=b
        if size>1048576:
            blocked=True
            stops['oversize']+=1
        elif b==1920 or size>=524288 or len(batch)>=8:
            proposals[i]=tuple(batch)
            batch=[]
            size=0
    return proposals,proof,stops


def verify(raw,mode,completed):
    if mode not in ('check','reject','1'):
        raise ValueError('unsupported mode')
    predicted,proof,stops=predict(e for e in r.EVENT.iter_unpack(raw) if e[5] in PROJECTION)
    original,_,_=predict((e for e in r.EVENT.iter_unpack(raw) if e[5] in PROJECTION),
                         split_unlocked=False)
    claims,groups,submits,inline,added={ },defaultdict(list),{}, {}, {}
    observations=defaultdict(set)
    granted=set()
    cuts=[]
    grant_times={}
    for n,(t,a,b,c,i,k,_,_) in enumerate(r.EVENT.iter_unpack(raw)):
        if k==r.ROUTE:
            raise ValueError('side lane')
        if k in (r.HOLD,r.RELEASE,receipts.GRANT):
            granted.add(i)
        if k==r.REACH:
            cuts.append((n,t))
        if k==r.ADD:
            if i and i in added:
                raise ValueError('duplicate add')
            groups[a].append(i)
            added[i]=(n,a)
        if k==r.USE:
            observations[i].add((a,b,c))
        if k==bb.INLINE:
            if i in inline or proof.get(i)!=(a,b,c):
                raise ValueError('payload changed')
            inline[i]=n
        if k==END_PACKET:
            if i in claims or a in grant_times or not i:
                raise ValueError('duplicate or missing cut')
            claims[i]=(a,b,c,n,t)
            grant_times[a]=n
        if k==r.SUBMIT:
            if a in submits:
                raise ValueError('duplicate physical submission')
            submits[a]=(n,t)
    if not predicted or not stops['game_draw_retained']:
        raise ValueError(f'no complete proposals or native draws: {stops}')
    if mode=='1' and claims.keys()!=predicted.keys():
        raise ValueError(f'proposal difference, absent {list(predicted.keys()-claims.keys())[:6]}, extra {list(claims.keys()-predicted.keys())[:6]}')
    if mode!='1' and claims:
        raise ValueError('observation or rejection sent work')
    active=Counter()
    for i,ids in predicted.items():
        total=sum(proof[j][1] for j in ids)
        for j in ids:
            handle,size,_=proof[j]
            write=1<<63
            if (j in granted or j not in added or j not in inline or added[j][0]>=inline[j]
                    or observations[j]!={(handle,write,write|size)}):
                raise ValueError('mutable, missing or queue-owned transfer')
        if mode!='1':
            continue
        stamp,count,size,position,t=claims[i]
        if (tuple(groups[stamp])!=ids or size!=total or count!=len(ids) or
                any(added[j][0]>=position for j in ids)):
            raise ValueError('unexpected packet member')
        if (not stamp or stamp>completed or stamp not in submits or
                any(inline[j]>=submits[stamp][0] for j in ids)):
            raise ValueError('missing completion or recording')
        next_cut=next((k for k,_ in cuts if k>position),None)
        active['sent_before_next_submit_reached']+=bool(next_cut and submits[stamp][0]<next_cut)
        active['jobs']+=count
        active['bytes']+=total
    return dict(proposals=len(predicted),sent=len(claims),retained=stops,physical=active,
                flip_only=len(original),restart_only=len(predicted.keys()-original.keys()),
                flip_only_missing=len(original.keys()-predicted.keys()))


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('folder',type=Path)
    parser.add_argument('mode',choices=('check','reject','1'))
    a=parser.parse_args()
    raw,_=imports.load(a.folder)
    start,finish=[imports.report(a.folder,k) for k in ('before','after')]
    if start['mode']!=finish['mode'] or finish['mode']!={'check':1,'1':2,'reject':3}[a.mode]:
        raise ValueError('wrong active mode')
    change={k:finish[k]-start[k] for k in finish}
    if not change['ready'] or change['completed']<=0:
        raise ValueError(f'no candidate or completion {change}')
    if change['sent']!=(change['ready'] if a.mode=='1' else 0):
        raise ValueError('inconsistent release counter')
    if change['refused']!=(change['ready'] if a.mode=='reject' else 0):
        raise ValueError('inconsistent refusal')
    result=verify(raw,a.mode,finish['completed'])
    print(json.dumps(dict(window=change,audit=result),indent=2))


if __name__=='__main__':
    main()
