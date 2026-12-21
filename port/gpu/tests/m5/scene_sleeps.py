# SPDX-License-Identifier: GPL-2.0-or-later
"""Split descheduled worker time. Wake contexts identify leads, not causation."""
from bisect import bisect_left
from collections import Counter, defaultdict
import re
from frame_gaps import EVENT, require

STATUS = re.compile(r'\[\d+\]\s+(\S+)\s+[\d.]+: sched_wakeup:')
WORKER = re.compile(r'comm=workerThread\d+ pid=(\d+)\b')


def wakeups(lines, offset, threads):
    wakes = defaultdict(list)
    for line in lines:
        if 'sched_wakeup:' not in line or 'workerThread' not in line:
            continue
        ev = EVENT.match(line)
        if not ev or not (target:=WORKER.match(ev[5])):
            continue
        worker = target[1]
        if not threads.get(worker,'').startswith('workerThread'):
            continue
        name = ev[1].strip()
        flags = STATUS.search(line)
        if not flags or len(flags[1])<3 or flags[1][2]!='.':
            name = 'interrupt'
        elif threads.get(ev[2])!=name:
            name = 'unverified'
        wakes[int(worker)].append((float(ev[3])*1000-offset,name))
    return {k:sorted(v) for k,v in wakes.items()}


def split(states,wakes):
    # Intervals from frame_gaps.kernel already use the scheduler pulse clock.
    result = defaultdict(list)
    for tid,spans in states.items():
        events = wakes.get(tid,[])
        for l,r,state in spans:
            if state.startswith('R'):
                result[tid].append((l,r,'runnable'))
                continue
            i = bisect_left(events,(l,))
            if i>=len(events) or events[i][0]>r or (i+1<len(events) and events[i+1][0]<=r):
                result[tid].append((l,r,'unknown'))
                continue
            at,name = events[i]
            result[tid].append((l,at,name))
            result[tid].append((at,r,'runnable'))
    return result


def durations(work,blocked,on_cpu):
    l,r,tid = work
    values = Counter()
    for a,b,name in blocked[tid]:
        if a>=r:
            break
        if b>l:
            values[name]+=min(r,b)-max(l,a)
    require(abs(sum(values.values())+on_cpu-(r-l))<.001,'incomplete worker history')
    return values
