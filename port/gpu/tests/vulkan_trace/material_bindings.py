# SPDX-License-Identifier: GPL-2.0-or-later
"""Match submitted 160-byte indexed reads to guest material publication.
Identity of a range is not proof of the contents seen by the GPU.
"""
from collections import Counter,defaultdict
import json
from pathlib import Path
import sys
from rows import require
from material_overlap import placed


def read(path):
    addresses=defaultdict(dict)
    objects=defaultdict(dict)
    for line in path.read_text().splitlines():
        f,obj,slot,addr,value=line.split()
        f,obj,slot,addr=map(int,(f,obj,slot,addr))
        block=bytes.fromhex(value)
        require(slot in (0,1) and len(block)<=160,'invalid material')
        require((obj,slot) not in objects[f],'duplicate object slot')
        objects[f][obj,slot]=block
        addresses[f].setdefault((addr,len(block)),set()).add((obj,slot))
    require(set(addresses)==set(range(12)),'incomplete sample')
    return addresses,objects


def main(root,published,after,requests=None):
    probes=set()
    a,old=read(published)
    b,late=read(after)
    bases=placed(root/'mappings.jsonl')
    with (root/'resolved.jsonl').open() as stream:
        rows=list(map(json.loads,stream))
    memory=rows.pop()['memory']
    counts=Counter()
    frame=0
    for i,(_,_,_,op,d) in enumerate(rows):
        if op=='DispatchIndirect' and d['offset']==12 and sum(
                x[3]=='CopyImageToBuffer' for x in rows[max(0,i-49):i])>=3:
            frame+=1
        if not op.startswith('Draw') or 'selected' not in d:
            continue
        for binding in d['descriptors']:
            if binding[0]!='STORAGE_BUFFER' or binding[3]!=160:
                continue
            _,key,off,n=binding
            m,base,length=memory[str(key)]
            if m not in bases:
                continue
            require(0<=off<=length-n and frame<12,'invalid material range')
            k=(bases[m]+base+off,n)
            if k in a[frame]:
                stage,ids,values='published',a[frame][k],old[frame]
            elif k in b[frame]:
                stage,ids,values='after',b[frame][k],late[frame]
            else:
                require(frame<11 and k in a[frame+1],'unmatched address')
                stage,ids,values='next sample only',a[frame+1][k],old[frame+1]
            require(len(ids)==1,'ambiguous identity')
            identity=next(iter(ids))
            probes.add((frame,k[0]))
            require(identity in old[frame],'unknown original')
            counts[stage]+=1
            if old[frame][identity]!=values[identity]:
                counts['changed bytes at '+stage]+=1
    require(frame==12 and counts['published'] and counts['after'],'missing reads')
    if requests:
        requests.write_text("".join(f"{f} {p}\n" for f,p in sorted(probes)))
    print(dict(counts))
    if counts['next sample only']:
        print('OPEN next-sample address alone cannot establish the version at draw time')


if __name__=='__main__':
    main(*map(Path,sys.argv[1:]))
