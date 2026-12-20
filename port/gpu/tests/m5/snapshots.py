# SPDX-License-Identifier: GPL-2.0-or-later
"""Check the binding that was recorded independently of the original hazard ranges."""
import argparse
from collections import Counter, defaultdict
from pathlib import Path
import json

import handoff as h
import imports
import release_audit as r
import versions as v

READ, BIND = 62, 63
INDEX=(1<<32)-1
OFFSET=(1<<63)-1
POSE={'b5a91460','bdcd8c92','46e97de8','54e22353','dca25e50','06b8f121','a2f5a6cc'}
SIZES={'54b67dbe':{48},'c47e2cf0':{32},'cda6fb39':{32},'1d99a308':{32,288},
       'ee29a0b1':{32,608},'eb218825':{32,1456},'a3c4525b':{32,64,1456}}


def check_binding(mode, program, source, plan, actual):
    (kind,handle),lo,hi,write=source
    pose,equal,address,size=plan
    active,dest,offset=actual
    if mode not in ('check','1','reject') or kind!='buffer' or write or not handle or not address:
        raise ValueError('invalid source')
    if pose:
        if program not in POSE or hi-lo!=4<<20 or not 0<size<=hi-lo or size%64:
            raise ValueError('invalid pose')
    elif size!=hi-lo or size not in SIZES.get(program,set()):
        raise ValueError('invalid immutable input')
    if equal!=(mode!='reject'):
        raise ValueError('source changed or failed negative control')
    if active!=(mode=='1'):
        raise ValueError('wrong recording path')
    if active:
        if not dest or dest==handle or offset%16:
            raise ValueError('did not bind an aligned private slice')
    elif (dest,offset)!=(handle,lo):
        raise ValueError('original binding was not preserved')


def report(raw,ring,mode):
    cuts,programs={},{}
    decl=defaultdict(list)
    reads,issued,asks,versions={},{},{},{}
    stages=defaultdict(int)
    def put(table,key,value):
        if key in table:
            raise ValueError('duplicate evidence')
        table[key]=value
    for _,a,b,c,i,k,_,_ in r.EVENT.iter_unpack(raw):
        if not i:
            continue
        key=i,a&INDEX
        if k==v.PREPARED_USE:
            decl[i].append(v.decode(a,b,c,{}))
        elif k==r.HOLD:
            stages[i]=1
        elif k==h.READ:
            put(asks,key,b)
        elif k==h.VERSION:
            put(versions,key,a>>32)
        elif k==READ:
            if stages[i]!=1:
                raise ValueError('outside held interval')
            put(reads,key,(bool(a>>62&1),bool(a>>63),b,c))
        elif k==h.CUT:
            put(cuts,i,a)
            stages[i]=2
        elif k==r.BEGIN:
            stages[i]=3
        elif k==BIND:
            if stages[i]!=3:
                raise ValueError('binding outside recording')
            put(issued,key,(bool(a>>63),b,c))
        elif k==r.END:
            stages[i]=4
        elif k==v.CHECKED and not (a>>25&1):
            programs[i]=f'{c:08x}'
    if reads.keys()!=issued.keys() or not reads:
        raise ValueError('missing snapshot trace')
    counts,classes,poses=Counter(),Counter(),defaultdict(set)
    blocks=defaultdict(set)
    for (i,j),plan in reads.items():
        key=i,j
        if stages[i]!=4 or i not in cuts or j>=len(decl[i]) or versions.get(key)!=h.UNKNOWN:
            raise ValueError('missing original declaration or version')
        src=decl[i][j]
        address=asks[key]
        if address!=plan[2] or h.ring_read(ring,address,src[1],src[2])=='unidentified':
            raise ValueError('not the frame ring')
        check_binding(mode,programs[i],src,plan,issued[key])
        counts['bound_private' if issued[key][0] else 'bound_original']+=1
        classes[programs[i]]+=1
        counts['equal' if plan[1] else 'different']+=1
        if plan[0]:
            poses[cuts[i],address].add((plan[3],issued[key]))
            counts['matrices']+=1
        else:
            blocks[cuts[i]].add((address,plan[3]))
            counts['small']+=1
    # Look for missing copies using the original reads, independent of the
    # snapshot log. A different program is never admitted on a size match.
    for (i,j),flags in versions.items():
        if flags!=h.UNKNOWN or i not in programs:
            continue
        (kind,_),lo,hi,write=decl[i][j]
        name=programs[i]
        candidate=(name in POSE and hi-lo==4<<20) or hi-lo in SIZES.get(name,set())
        if candidate and not write and kind=='buffer' and h.ring_read(ring,asks[i,j],lo,hi)!='unidentified':
            if (i,j) not in reads:
                raise ValueError(f'no snapshot for {name} job {i} index {j}')
    if any(len(s)!=1 for s in poses.values()) or len(poses)<40 or len(blocks)<40:
        raise ValueError('pose not shared or insufficient data')
    return dict(counts=counts,programs=classes,poses=len(poses),
                pose_bytes=Counter(next(iter(s))[0] for s in poses.values()),
                small_ranges=Counter(len(s) for s in blocks.values()))


if __name__=='__main__':
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('folder',type=Path)
    parser.add_argument('mode',choices=('check','1','reject'))
    opt=parser.parse_args()
    print(json.dumps(report(imports.load(opt.folder)[0],h.ring_info(opt.folder),opt.mode),indent=2))
