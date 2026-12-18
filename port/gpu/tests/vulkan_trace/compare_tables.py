# SPDX-License-Identifier: GPL-2.0-or-later
"""Compare the lighting plan to transfer destinations independently observed by tables.py.
Use the same recording for check.sh, indexed.sh and TLG_TEST_TABLE_WRITES=1 deferred.sh.
Only the four table writes consumed by the first six dispatches are in this graph.
"""
from collections import Counter, defaultdict
from pathlib import Path
import json
import sys
from rows import require


def check(dataset, trace, verdict):
    frames=defaultdict(list)
    for line in (dataset/'dispatches.jsonl').open():
        d=json.loads(line)
        if 'whole' in d:
            frames[d['whole']['frame']].append(d)
    require(set(frames)==set(range(12)), 'expected 12 frames')
    observed=Counter()
    origins={}
    for line in (trace/'transfers.txt').open():
        frame,step,slot,key,offset,n=map(int,line.split())
        if step>=6:
            continue
        d=frames[frame][step]
        addr,size,*_=d['bindings'][slot]
        require(addr and size==n and origins.setdefault(key,addr-offset)==addr-offset,'unresolved binding')
        observed[frame,addr,n]+=1
    planned=Counter(tuple(map(int,line.split()[1:])) for line in verdict.open() if line.startswith('table-write '))
    require(len(observed)==48 and observed.total()==48,'table coverage')
    require(observed==planned,('missing or extra declarations',list((observed-planned).items())[:3],
                               list((planned-observed).items())[:3]))
    print('PASS 48 table writes matched by frame, guest address and size')


if __name__=='__main__':
    check(*map(Path,sys.argv[1:]))
