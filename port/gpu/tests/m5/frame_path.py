# SPDX-License-Identifier: GPL-2.0-or-later
"""Build a frame explorer from one M5 timepace run.

Pass the capture folder, profile containing log/, text from trace-cmd
report -N, read-only KB, matching library and probe, and JSON destination.
Times are ms except GPU charges in ns. Run frame_export.py with the HTML
destination and one or more reports, or a Perfetto JSON path and one report.
"""
import argparse
from bisect import bisect_right
from collections import Counter, defaultdict
import json
from pathlib import Path
from statistics import mean
import struct

from critical_jobs import Jobs
from frame_gaps import overlap, report, require
import preflip
import recorder_waits


class Tasks:
    """One dispatch per node per update. Some short jobs have no worker record."""
    def __init__(self, path):
        meta = json.loads(path.with_suffix('.json').read_text())
        require(meta['lost_events']==0,'dropped game events')
        raw = path.read_bytes()
        dispatch, pending, jobs, current = [], {}, [], {}
        for ns,a,b,k,h in struct.iter_unpack('<QQQII',memoryview(raw)[32:]):
            if k == 28 and b & 255 == 2:
                name = meta['names'].get(str(a),hex(a)).removeprefix('Task:')
                current[h] = (ns/1e6,a,name,[])
                dispatch.append(current[h])
            elif k == 28 and b & 255 == 4 and h in current:
                current[h][3].append(a)
            elif k == 25 and a >> 48 == 1000:
                pending[h] = (b/1e6,(b+(a & (2**48-1)))/1e6,h)
            elif k == 41 and h in pending:
                jobs.append((a,pending.pop(h)))
        dispatch.sort(key=lambda d:d[0])
        self.roots = [t for t,_,name,_ in dispatch if name=='OverlayScreenTick']
        self.updates = [{} for _ in self.roots]
        by_id = defaultdict(list)
        for t,node,name,deps in dispatch:
            idx = bisect_right(self.roots,t)-1
            if idx<0:
                continue
            u = self.updates[idx]
            require(node not in u, 'ambiguous task generation')
            u[node] = dict(t=t,name=name,deps=deps,jobs=[])
            by_id[node].append((t,u[node]))
        for node,span in jobs:
            rows = by_id[node]
            i = bisect_right(rows,span[0],key=lambda item:item[0])-1
            if i>=0:
                rows[i][1]['jobs'].append(span)

    def at(self, point, origin):
        i = bisect_right(self.roots,point['ComputeFrame'])-1
        require(i>=0, 'missing update')
        u = self.updates[i]
        end, = [k for k,v in u.items() if v['t']==point['ComputeFrame'] and v['name']=='ComputeFrame']
        trail = set()
        result = {}
        for n,v in u.items():
            spans = v['jobs']
            result[n] = dict(name=v['name'], dispatch=v['t']-origin, deps=v['deps'],
                start=min((s for s,e,h in spans),default=v['t'])-origin,
                end=max((e for s,e,h in spans),default=v['t'])-origin, count=len(spans))
        # Last *observed* worker finish on each declared incoming edge. Never
        # extrapolate zero-duration tasks, or include time after the scene post.
        while end is not None:
            require(end not in trail,'task cycle')
            trail.add(end)
            task = result[end]
            candidates = [p for p in task['deps'] if p in result and result[p]['count']
                          and result[p]['end'] <= task['dispatch']]
            end = max(candidates,key=lambda k:result[k]['end'],default=None)
            task['latest'] = end
        return result


def holes(seq):
    """Union overlapping kernel jobs before finding holes on this context."""
    last = None
    for j in sorted(seq,key=lambda j:j['run']):
        if last is not None and last < j['run']:
            yield last,j['run'],j
        last = max(last or j['done'],j['done'])


def split(left,right,submit,flip,begin,end,decision):
    """Chronological, mutually exclusive bins. Only charge recording of the NEXT head."""
    cut = left
    for t,reason in [(flip,'before flip'),(decision,'release decision'),
                     (begin,'before record'),(end,'record next batch'),(submit,'before ioctl')]:
        stop = max(cut,min(t,right,submit))
        if stop > cut:
            yield cut,stop,reason
        cut = stop
    if cut < right:
        yield cut,right,'after ioctl'


def local_frame(interval, hand, tracks, events, tasks, detail, gaps):
    a,b,flip,tid,_,row = interval
    seq = tracks['seq']
    block = [j for j in seq if a<=j['run']<=b]
    require(block[0]['run']==a and block[-1]['run']==b,'head lookup')
    v,w = block[0]['value'],block[-1]['value']
    head,after = (tracks['heads'][m] for m in (v,w))
    begin,end,dec = (after[k]/1e6 for k in ('begin','end','decision'))
    queue, blanks, bins = [], [], Counter()
    require(dec<=begin<=end,'unexpected record order')
    for j in block[:-1]:
        val = j.get('value')
        entry = dict(thread=j['thread'], value=val, submit=j['cs']-a,
                     start=j['run']-a, end=j['done']-a)
        if val:
            entry['gpu'] = [t-a for t in tracks['commands'][val]]
        queue.append(entry)
    spans = tracks['running'][tid]
    waits = [(l,r,site) for l,r,site in events['wait',tid] if l<b and r>a]
    for lo,hi,j in gaps:
        if hi<=a or lo>=b:
            continue
        for l,r,reason in split(max(a,lo),min(b,hi),j['cs'],flip,begin,end,dec):
            val = j.get('value')
            bins[reason] += r-l
            blanks.append(dict(start=l-a,end=r-a,phase=reason,
                    target=val or j['thread'],cpu=overlap(l,r,spans),
                    other=overlap(l,r,tracks['others'])))
    require(abs(sum(bins.values())-row['empty'])<1e-4 and
            abs(bins['before flip']-row['before_flip'])<1e-4 and
            abs(bins['after ioctl']-row['after_ioctl'])<1e-4,'frame does not balance')
    bins['occupied'] = b-a-row['empty']
    row['scene_wait_exposed'] = row['pre_flip_wait_0x800c546e9']
    row['flip_wait_exposed'] = row['pre_flip_wait_0x800c4e27f']
    points = {k:t-a for k,t in hand.items()}
    points.update(flip=flip-a, decision=dec-a,begin=begin-a,end=end-a,ioctl=block[-1]['cs']-a)
    if ('joined',a) in events:
        kick,job,_,_ = events['joined',a]
        points.update(query=kick-a,queryFence=job['done']-a)
    # The thread observed at the next ioctl can differ from the recording
    # thread. State at switch-out does not locate the wakeup or a kernel cause.
    submitter = block[-1]['tid']
    off = [[max(a,l)-a,min(b,r)-a,s] for l,r,s in tracks['states'][submitter] if l<b and r>a]
    on = [[max(a,l)-a,min(b,r)-a] for l,r in tracks['running'][submitter] if l<b and r>a]
    row['submit_running'] = overlap(end,block[-1]['cs'],tracks['running'][submitter])
    return dict(id=head['frame'], time=a, span=b-a, bins=dict(bins), metrics=dict(row),
        queue=queue,gaps=blanks,next=w,points=points,
        submitter=dict(tid=submitter,thread=block[-1]['thread'],off=off,on=on),
        tasks=tasks.at(hand,a),cpu=[[max(l,a)-a,min(r,b)-a] for l,r in spans if l<b and r>a],
        waits=[[max(l,a)-a,min(r,b)-a,site] for l,r,site in waits],
        detail=detail.frame(list(range(v,w)),a,b) if detail else None)


def aggregate(frames):
    def averages(key):
        return {k:mean(f[key].get(k,0) for f in frames) for k in
                sorted(set().union(*(f[key] for f in frames)))}
    return dict(count=len(frames),bins=averages('bins'),metrics=averages('metrics'),
                samples=sum((Counter(f['samples']) for f in frames),Counter()))


def analyze(folder,profile,kernel,kb,library,probe,graphics_only=False):
    intervals, events, tracks, hands = [], {}, {}, []
    summary = report(folder,profile,kernel,intervals,events,tracks_out=tracks,
                     submit_gate=True,graphics_only=graphics_only)
    summary['hand'] = preflip.handoffs(events,intervals,points_out=hands,graphics_only=graphics_only)
    log = profile/'log'
    tasks = Tasks(log/('timeline_'+folder.name+'.bin'))
    detail = Jobs(folder,log,tracks['commands']) if (folder/'detail.json').exists() else None
    gaps = list(holes(tracks['seq']))
    frames = [local_frame(i,h,tracks,events,tasks,detail,gaps) for i,h in zip(intervals,hands,strict=True)]
    require(not detail or any(f['detail'] for f in frames),'detail never covered a full frame')
    tid, = {r[3] for r in intervals}
    capture = json.loads((folder/'gap.json').read_text())
    require(capture['cpu_rc'][str(tid)]==0,'missing profiler')
    summary['passes'] = preflip.counters(capture)
    points = list(preflip.samples((folder/f'cpu-{tid}.bin').read_bytes()))
    require(points and points[0][0]<frames[0]['time'] and points[-1][0]>intervals[-1][1],
            'sampler did not bracket capture')
    resolver = preflip.Resolver(folder,kb,library,probe)
    index = {f['time']:f for f in frames}
    for f in frames:
        f['samples'] = Counter()
    sites, covered = Counter(), Counter()
    for a,_,phase,stack in preflip.classify(points,intervals):
        if phase=='other':
            continue
        names = [resolver.resolve(ip-(i>0))[1] for i,ip in enumerate(stack)]
        scope = preflip.category(names,preflip.SCOPES)
        step = preflip.category(names,preflip.STEPS)
        if phase=='comparison':
            covered[scope] += 1
            continue
        index[a]['samples'][scope] += 1
        sites[scope+'/'+step] += 1
    summary['sites'] = sites
    summary['covered_samples'] = covered
    ordered = sorted(frames,key=lambda f:f['span'])
    cut = len(ordered)*3//4
    for i,f in enumerate(ordered):
        f['slow'] = i>=cut
    summary['groups'] = {name:aggregate(group) for name,group in
                    [('all',frames),('short',ordered[:cut]),('slow',ordered[cut:])]}
    pace = json.loads((folder/'pace.json').read_text())
    summary['pace'] = [w['fps'] for w in pace['windows']]
    summary['library'] = (folder/'lib.sha256').read_text().split()[0]
    result = dict(summary=summary, frames=frames)
    with kernel.open() as stream:
        waits = recorder_waits.split(stream)
    summary['recorder_waits'] = recorder_waits.annotate(waits,result,folder.name)['totals']
    return result


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    for key in ('folder','profile','kernel','kb','library','probe','output'):
        parser.add_argument(key,type=Path)
    parser.add_argument('--graphics-only',action='store_true',
                        help='retain graphics timing but explicitly exclude all physics links')
    args = vars(parser.parse_args())
    out = args.pop('output')
    result = analyze(**args)
    out.write_text(json.dumps(result,allow_nan=False,separators=(',',':')))
    print(result['summary']['name'],len(result['frames']),'frames,',
          sum(bool(f['detail']) for f in result['frames']),'with job detail')
