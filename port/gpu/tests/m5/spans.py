# SPDX-License-Identifier: GPL-2.0-or-later
"""Export the observed native ranges and their last users for Flights.
A trace only exposes declared uses. Device allocation identity is available
for the stable host import windows. All other identities are handle-only.
No addresses are persisted in the compact output.
"""
from collections import Counter, defaultdict
from pathlib import Path
import argparse
import json
import release_audit as r
from receipts import COMPLETE

ALL=(1<<64)-1


def intervals(spans):
    # Split into disjoint ranges using the start and end of every declaration.
    # Return the latest timeline from any job overlapping a native range.
    edges=defaultdict(list)
    for begin,end,value,tag in set(spans):
        edges[begin].append((value,tag,1))
        edges[end].append((value,tag,-1))
    users,native=Counter(),Counter()
    left=None
    for right in sorted(edges):
        if native:
            yield left,right,min(native),max(users)
        for v,tag,delta in edges[right]:
            users[v]+=delta
            if not users[v]: del users[v]
            if tag:
                native[v]+=delta
                if not native[v]: del native[v]
        left=right


def collect(raw,maps,prefix=False):
    native,values,complete={}, {}, set()
    counts=Counter()
    for _,a,b,c,i,k,_,_ in r.EVENT.iter_unpack(raw):
        if k==r.NATIVE and i:
            native[i]=a
        if k==r.ADD and i:
            values[i]=a
        if k==COMPLETE and a and not b:
            complete.add(a)
        if k==r.ROUTE:
            raise ValueError('single graphics timeline only')
    through=max(complete,default=0)
    spans=defaultdict(list)
    started=False
    for _,h,b,e,i,k,_,_ in r.EVENT.iter_unpack(raw):
        if k==r.FLIP: started=True
        if k!=r.USE: continue
        if prefix and i in values and values[i]>through:
            counts['outside_prefix']+=1
            continue
        if i not in values or not h:
            counts['unjoined_uses']+=1
            counts['unidentified_start' if not started and not i and h else 'missing_mapping']+=1
            continue
        image=(b>>62)&1
        lo=b&((1<<62)-1)
        hi=ALL if e==ALL else e&((1<<63)-1)
        if image:
            place=('image',h)
            lo,hi=0,1
        elif h in maps:
            mem,offset,n=maps[h]
            if lo>=n or not mem:
                counts['invalid_window']+=1
                continue
            place=('mapped',mem)
            lo,hi=lo+offset,min(hi,n)+offset
        else:
            place=('buffer',h)
        if hi<=lo or hi>ALL:
            counts['invalid_span']+=1
            continue
        tag=native.get(i,0)
        counts['uses']+=1
        if tag: counts['native_'+place[0]]+=1
        spans[place].append((lo,hi,values[i],tag))
    counts['tagged_jobs']=len(native)
    registered=set()
    for (kind,handle),rows in spans.items():
        if not any(t for _,_,_,t in rows): continue
        for lo,hi,first,last in intervals(rows):
            if last>through:
                counts['without_completion']+=1
                continue
            registered.add((kind,lo,hi,first,last,handle))
    counts['ranges']=len(registered)
    return counts,registered


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('capture',type=Path)
    parser.add_argument('folder',type=Path)
    parser.add_argument('--prefix',action='store_true',
                        help='isolate work up to the last observed graphics completion')
    a=parser.parse_args()
    def mappings(name):
        return {k: (m,o,n) for k,m,o,n in json.loads((a.folder/name).read_text())}
    maps=mappings('buffers-before.json')
    if maps!=mappings('windows.json'):
        raise ValueError('changed memory windows')
    counts,rows=collect(a.capture.read_bytes(),maps,a.prefix)
    ids={}
    with (a.folder/('prefix.txt' if a.prefix else 'ranges.txt')).open('w') as f:
        for kind,lo,hi,first,last,h in sorted(rows):
            ident=ids.setdefault((kind,h),len(ids)+1)
            print(ident,lo,hi,first,last,file=f)
            counts['range_'+kind]+=1
            if last>first: counts['cross_packet']+=1
    print(json.dumps(counts,sort_keys=True))
    return int(not rows or counts['invalid_window'] or counts['invalid_span'] or counts['missing_mapping'])


if __name__=='__main__':
    raise SystemExit(main())
