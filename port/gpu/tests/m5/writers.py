# SPDX-License-Identifier: GPL-2.0-or-later
"""Find potential direct writers still unpublished when each tagged job was held.
Uses retrospective barrier declarations, never permission to reorder a job.
"""
from collections import Counter, defaultdict
from pathlib import Path
import argparse
import json
import release_audit as r
import receipts
from spans import ALL


def audit(raw, maps):
    tagged,queues,uses = {},{},defaultdict(set)
    work={}
    for _,h,b,e,i,k,_,_ in r.EVENT.iter_unpack(raw):
        if not i:
            continue
        if k==r.NATIVE:
            tagged[i]=h
        elif k==r.ENQ:
            queues[i]=(h>>8)&255
            work[i]=h&255
        elif k==r.USE and h:
            lo,hi=b&((1<<62)-1), ALL if e==ALL else e&((1<<63)-1)
            if (b>>62)&1:
                continue  # Images would need subresource identity.
            key=('handle',h)
            if h in maps:
                mem,base,size=maps[h]
                if not mem or lo>=size:
                    raise ValueError('bad mapping')
                key=('host',mem)
                lo,hi=base+lo,base+min(hi,size)
            if hi<=lo:
                raise ValueError('empty buffer use')
            uses[i].add((key,lo,hi,b>>63))
    pending=defaultdict(set)
    counts=defaultdict(Counter)
    for _,a,b,c,i,k,_,_ in r.EVENT.iter_unpack(raw):
        if k==receipts.GRANT and i in queues:
            pending[queues[i]].discard(i)
        if k!=r.HOLD or i not in queues:
            continue
        earlier=pending[queues[i]]
        if i not in tagged:
            if uses.get(i):
                earlier.add(i)
            continue
        group=counts[tagged[i]]
        group['jobs']+=1
        reads=defaultdict(list)
        for key,lo,hi,w in uses[i]:
            if not w:
                reads[key].append((lo,hi))
        writers=set()
        for other in earlier:
            for key,lo,hi,w in uses[other]:
                if w and any(lo<end and begin<hi for begin,end in reads.get(key,())):
                    writers.add(other)
                    break
        group['with_writer']+=bool(writers)
        group['writer_job_pairs']+=len(writers)
        group.update('work_'+str(work[j]) for j in writers)
    return dict(counts)


if __name__=='__main__':
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('capture',type=Path)
    parser.add_argument('folder',type=Path)
    args=parser.parse_args()
    def mappings(name):
        return {k: (m,o,n) for k,m,o,n in json.loads((args.folder/name).read_text())}
    maps=mappings('buffers-before.json')
    if maps!=mappings('windows.json'):
        raise ValueError('changed memory windows')
    print(json.dumps(audit(args.capture.read_bytes(),maps),sort_keys=True))
