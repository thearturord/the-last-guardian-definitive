# SPDX-License-Identifier: GPL-2.0-or-later
"""Join CPU samples to this process's scheduler jobs using only the two host clocks.

No graphics ordinal or shader timestamp is inferred here. A fence can stay
outstanding after actual shading. Never read overlapping samples as ms saved.
"""
import argparse
from collections import Counter, defaultdict
import json
from pathlib import Path

import frame_gaps as fg
from frame_gaps import overlap, require
import particle_path
import preflip
import scene_sleeps


def coverage(jobs, threads):
    ids = {ctx for (ctx,_),j in jobs.items() if j.get('thread','').startswith('vkb:Record')
           and threads.get(str(j['tid']))==j['thread']}
    require(len(ids)==1,'ambiguous recorder context')
    ctx, = ids
    seq = sorted((int(n),j) for (c,n),j in jobs.items()
                 if c==ctx and 'cs' in j and 'done' in j)
    require(seq and seq[-1][0]-seq[0][0]+1==len(seq),'incomplete interior fence')
    spans = []
    for _,j in seq:
        require(j.get('ring')=='gfx' and j['cs']<=j['run']<=j['done'] and
                threads.get(str(j['tid']))==j['thread'],'bad graphics job')
        spans.append((j['run'],j['done']))
    spans.sort()
    begin = spans[0][1]
    end = spans[-1][0]
    for (c,_),j in jobs.items():
        if c!=ctx or ('cs' in j and 'done' in j):
            continue
        if 'done' in j:
            begin = max(begin,j['done'])
        elif 'run' in j:
            end = min(end,j['run'])
    require(begin<end,'no complete interval')
    return begin,end,spans


def measure(frames,spans,cpu,samples):
    costs, hits, exposed, outside = [],Counter(),Counter(),Counter()
    for a,b,reply,work in frames:
        before = reply-a
        busy = overlap(a,reply,spans)
        tail = overlap(reply,b,spans)
        l,r,tid = work
        require(reply<=b and l<=r<=reply,'out of order')
        costs.append(dict(period=b-a, before=before, tail=b-reply, busy=busy+tail,
                          gap_before=before-busy,gap_tail=b-reply-tail,
                          scene_wall=r-l,scene_running=overlap(l,r,cpu[tid])))
        for t,scope,step in samples:
            if not a<=t<b:
                continue
            if t<reply:
                if scope=='transparent':
                    outside[step]+=1
                continue
            label = 'particle/'+step if scope=='transparent' else scope
            hits[label]+=1
            if not any(start<=t<stop for start,stop in spans):
                exposed[label]+=1
    return dict(times=particle_path.average(costs),all_tail=hits,uncovered=exposed,
                earlier_particles=outside)


def analyze(folder,profile,scheduler,kb,library,probe):
    proof = particle_path.analyze(folder,profile)
    data = json.loads((folder/'crossover.json').read_text())
    capture = json.loads((folder/'gap.json').read_text())
    require(capture['rc']==0,'kernel capture failed')
    states = defaultdict(list)
    jobs,cal,cpu = fg.kernel(scheduler,capture,states)
    with scheduler.open() as stream:
        wakes = scene_sleeps.wakeups(stream,cal['offset_ms'],capture['threads'])
    blocked = scene_sleeps.split(states,wakes)
    begin,end,spans = coverage(jobs,capture['threads'])
    _,_,events = fg.timeline(profile/'log'/('timeline_'+folder.name+'.bin'))
    render, = set(events['render'])
    require(capture['cpu_rc'][str(render)]==0,'render sampling failed')
    resolver = preflip.Resolver(folder,kb,library,probe)
    samples = []
    for t,stack in preflip.samples((folder/f'cpu-{render}.bin').read_bytes()):
        names = [resolver.resolve(ip-(i>0))[1] for i,ip in enumerate(stack)]
        samples.append((t,preflip.category(names,preflip.SCOPES),
                        preflip.category(names,preflip.STEPS)))
    require(samples and samples[0][0]<begin<end<samples[-1][0],'partial samples')
    workers = [(l,r,h) for l,r,h,name in events['workers'] if name.endswith(' Task:SceneDraw')]
    result = dict(name=folder.name,library=proof['library'],clock=cal,modes={})
    requests = sorted((l,r) for l,r,k in events['wait',render] if k=='0x800c546e9')
    for arm,lo,hi,_ in particle_path.windows(data):
        flips = sorted(t for t,_,_ in events[3] if max(lo,begin)<t<min(hi,end))
        intervals = [(l,r,r,render,None,None) for l,r in zip(flips,flips[1:])]
        hands = []
        preflip.handoffs(events,intervals,points_out=hands,graphics_only=True)
        frames = []
        for (a,b,*_),h in zip(intervals,hands,strict=True):
            work = preflip.single_job(workers,h['SceneDraw'],h['ComputeFrame'])
            if work[0]>=begin:
                frames.append((a,b,h['reply'],work))
        row = measure(frames,spans,cpu,samples)
        sleeps = Counter()
        during = Counter()
        for a,b,reply,work in frames:
            l,r,tid = work
            sleeps.update(scene_sleeps.durations(work,blocked,overlap(l,r,cpu[tid])))
            for left,right in requests:
                x,y = max(l,left),min(r,right)
                if x<y:
                    on = overlap(x,y,cpu[tid])
                    during['running'] += on
                    during.update(scene_sleeps.durations((x,y,tid),blocked,on))
        row['scene_during_request'] = {k:v/len(frames) for k,v in during.items()}
        row['off_cpu_ms'] = {k:v/len(frames) for k,v in sleeps.items()}
        result['modes'][str(arm)] = row
    return result


if __name__=='__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    for key in ('folder','profile','scheduler','kb','library','probe'):
        parser.add_argument(key,type=Path)
    print(json.dumps(analyze(**vars(parser.parse_args())),indent=2))
