# SPDX-License-Identifier: GPL-2.0-or-later
"""Attribute renderer samples to exposed CPU time. All intervals are half-open."""
import argparse
from bisect import bisect_right
from collections import Counter
import hashlib
import json
from pathlib import Path
import sqlite3
import struct
import subprocess

from frame_gaps import report, require


def samples(data):
    pos = 0
    prev = 0
    while pos < len(data):
        require(pos+32 <= len(data), 'short record')
        kind, flags, size, ip, ns, count = struct.unpack_from('<IHHQQQ',data,pos)
        require(kind == 9 and flags & 7 == 2, 'lost, throttled or non-user sample')
        require(size == 32+8*count and pos+size <= len(data), 'broken callchain')
        stack = struct.unpack_from('<%dQ'%count,data,pos+32)
        require(ns>prev and count>=2 and stack[0]==2**64-512 and stack[1]==ip, 'invalid sample or clock')
        yield ns/1e6, stack[1:]
        prev = ns
        pos += size


def lookup(keys, entries, addr):
    i = bisect_right(keys,addr)-1
    if i>=0 and addr < entries[i][1]:
        return entries[i]
    return None


def table(rows):
    entries = sorted(rows)
    return [r[0] for r in entries],entries


def symbols(binary):
    # Use symbol sizes. Do not assign padding or stripped code to a nearby name.
    data = subprocess.check_output(['nm','-n','-S','-C',str(binary)],text=True)
    for line in data.splitlines():
        p = line.split(None,3)
        if len(p)==4 and p[2] in ('t','T','w','W'):
            base = int(p[0],16)
            yield base,base+int(p[1],16),p[3]


class Resolver:
    def __init__(self, folder, kb, library, probe):
        maps = []
        for line in (folder/'cpu.maps').read_text().splitlines():
            p = line.split(None,5)
            lo,hi = (int(t,16) for t in p[0].split('-'))
            module = Path(p[5]).name if len(p)>5 else 'anonymous'
            if lo==0x800000000 and module=='anonymous':
                module = 'guest'
            maps.append((lo,hi,module,int(p[2],16)))
        self.maps = table(maps)
        require(any(m[2]=='guest' for m in maps),'guest base not verified')
        with sqlite3.connect(kb.resolve().as_uri()+'?mode=ro', uri=True) as db:
            self.guest = table((int(k,16),int(k,16)+n,name) for k,n,name in
                db.execute('select address,bytes,name from functions where bytes>0'))
        with library.open('rb') as f:
            require(hashlib.file_digest(f,'sha256').hexdigest() ==
                    (folder/'lib.sha256').read_text().split()[0], 'library changed')
        self.native = {'libtlggpu.so':table(symbols(library)),'tlg-probe':table(symbols(probe))}
        self.cache = {}

    def resolve(self, ip):
        if ip not in self.cache:
            self.cache[ip] = self.find(ip)
        return self.cache[ip]

    def find(self, ip):
        entry = lookup(*self.maps,ip)
        if not entry:
            return 'unknown','unknown',ip
        base,_,module,offset = entry
        addr = ip-base+offset
        if module=='guest':
            addr += 0x1000000
            sym = lookup(*self.guest,addr)
        elif module in self.native:
            # This laptop binary is ET_EXEC. The library's executable segment
            # has equal file offset and virtual address.
            if module=='tlg-probe':
                addr = ip
            sym = lookup(*self.native[module],addr)
        else:
            sym = None
        name = sym[2] if sym else module
        return module,name,addr


def classify(points, intervals):
    require(intervals,'no intervals')
    starts = [row[0] for row in intervals]
    slow = set(sorted(starts,key=lambda x:intervals[bisect_right(starts,x)-1][1]-x)
               [len(starts)*3//4:])
    for t,stack in points:
        idx = bisect_right(starts,t)-1
        if idx<0:
            continue
        a,b,flip,_,exposed,_ = intervals[idx]
        if t>=b:
            continue
        phase = 'other'
        if t<flip:
            phase = next((role for l,r,role in exposed if l<=t<r),'comparison')
        yield a, a in slow, phase,stack


# Use only positive stack evidence. Inlined routines may be missing.
SCOPES = (
    ('transparent','::TransparentListHook('), ('wet','::WetSim('),
    ('forward','::ForwardPasses('), ('async','::TagAsc('),
    ('geometry','::TrySorted('), ('fog','::FogPasses('),
    ('lighting','::DeferredLighting('), ('ui','::UiSprites('),
    ('ao','::BentNormals('), ('masks','::ShadowMasks('),
)
STEPS = (
    ('preflight','::CanDrawNative('), ('issue','::DrawNativeEx('),
    ('describe','::C8BuildDecalPass('), ('scan','::ScanDecalPass('),
    ('dispatch','::DispatchAsync('), ('submit','::Submit('),
    ('enqueue','::EnqueueImpl('), ('graph','render::PlanFrame('),
)


def category(names, markers):
    for group,needle in markers:
        if any(needle in fn for fn in names):
            return group
    return 'other'


def describe(rows, resolver):
    leaves, sites, modules, callers, guest, paths = (Counter() for _ in range(6))
    scopes,steps,sites_by_group = Counter(), Counter(), Counter()
    for _,_,_,stack in rows:
        names = [resolver.resolve(ip-(i>0)) for i,ip in enumerate(stack)]
        module,name,addr = names[0]
        leaves[name]+=1
        sites[f'{module}+{addr:x}']+=1
        modules[module]+=1
        project = [f for m,f,_ in names if m in ('libtlggpu.so','tlg-probe','guest')]
        scope = category(project,SCOPES)
        step = category(project,STEPS)
        scopes[scope]+=1
        steps[scope+'/'+step]+=1
        if scope in ('transparent','wet','forward'):
            for m,f,pc in names:
                if m=='libtlggpu.so' and ('::HandleDecal(' in f or '::HandleWet(' in f
                                        or '::ForwardPasses(' in f):
                    sites_by_group[f'{scope}/{step}/{pc:x}']+=1
                    break
        callers[project[0] if project else 'unresolved']+=1
        guest[next((f for m,f,_ in names if m=='guest'),'unresolved')]+=1
        paths[' <- '.join(project[:5])]+=1
    return dict(count=len(rows),frames=len({r[0] for r in rows}),
                **{k:dict(c.most_common(24)) for k,c in
                   [('leaf',leaves),('ips',sites),('modules',modules),('project',callers),
                    ('guest',guest),('path',paths),('scopes',scopes),('steps',steps),('sites_by_group',sites_by_group)]})


def handoffs(events, intervals, *, points_out=None, graphics_only=False):
    """Match the condition by object and sender, never just nearest timestamp.

    The previous queue-1 batch contains more than a single shader. Keep its
    observed fence separate from the CPU query task and its logical completion.
    """
    render, = {r[3] for r in intervals}
    obj, = set(events['request',render])
    signals = sorted(events['signal',obj])
    posts = [(t,h) for t,h in signals if h!=render]
    replies = [t for t,h in signals if h==render]
    tasks = ('AnimationTick','DelayPostPhysicsCollectComputeResults','SceneCull',
             'SceneDraw','ComputeFrame')
    dispatch = {k:sorted(events['task','Task:'+k]) for k in tasks}
    active = {k:[] for k in tasks}
    for lo,hi,tid,label in events['workers']:
        task = label.partition(' Task:')[2]
        if task in active:
            active[task].append((lo,hi,tid))
    result = []
    for i,(a,b,flip,_,_,_) in enumerate(intervals):
        ack, = [t for t in replies if a<=t<flip]
        ix = bisect_right([t for t,h in posts],ack)
        # The next scene may post before this flip. Pair by adjacent replies.
        previous = bisect_right(replies,ack)-2
        require(ix and previous>=0 and replies[previous]<posts[ix-1][0] and
                (ix==1 or posts[ix-2][0]<replies[previous]), 'ambiguous post')
        post,tid = posts[ix-1]
        job, = [(l,r) for l,r,h in active['ComputeFrame'] if h==tid and l<=post<=r]
        require(job[0]<=post<=ack<=flip,'bad render reply')
        times = {}
        for task,starts in dispatch.items():
            pos = bisect_right(starts,post)
            require(pos>0,'missing task')
            times[task] = starts[pos-1]
        collect,anim,cull,draw,compute = (times[k] for k in
            ('DelayPostPhysicsCollectComputeResults','AnimationTick',
             'SceneCull','SceneDraw','ComputeFrame'))
        # Animation and cull dispatches can swap. Retain the signed difference.
        require(collect<=anim<=draw and collect<=cull<=draw<=compute<=job[0],
                'unexpected update')
        require(all(sum(collect<=t<=post for t in starts)==1 for starts in dispatch.values()),
                'ambiguous dispatch')
        lo,hi,_ = single_job(active['SceneDraw'],draw,compute)
        done = max(r for l,r,h in active['DelayPostPhysicsCollectComputeResults']
                   if collect<=l<cull)
        item = dict(span=b-a,post=post-a,post_to_reply=ack-post,reply_to_flip=flip-ack,
                    animation_to_cull=cull-anim,cull_to_draw=draw-cull,
                    scene_job=hi-lo,scene_to_post=post-draw,
                    animation_to_collect_end=done-anim,collect_end_to_cull=cull-done)
        if points_out is not None:
            points_out.append(dict(post=post, reply=ack, collect_end=done, **times))
        if not graphics_only and i and intervals[i-1][1]==a:
            kick,first,prev,gpu = events['joined',intervals[i-1][0]]
            require(kick<draw and first['cs']>=kick, 'wrong prior submission')
            item.update(prior_overlap=max(0,min(first['done'],prev)-first['cs']),
                        post_gpu=gpu,kick_to_ioctl=first['cs']-kick,ioctl_to_fence=first['done']-first['cs'],
                        fence_to_collect_end=done-first['done'],kick_to_collect_end=done-kick)
        result.append(item)
    require(len(result)>=2, 'need multiple handoffs')
    ordered = sorted(result,key=lambda r:r['span'])
    cut = len(ordered)*3//4
    def aggregate(group):
        counts = Counter(k for row in group for k in row)
        return dict(n=len(group),paired=counts['kick_to_ioctl'],
                    mean_ms={k:sum(r.get(k,0) for r in group)/n for k,n in counts.items()})
    paired = [r['fence_to_collect_end'] for r in result if 'fence_to_collect_end' in r]
    return dict(shorter=aggregate(ordered[:cut]),longer=aggregate(ordered[cut:]),
                prior_fences=len(paired),collect_before_fence=sum(t<0 for t in paired),
                collect_within_one_ms=sum(0<=t<1 for t in paired))


def single_job(jobs,start,stop):
    matches = [(s,e,t) for s,e,t in jobs if start<=s<stop]
    require(len(matches)==1,'ambiguous scene job')
    return matches[0]


def counters(capture):
    if 'pass_start' not in capture:
        return None
    start, end = capture['pass_start'], capture['pass_end']
    out = {}
    for layer in ('full','reduced'):
        before,after = start['s21'][layer],end['s21'][layer]
        delta = {k:after[k]-before[k] for k in before}
        require(delta['taken']==delta['offered']>0 and delta['draws']>0 and
                not any(delta[k] for k in ('wrong','discarded','fallbacks','split')),
                'unconfirmed particle layer')
        out[layer] = dict(taken=delta['taken'],draws=delta['draws'],
                          mean_cpu_ms=delta['cpu_ns']/delta['taken']/1e6)
    a,b = start['wet']['wet'],end['wet']['wet']
    out['wet_dispatches'] = {k:b['dispatches_by_phase'][k]-a['dispatches_by_phase'][k]
                             for k in ('elapse','intersect','force')}
    out['wet_passes'] = b['generated_passes_without_the_loop']-a['generated_passes_without_the_loop']
    return out


def analyze(folder,profile,kernel_text,kb,library,probe):
    intervals = []
    events = {}
    summary = report(folder,profile,kernel_text,intervals,events)
    tid, = {row[3] for row in intervals}
    capture = json.loads((folder/'gap.json').read_text())
    require(capture['cpu_rc'][str(tid)]==0,'missing profiler')
    points = list(samples((folder/f'cpu-{tid}.bin').read_bytes()))
    require(points and points[0][0]<intervals[0][0] and points[-1][0]>intervals[-1][1],
            'sampler did not bracket capture')
    resolver = Resolver(folder,kb,library,probe)
    rows = list(classify(points,intervals))
    exposed = [r for r in rows if r[2] not in ('comparison','other')]
    require(len(exposed)>=100,'too few samples')
    return dict(summary=summary,handoffs=handoffs(events,intervals),counters=counters(capture),
                period_us=capture['period_us'],
                phases=Counter(r[2] for r in rows),exposed=describe(exposed,resolver),
                long=describe([r for r in exposed if r[1]],resolver),
                short=describe([r for r in exposed if not r[1]],resolver),
                comparison=describe([r for r in rows if r[2]=='comparison'],resolver))


if __name__=='__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('folder','profile','kernel_text','kb','library','probe'):
        parser.add_argument(name,type=Path)
    print(json.dumps(analyze(**vars(parser.parse_args())),indent=2))
