# SPDX-License-Identifier: GPL-2.0-or-later
"""Intersect recorded job intervals with calibrated GPU work. Unstamped time includes presentation and staging."""
from collections import Counter
import argparse
import json
from pathlib import Path
import release_audit as r


def measure(events):
    begin={}
    marks=[]
    flips=[]
    threads=Counter()
    gpu=set()
    jobs=0
    for t,a,b,c,i,k,h,_ in events:
        if k==r.BEGIN and i:
            if i in begin or not h:
                raise ValueError('duplicate job or missing thread')
            begin[i]=(t,h)
        elif k==r.END and i in begin:
            start,worker=begin.pop(i)
            if worker!=h or start>t:
                raise ValueError('inconsistent recording interval')
            marks.extend([(start,h,1),(t,h,-1)])
            jobs+=1
        elif k==r.GPU:
            if a in gpu or not 0<b<=c:
                raise ValueError('invalid GPU interval')
            gpu.add(a)
            marks.extend([(b,0,1),(c,0,-1)])
        elif k==r.FLIP:
            flips.append(t)
    if len(flips)<5 or not gpu or not jobs or any(t<flips[-2] for t,_ in begin.values()):
        raise ValueError('incomplete trace')
    # Ignore the first/last interval at the edges of the capture.
    start,end=flips[1],flips[-2]
    frames=len(flips)-3
    if end<=start:
        raise ValueError('invalid flips')
    last=start
    totals=Counter()
    marks.append((end,0,0))  # Close even if no work ran at the last interior flip.
    for t,h,delta in sorted(marks):
        clipped=min(end,max(start,t))
        if clipped>last:
            active=sum(v>0 for key,v in threads.items() if key)
            totals[active,threads[0]>0]+=clipped-last
            last=clipped
        threads[h]+=delta
    if last!=end or not any(n and v for (n,_),v in totals.items()) or not any(g and v for (_,g),v in totals.items()):
        raise ValueError('missing interior coverage')
    def ms(predicate):
        return sum(dt for (n,g),dt in totals.items() if predicate(n,g))/frames/1e6
    return dict(frames=frames,interval_ms=(end-start)/frames/1e6,
                recording_ms=ms(lambda n,g:n),multiple_threads_ms=ms(lambda n,g:n>=2),
                gpu_stamped_ms=ms(lambda n,g:g),gpu_and_recording_ms=ms(lambda n,g:n and g),
                unstamped_recording_ms=ms(lambda n,g:n and not g))


if __name__=='__main__':
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('trace',type=Path)
    print(json.dumps(measure(r.EVENT.iter_unpack(parser.parse_args().trace.read_bytes())),indent=2))
