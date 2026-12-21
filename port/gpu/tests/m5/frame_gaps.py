# SPDX-License-Identifier: GPL-2.0-or-later
"""Match a short trace-cmd report to the renderer's monotonic clock. Times in ms."""
import argparse
from bisect import bisect_left
from collections import Counter, defaultdict
import json
from pathlib import Path
import re
from statistics import median, mean
import struct

EVENT = re.compile(r'tlg_short:\s+(.*?)-(\d+)\s+\[\d+\]\s+\S+\s+([\d.]+): (\w+):\s+(.*)')
FENCE = re.compile(r'fence=(\d+):(\d+)')
SWITCH = re.compile(r'prev_pid=(\d+).*next_pid=(\d+)')
FIELDS = {'amdgpu_cs_ioctl':'cs', 'drm_sched_job_run':'run', 'drm_sched_job_done':'done'}


def require(ok, why):
    if not ok:
        raise ValueError(why)


def nearest(values, t):
    i = bisect_left(values, t)
    return min(values[max(0, i-1):i+1], key=lambda v: abs(v-t))


def align(starts, switches):
    # The helper sleeps at irregular intervals. Each sleep generates one switch out.
    # Find the densest cluster of offset candidates, then check both halves.
    require(len(starts) >= 50 and len(switches) >= 50, 'too few clock anchors')
    require(all(b>a for a,b in zip(starts,starts[1:])), 'bad pulse order')
    offsets = Counter(round((k-s)*10) for k in switches for s in starts)
    peak, hits = offsets.most_common(1)[0]
    require(hits >= .45*len(switches) and
            max((n for k,n in offsets.items() if abs(k-peak)>1),default=0)<.4*len(switches),
            'ambiguous clock')
    def residuals(shift):
        return [k-shift-nearest(starts, k-shift) for k in switches]
    shift = peak/10
    shift += median(residuals(shift))
    diffs = residuals(shift)
    good = [abs(x) for x in diffs if abs(x) < .1]
    require(len(good) >= .9*len(diffs), 'poor clock fit')
    mid = len(diffs)//2
    require(abs(median(diffs[:mid])-median(diffs[mid:])) < .03, 'clock drift')
    return dict(offset_ms=shift, matches=len(good), anchors=len(diffs),
                median_error_us=median(good)*1000)


def kernel(path, capture, states_out=None):
    jobs = defaultdict(dict)
    switches = []
    schedule = defaultdict(list)
    states = {}
    tracked = {int(k) for k,v in capture['threads'].items() if v=='ps4render' or v.startswith(('workerThread','vkb:'))}
    with path.open() as stream:
        for line in stream:
            require('LOST' not in line or 'EVENTS' not in line, 'kernel events lost')
            if 'sched_switch:' in line:
                m = EVENT.match(line)
                if m:
                    before,after = map(int,SWITCH.search(m[5]).groups())
                    ts = float(m[3])*1000
                    if before == capture['tid']:
                        switches.append(ts)
                    if before in tracked:
                        schedule[before].append((ts,False))
                        if states_out is not None:
                            state = re.search(r'prev_state=(\S+)',m[5])
                            states[before,ts] = state[1] if state else '?'
                    if after in tracked:
                        schedule[after].append((ts,True))
                continue
            if 'amdgpu_cs_ioctl:' not in line and 'drm_sched_job_' not in line:
                continue
            m = EVENT.match(line)
            if not m or m[4] not in FIELDS:
                continue
            name, tid, ts, kind, body = m.groups()
            key = FENCE.search(body).groups()
            j = jobs[key]
            field = FIELDS[kind]
            require(field not in j, 'duplicate fence marker')
            j[field] = float(ts)*1000
            if field == 'run':
                j['ring'] = re.search(r'ring=([^, ]+)', body)[1]
            if field == 'cs':
                j.update(thread=name, tid=int(tid))
    cal = align([t/1e6 for t,_ in capture['pulses']], sorted(switches))
    for j in jobs.values():
        for f in FIELDS.values():
            if f in j:
                j[f] -= cal['offset_ms']
    running = defaultdict(list)
    for tid,changes in schedule.items():
        started = paused = None
        for ts,active in sorted(changes):
            if active:
                if states_out is not None and paused is not None:
                    states_out[tid].append((paused-cal['offset_ms'],ts-cal['offset_ms'],
                                            states[tid,paused]))
                started = ts-cal['offset_ms']
            elif started is not None:
                running[tid].append((started,ts-cal['offset_ms']))
                started = None
            paused = None if active else ts
    roles = defaultdict(list)
    for tid,spans in running.items():
        name = capture['threads'][str(tid)]
        if name in ('vkb:Record1','vkb:Record2'):
            roles['recorder'].extend((lo,hi,tid) for lo,hi in spans)
        elif name.startswith('workerThread'):
            roles['game_worker'].extend((lo,hi,tid) for lo,hi in spans)
        elif name.startswith('vkb:'):
            roles['other_vkb'].extend((lo,hi,tid) for lo,hi in spans)
    for role,spans in roles.items():
        running[role] = sorted((lo,hi) for lo,hi,_ in spans)
    return jobs, cal, running


def timeline(path):
    data = path.read_bytes()
    magic, count, start, end = struct.unpack_from('<8sQQQ', data)
    require(magic == b'TLTL0001' and len(data) == 32+32*count, 'bad timeline')
    commands, stages, events = {}, {}, defaultdict(list)
    waits, functions, pending = {}, {}, {}
    names = json.loads(path.with_suffix('.json').read_text())['names']
    for t,a,b,k,h in struct.iter_unpack('<QQQII', memoryview(data)[32:]):
        if k == 21 or (k == 22 and a>>56 == 49):
            target = commands if k == 21 else stages
            require(b not in target, 'duplicate submission')
            target[b] = ((t-(a & ((1<<56)-1)))/1e6, t/1e6)
        elif k == 26:
            functions[h] = a
        elif k == 25 and a>>48 == 1000 and h in functions:
            pending[h] = (b/1e6,(b+(a & ((1<<48)-1)))/1e6,h,functions.pop(h))
        elif k == 41 and h in pending:
            lo,hi,tid,fn = pending.pop(h)
            events['workers'].append((lo,hi,tid,'%08x %s'%(fn,names.get(str(a),'unknown'))))
        elif k == 10:
            waits[h] = ((t-(a & ((1<<56)-1)))/1e6,t/1e6)
            if a>>56 == 1:
                events['last_cond',h] = (t,b)
        elif k == 35 and h in waits:
            if a == 0x800c4e27f and events.get(('last_cond',h)) == (t,b):
                events['submit_wait',h].append((*waits[h],b))
            events['wait',h].append((*waits.pop(h),hex(a)))
            if a==0x800c546e9:
                events['request',h].append(b)
        elif k==11:
            events['signal',b].append((t/1e6,h))
        elif k==15 and a==6:  # sceGnmSubmitDone, not the combined flip call
            events['submit_done'].append((t/1e6,h))
        elif k==28 and b&255==2:
            events['task',names.get(str(a))].append(t/1e6)
        elif k == 3:
            events['render'].append(h)
            events[k].append((t/1e6, a, b))
        elif k in (6,7,29):
            events[k].append((t/1e6, a, b))
    return commands, stages, events


def overlap(a, b, intervals):
    """Union clipped to [a,b). Intervals must be sorted by start."""
    used = 0.
    for lo,hi in intervals:
        if lo >= b:
            break
        used += max(0., min(b,hi)-max(lo,a))
        a = max(a,hi)
    return used


def concurrent(first, second):
    """Intersection of sorted, disjoint first intervals with a second time series."""
    index = 0
    common = []
    for lo,hi in second:
        while index < len(first) and first[index][1] <= lo:
            index += 1
        i = index
        while i < len(first) and first[i][0] < hi:
            common.append((max(first[i][0],lo), min(first[i][1],hi)))
            i += 1
    return sorted(common)


def partition(a, b, arrivals, other):
    """Account for each empty ms once. A kernel start is not a GPU start."""
    out = Counter(span=b-a)
    for start,end,job,role in arrivals:
        l,r = max(start,a), min(b,end)
        if r <= l:
            continue
        out['empty'] += r-l
        out['other_ring_or_client'] += overlap(l,r,other)
        submit = min(r,max(l,job['cs']))
        out['wait_'+role] += submit-l
        out['after_ioctl'] += r-submit
    empty = overlap(a,b,sorted((l,r) for l,r,_,_ in arrivals))
    require(abs(out['empty']-empty)<.00001, 'overlapping holes')
    return out


def link(jobs, capture, heads, commands):
    # The renderer submits in value order. Infer ONE ordinal offset for the
    # whole clip, independently checking CPU receipts and GPU completion.
    ids = {k[0] for k,j in jobs.items() if j.get('thread','').startswith('vkb:Record')
           and str(j['tid']) in capture['threads']}
    require(len(ids)==1, 'expected one game context')
    ctx = ids.pop()
    seq = sorted((int(k[1]),j) for k,j in jobs.items()
                 if k[0]==ctx and 'cs' in j and 'done' in j)
    require(seq and seq[-1][0]-seq[0][0]+1 == len(seq), 'missing fence')
    recorded = []
    for _,j in seq:
        require('run' in j and j['ring']=='gfx' and j['done']>=j['run'], 'invalid ring')
        if j['thread'].startswith('vkb:Record'):
            recorded.append(j)
        else:
            require(j['thread'] in ('ps4render','tlg:Present'), 'unknown submitter')
    def score(delta):
        return sum(abs(heads[i+delta]['sent']/1e6-j['cs'])<.1
                   for i,j in enumerate(recorded) if i+delta in heads)
    # Tiny adjacent jobs can both fall in a wide time band. Require a clear winner.
    candidates = {v-i for i,j in enumerate(recorded) for v,p in heads.items()
                  if abs(p['sent']/1e6-j['cs'])<.1}
    scores = sorted(((score(d),d) for d in candidates), reverse=True)
    require(scores and scores[0][0]>=30 and (len(scores)==1 or
            scores[0][0]>1.3*scores[1][0]), 'no unique ordinal mapping')
    hits,delta = scores[0]
    diffs = []
    for i,j in enumerate(recorded):
        v = j['value'] = i+delta
        require(v in commands, 'missing GPU marker')
        diffs.append(j['done']-commands[v][1])
        if v in heads:
            require(abs(commands[v][0]-heads[v]['gpu0']/1e6)<.001, 'wrong head stamp')
    checked = sum(j['value'] in heads for j in recorded)
    require(hits >= checked*.95, 'CPU receipts disagree')
    require(min(diffs)>-.1 and max(diffs)<3, 'GPU fence mismatch')
    others = sorted((j['run'],j['done']) for k,j in jobs.items()
                    if k[0]!=ctx and 'run' in j and 'done' in j)
    # A partial fence at either trace edge cannot create a fake empty interval.
    for key,j in jobs.items():
        if key[0]!=ctx or ('cs' in j and 'done' in j):
            continue
        if 'done' in j:
            require(j['done']<=seq[0][1]['done'],'incomplete interior job')
        if 'run' in j and 'done' not in j:
            require(j['run']>=seq[-1][1]['run'],'unclosed interior job')
    return [j for _,j in seq], others, dict(commands=len(recorded), matched=hits,
        checked=checked, min_fence_lag=min(diffs), max_fence_lag=max(diffs))


def split_kicks(kicks, flips, graphics_only, tail):
    """Keep flip boundaries independent from the physics thread in graphics-only mode."""
    graphics = [(t,q) for t,q in kicks if q != 1]
    require(len(graphics)==2 and graphics[0][1]==2 and 3<=graphics[1][1]<=5
            and len(flips)==1, 'unexpected CPU sequence')
    regular = len(kicks)==3 and kicks[1][1]==1
    require(regular or graphics_only, 'unexpected CPU sequence')
    # A query handed off after the flip can add a third post-display
    # submission to the next interval. Do not assign query identities to it.
    crossed = graphics_only and [q for _,q in kicks]==[1,2,1,graphics[-1][1]]
    require(tail in ('PWVV','PWV','PVWV') or (crossed and tail=='PWVVV'),
            'unknown frame tail '+tail)
    return graphics, kicks[1][0] if regular else None


def frames(seq, others, heads, commands, stages, events, weight, running, intervals_out=None,
           *, graphics_only=False):
    # Classify by actual submitter. The cave has a repeatable pattern around
    # the flip, occasionally coalescing the two post-display stream submits.
    render, = set(events['render'])
    require(running[render], 'missing render thread')
    parallel = {role: concurrent(running[render],running[role])
                for role in ('recorder','game_worker','other_vkb')}
    waits = defaultdict(list)
    for start,end,site in events['wait',render]:
        waits[site].append((start,end))
    for ranges in waits.values():
        ranges.sort()
    tasks = defaultdict(list)
    for lo,hi,tid,fn in events['workers']:
        if tid in running:
            tasks[tid,fn].append((lo,hi))
    # Attribute CPU core time only while the worker was actually scheduled.
    active = defaultdict(list)
    for (tid,fn),spans in tasks.items():
        active[fn].extend(concurrent(running[tid],sorted(spans)))
    task_ms = Counter()
    marks = [i for i,j in enumerate(seq) if j.get('value') in heads]
    holes = []
    last = -float('inf')
    for j in sorted(seq,key=lambda j:j['run']):
        if last < j['run'] and last != -float('inf'):
            holes.append((last,j['run'],j))
        last = max(last,j['done'])
    rows = []
    skipped = Counter()
    for i,n in zip(marks,marks[1:]):
        exposed = []
        block = seq[i:n]
        v,w = seq[i]['value'],seq[n]['value']
        p = heads[w]
        if seq[i]['run'] < seq[0]['done']:
            skipped['leading_edge']+=1
            continue
        if p['frame']!=heads[v]['frame']+1:
            skipped['missing_head']+=1
            continue
        stream = 5+int(weight>0)
        shape = ''.join('V' if 'value' in j else 'P' if j['thread']=='ps4render'
                        else 'W' for j in block)
        require(shape.startswith('V'*stream), 'unknown frame '+shape)
        a,b = seq[i]['run'],seq[n]['run']
        require(b>a,'nonpositive interval')
        kicks = [(t,q) for t,q,_ in events[29] if seq[i]['cs']<=t<seq[n]['cs']]
        flips = [t for t,_,_ in events[3] if seq[i]['cs']<=t<seq[n]['cs']]
        kicks,query = split_kicks(kicks,flips,graphics_only,shape[stream:])
        # Last stream fence before the presenter's texture copy. Its signal
        # can unblock the next flip before the compositor displays anything.
        events['flip_fences'].append((flips[0],block[stream-1]['done'],block[stream]['done']))
        def role(j):
            if 'value' not in j:
                return j['thread']
            if j['value']==w:
                return 'head'
            if j['value']==v+stream:
                return 'post1'
            return 'post2' if j['value']>v+stream else 'inside'
        local = [(l,r,j,role(j)) for l,r,j in holes if l<b and r>a]
        row = partition(a,b,local,others)
        require(abs(row['empty']+overlap(a,b,sorted((j['run'],j['done']) for j in seq))
                    -row['span'])<.0001, 'time partition failed')
        # CPU timeline cuts are measured in the kernel-calibrated CPU domain.
        # Avoid mixing absolute GPU timestamps into the wait attribution.
        for l,r,j,kind in local:
            l,r = max(a,l),min(b,r,j['cs'])
            if r<=l:
                continue
            until = min(r,flips[0])
            if l<until:
                exposed.append((l,until,kind))
                row['pre_flip_render_on_cpu'] += overlap(l,until,running[render])
                for fn,intervals in active.items():
                    task_ms[fn] += sum(min(end,until)-max(start,l)
                        for start,end in intervals if start<until and end>l)
                for role,spans in parallel.items():
                    row['pre_flip_render_plus_'+role] += overlap(l,until,spans)
                for site,ranges in waits.items():
                    row['pre_flip_wait_'+site] += overlap(l,until,ranges)
                if kind=='post2':
                    row['pre_flip_post2'] += until-l
            for key,cut in [('flip',flips[0]),('late_kick',kicks[-1][0]),
                            ('decision',p['decision']/1e6)]:
                row['before_'+key] += max(0,min(r,cut)-l)
            row['in_first_record'] += max(0,min(r,p['end']/1e6)-max(l,p['begin']/1e6))
        # Partition CPU time between guest kick 2 and SubmitFlip. Guest
        # wait spans include entry/exit CPU, so keep the OS timing separate.
        start,flip = kicks[0][0],flips[0]
        row['kick2_to_flip'] = flip-start
        row['kick2_to_flip_running'] = overlap(start,flip,running[render])
        row['kick2_to_flip_request'] = overlap(start,flip,waits.get('0x800c546e9',[]))
        row['kick2_to_flip_hold'] = overlap(start,flip,waits.get('0x800c4e27f',[]))
        if graphics_only:
            row['irregular_query_order'] = int(query is None)
        else:
            row['kick2_to_query'] = query-start
        row['head_to_kick2'] = start-a
        row['head_to_display_fence'] = block[stream]['done']-a
        row['main'] = sum(commands[t][1]-commands[t][0] for t in range(v,w))
        row['stage'] = sum(stages[t][1]-stages[t][0] for t in range(v,w) if t in stages)
        row['post1_gpu'] = commands[v+stream][1]-commands[v+stream][0]
        row['post2_separate'] = int(w-v>stream+1)
        row['head_to_submit'] = seq[n]['cs']-p['decision']/1e6
        first = next(j for j in block if j.get('value')==v+stream)
        if not graphics_only:
            row['query_kick_to_post1'] = first['cs']-query
            require(row['query_kick_to_post1']>=0, 'query not yet issued')
        if intervals_out is not None:
            intervals_out.append((a,b,flips[0],render,exposed,row))
            if not graphics_only:
                prev = max(j['done'] for j in block[:block.index(first)])
                events['joined',a] = (query,first,prev,row['post1_gpu'])
        rows.append(row)
    require(len(rows)>=30, 'too few joined frames')
    return rows,skipped,{k:v/len(rows) for k,v in task_ms.most_common(8)}


def submit_waits(events, threads):
    """Partition measured waits on the guest submit token, on the host clock."""
    render, = set(events['render'])
    waits = events['submit_wait',render]
    require(len(waits)==sum(site=='0x800c4e27f' for _,_,site in events['wait',render]),
            'submit wait lost its condition identity')
    objects = {o for _,_,o in waits}
    require(len(objects)==1,'no unique submit condition')
    signals = events['signal',objects.pop()]
    flips = sorted(t for t,_,_ in events[3])
    samples = []
    for now,fence,copy in events['flip_fences']:
        i = bisect_left(flips,now)
        require(i>0 and flips[i]==now,'missing previous flip')
        then = flips[i-1]
        spans = [(a,b) for a,b,_ in waits if then<b<=now]
        if not spans:
            continue
        require(len(spans)==1,'multiple submit waits in one frame')
        start,end = spans[0]
        wake = [(t,h) for t,h in signals if then<t<=now]
        done = [(t,h) for t,h in events['submit_done'] if then<t<=now]
        require(len(wake)==len(done)==1,'ambiguous submit completion')
        signal,tid = wake[0]
        submit,sender = done[0]
        require(sender==tid and threads.get(str(tid))=='ps4render_submi' and
                then<=start<=signal<=end and submit<=signal,'wrong submit waiter or sender')
        until = min(end,max(start,fence))
        samples.append(dict(total=end-start,before_fence=until-start,after_fence=end-until,
                            fence_to_signal=signal-fence,done_to_signal=signal-submit,
                            signal_to_return=end-signal,return_to_flip=now-end,
                            signal_before_copy=int(signal<copy)))
    require(samples,'no measured waits in joined frames')
    before_copy = sum(r.pop('signal_before_copy') for r in samples)
    return dict(waited=len(samples),signal_before_copy=before_copy,
                mean_ms={k:mean(r[k] for r in samples) for k in samples[0]},
                median_ms={k:median(r[k] for r in samples) for k in samples[0]})


def shadow_waits(folder, windows):
    """TLG_M5_SHADOW_WAITS=1. These counters bracket pace windows, not kernel frames.

    The planner threads overlap. Only the two Settle calls run in sequence
    on SceneDraw. Report per pair of observations, never per GPU submission.
    """
    ns = [0,0]
    counts = [0,0]
    sizes = set()
    for i in range(windows):
        readings = [json.loads((folder/f'lights-{i}-{side}.json').read_text())
                    for side in ('before','after')]
        require(all(r and r.get('lights')==2 for r in readings),'need two lights')
        for j in range(2):
            a,b = [r['second_light'] if j else r for r in readings]
            sizes.update((a['shadow_extent'],b['shadow_extent']))
            require(a['live'] and b['live'] and not (a['check'] or b['check'])
                    and all(a[k]==b[k] for k in ('lost_views','lost_buffers','faults')),
                    'invalid shadow observations')
            old,new = [r['totals']['settle'] for r in (a,b)]
            require(new['n']>old['n'] and new['ns']>=old['ns'], 'missing or reset Settle')
            counts[j] += new['n']-old['n']
            ns[j] += new['ns']-old['ns']
        require(counts[0]==counts[1],'unpaired Settle counts')
    require(len(sizes)==1 and counts[0]>0,'missing or changed shadow extent')
    return dict(extent=sizes.pop(),pairs=counts[0],
                per_light_ms=[v/counts[0]/1e6 for v in ns],pair_ms=sum(ns)/counts[0]/1e6)


def report(folder, profile, kernel_text, intervals_out=None, timeline_out=None, *, graphics_only=False,
           submit_gate=False, tracks_out=None):
    import first_batch
    pace = json.loads((folder/'pace.json').read_text())
    weight = pace['before']['head']['weight']
    first_batch.read(folder,weight,True)
    capture = json.loads((folder/'gap.json').read_text())
    require(capture['head']['weight']==weight and capture['head']['timing'], 'wrong trace arm')
    require(capture['query']['on'] and capture['query']['gpu']['finalized']>0, 'missing queries')
    require(capture['rc']==0 and json.loads(capture['arm'])['started'], 'capture failed')
    heads = {}
    for entry in [*pace['windows'],capture]:
        for p in entry['head']['rows']:
            require(heads.setdefault(p['value'],p)==p, 'inconsistent receipt')
    states = defaultdict(list) if tracks_out is not None else None
    jobs,cal,running = kernel(kernel_text,capture,states)
    commands,stages,events = timeline(profile/'log'/('timeline_'+folder.name+'.bin'))
    seq,others,matched = link(jobs,capture,heads,commands)
    rows,skipped,workers = frames(seq,others,heads,commands,stages,events,weight,running,intervals_out,
                                  graphics_only=graphics_only)
    irregular = sum(r.pop('irregular_query_order',0) for r in rows)
    if tracks_out is not None:
        tracks_out.update(seq=seq, others=others, heads=heads, commands=commands,
                          stages=stages, running=running, states=states)
    if timeline_out is not None:
        timeline_out.update(events)
    separate = sum(r.pop('post2_separate') for r in rows)
    keys = sorted(set().union(*rows))
    # Group by the enclosing kernel interval so long gaps stay with their frame.
    ordered = sorted(rows,key=lambda r:r['span'])
    cut = len(rows)*3//4
    groups = {name:{k:mean(r[k] for r in samples) for k in keys}
              for name,samples in [('shorter',ordered[:cut]),('longer',ordered[cut:])]}
    shadows = (shadow_waits(folder,len(pace['windows']))
               if any(folder.glob('lights-*-*.json')) else None)
    return dict(separate_tail=separate,name=folder.name,weight=weight,clock=cal,link=matched,
                submit_gate=submit_waits(events,capture['threads']) if submit_gate else None,
                shadow_waits_across_windows=shadows,
                graphics_only=graphics_only,irregular_query_order=irregular,
                frames=len(rows),by_span_ms=groups,pre_flip_worker_core_ms=workers,
                excluded=skipped, mean_ms={k:mean(r[k] for r in rows) for k in keys},
                median_ms={k:median(r[k] for r in rows) for k in keys})


if __name__=='__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--submit-gate',action='store_true',
                        help='match guest submit waits to the prior graphics fence and completion signal')
    parser.add_argument('--graphics-only',action='store_true',
                        help='retain graphics intervals across late physics kicks, omit all query attribution')
    for name in ('folder','profile','kernel_text'):
        parser.add_argument(name,type=Path)
    args = parser.parse_args()
    print(json.dumps(report(**vars(args)),indent=2))
