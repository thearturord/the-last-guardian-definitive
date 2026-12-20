# SPDX-License-Identifier: GPL-2.0-or-later
"""Check an actual renderer release without feeding the checker a game grant."""
from collections import Counter, defaultdict
from pathlib import Path
import argparse
import json
import imports
import receipts as s
import release_audit as r
import judge


def require(ok,why):
    if not ok:
        raise ValueError(why)


def analyze(events,mode,pixels=False,minimum=1):
    """Compare the independent end marker, physical jobs and eventual receipt.
    The queue solver in receipts.py separately checks the expected job set,
    every named signal and the time of the callback.
    """
    offers,frames,closed,entry,ack={},{},{},{},{}
    decisions,callbacks,by_grant,ring={},{},{},{}
    begun=None
    n=Counter(submitted_before_guest=0)
    tags=defaultdict(list)
    native={}
    groups=defaultdict(set)
    assigned={}
    adds={}
    grants=set()
    sent={}
    submitted_ns,entry_ns={},{}
    first={}
    ticks=defaultdict(dict)
    seen={}
    last=0
    partial=None
    def once(d,k,v):
        require(k not in d,'duplicate evidence')
        d[k]=v
    for pos,(t,a,b,c,i,k,w,p) in enumerate(events):
        if k==s.PUBLISH:
            once(offers,a,(pos,b,c))
        elif k==s.LEGACY:
            once(entry,a,pos)
            entry_ns[a]=t
        elif k==s.VERDICT:
            require(begun is None,'unclosed seal')
            if a not in offers and not frames:
                continue # capture started inside the frame
            require(a in offers,'no matching producer')
            once(frames,a,(pos,b,c))
            n['reason_'+str(b)]+=1
            if b==0:
                require(mode in ('1','pulse','probe'),'unexpected ownership')
                require(offers[a][1] and offers[a][2]==263,'no final inputs')
                require(c&0xffffffff>3,'empty graphics list')
                begun=a
                last=a
            elif b==8:
                require(mode=='pulse' and a%4==0,'unexpected fault')
            elif b==9:
                require(mode=='check','unexpected check')
        elif k==s.DECISION and not a:
            once(decisions,b,pos)
        elif k==s.CALLBACK and not a:
            once(callbacks,b,(pos,c))
        elif k==s.RING_COMPARE:
            once(ring,a,pos)
            require(mode=='check' and b and not c,'input changed at game submit')
            n['rechecked_groups']+=1
            n['rechecked_ranges']+=b
        elif k==s.GRANT:
            require(i not in assigned,'duplicate grant after release')
            grants.add(i)
            if a==0:
                by_grant.setdefault(b,[]).append(i)
        elif k==r.RELEASE and begun is not None:
            if i:
                once(assigned,i,begun)
            else:
                # The recorder assigns IDs at enqueue. On the first cut it
                # can drain a prefix already enqueued before tracing began.
                require(begun==min(frames),'unidentified job on an interior cut')
                partial=begun
                n['prefix_without_id']+=1
        elif k==r.ADD and i:
            once(adds,i,(pos,a))
            if i in assigned:
                require(assigned[i]==begun,'late packet')
        elif k==r.NATIVE and i in assigned:
            tags[assigned[i]].append(a)
            once(native,i,a)
        elif k==s.CLOSED and a in frames:
            require(begun==a and b,'close without seal')
            once(closed,a,(pos,b,c))
            begun=None
        elif k==s.ACK and a in frames:
            require(a in closed and a in entry and not c and b>=closed[a][1],
                    'ack missing, extra jobs or timeline behind')
            once(ack,a,(pos,b))
        elif k==r.SUBMIT:
            once(sent,a,pos)
            submitted_ns[a]=t
        elif k==s.DISPLAY:
            if c==1:
                first[a]=pos
            if a in first:
                once(ticks[a],c,pos)
        elif k==s.PIXELS:
            require(c!=2**64-1 and b and not (c&0xffffffff) and (c>>62)&1,
                    'bad readback or control')
            if a in first:
                once(seen,a,(pos,b,(c>>32)&0x3fffffff,c>>63))
    require(frames and len(frames)>=minimum,'no frame decisions')
    for tick,(pos,total,visible,overlay) in seen.items():
        events=ticks[tick]
        if 5 not in events: # last event of the capture can cut the fence
            require(tick==max(seen),'missing fence')
            continue
        require(all(j in events for j in (1,2,3,4,5)) and
                events[1]<events[3]<events[4]<pos<events[5] and
                events[1]<events[2]<events[5], 'display chain')
        require(0<visible<=total,'empty image')
        n['pixel_pairs']+=1
        n['window_overlay']+=overlay
        n['pixels']+=total
    if pixels:
        require(all(tick in seen for tick,ev in ticks.items() if {1,2,3,4,5}<=ev.keys()),
                'completed presentation has no pair')
        require(n['pixel_pairs']>=max(1,minimum//2),'too few delivered images')
    for frame,(pos,why,size) in frames.items():
        if frame==max(frames) and frame not in callbacks:
            continue
        require(frame in decisions and frame in callbacks and frame in entry and
                offers[frame][0]<entry[frame]<decisions[frame]<callbacks[frame][0],
                'missing or misplaced game callback')
        if not why:
            require(frame in ack and decisions[frame]<ack[frame][0]<callbacks[frame][0]
                    and ack[frame][1]==callbacks[frame][1] and frame not in by_grant,
                    'bad timeline at acknowledgment')
        elif why in (8,9):
            original=by_grant.get(frame,[])
            workload=[i for i in original if i in adds]
            require(len(workload)==size & 0xffffffff and
                    all(decisions[frame]<adds[i][0]<callbacks[frame][0] and
                        adds[i][1]<=callbacks[frame][1] for i in workload),
                    'fallback did not carry graphics to completion')
            n['legacy_frames']+=1
            if why==9:
                require(frame in ring and pos<ring[frame]<decisions[frame],
                        'input samples do not cover the handoff')
    if mode=='check':
        require(n['reason_9']>=minimum and n['rechecked_groups']>=minimum,'missing read-only proof')
        return dict(n)
    counts=Counter(assigned.values())
    gfx=Counter()
    final=Counter()
    for i,frame in assigned.items():
        if frame not in ack and frame==last:
            continue
        require(i in adds and adds[i][0]<closed[frame][0],'missing record')
        final[frame]=max(final[frame],adds[i][1])
        gfx[frame]+=i not in grants
        if i not in grants:
            groups[frame].add(adds[i][1])
    for i,tag in native.items():
        frame=assigned[i]
        if frame!=partial and frame in ack and adds[i][1] in sent:
            n['tag_'+str(tag)+'_submitted_before_guest']+=sent[adds[i][1]]<entry[frame]
    refused=set()
    for a,(start,why,size) in frames.items():
        if why:
            if why==8:
                refused.add(a)
            continue
        if a==partial:
            n['truncated_start']+=1
            continue
        if a==last and a not in ack:
            n['truncated_tail']+=1
            continue
        require(a in ack and a in closed and a in entry,'missing completion')
        end,value,marks=closed[a]
        require(start<end<ack[a][0] and entry[a]<ack[a][0],'invalid interval')
        require(gfx[a]==size&0xffffffff and counts[a]==(size&0xffffffff)+(size>>32),
                'legacy grant for sealed job or partial graphics list')
        require(final[a]==value and sorted(tags[a])==[1,1,2],'unproven native packet')
        if value not in sent:
            require(a==last,'missing GPU submission')
            n['truncated_tail']+=1
            continue
        require(all(v in sent for v in groups[a]),'missing graphics submission')
        n['complete']+=1
        n['graphics_submissions']+=len(groups[a])
        n['any_submit_before_guest']+=any(sent[v]<entry[a] for v in groups[a])
        n['graphics']+=gfx[a]
        n['external']+=counts[a]-gfx[a]
        n['markers']+=marks
        n['closed_before_guest']+=end<entry[a]
        if sent[value]<entry[a]:
            require(all(sent[v]<entry[a] and submitted_ns[v]<=entry_ns[a] for v in groups[a]),
                    'unproven early submission')
            gap=entry_ns[a]-submitted_ns[value]
            n['minimum_lead_ns']=min(n.get('minimum_lead_ns',gap),gap)
            n['submitted_before_guest']+=1
        n['submitted_before_ack']+=sent[value]<ack[a][0]
        if a-1 in refused:
            n['recovered']+=1
    require(n['complete']>=minimum,'no genuine independent frames')
    if mode=='probe':
        require(n['submitted_before_guest']>=minimum,'no complete GPU submission before guest')
        require(n['closed_before_guest']>=minimum,'not distinguishable from ordinary release')
    if mode=='pulse':
        require(n['recovered']>=2,'no recovery')
    return dict(n)


def counters(before,after,mode):
    target={'off':0,'check':1,'pulse':2,'probe':3,'1':4}[mode]
    require(before['mode']==after['mode']==target,'wrong setting')
    delta={k:v-before[k] for k,v in after.items() if k!='mode'}
    require(not any(after[k] for k in ('after','failed','changed')),'release or version fault')
    if target>1:
        require(delta['sent']>0 and delta['ack']>0 and delta['jobs']>0,'never reached scheduler')
    elif target==1:
        require(delta['checked']>0 and not after['sent'],'inactive check')
    else:
        require(not after['sent'],'active baseline')
    return delta


def check_pace(data,mode):
    require(mode in ('1','off') and len(data['windows'])==3,'expected three fixed windows')
    for w in data['windows']:
        m=w['seal']
        require(w['ok'] and w['count']==len(w['ms'])>=30 and min(w['ms'])>0 and max(w['ms'])<2000,
                'incomplete timing')
        require(w['clock']>0 and w['cpu_ms']>0 and 0<=w['gpu_busy']<=100 and not w['ahead']
                and not w['transfers']['sent'],'other arm or absent load')
        require(not (m['failed'] or m['changed'] or m['after']),'bad window')
        require((m['sent']>0)==(mode=='1'),'wrong benchmark arm')
        if mode=='1':
            require(m['sent']==m['offered'] and abs(m['sent']-m['ack'])<=1,'mixed arm')


def compare(paths):
    import compare_pace
    require(len(paths)==4 and len(set(p.resolve() for p in paths))==4,'need four distinct runs')
    builds=set()
    runs=[]
    for path,mode in zip(paths,('off','1','1','off')):
        judge.report(path,'native')
        builds.add((path/'lib.sha256').read_text().split()[0])
        data=imports.read(path,'pace')
        counters(data['before']['seal'],data['after']['seal'],mode)
        check_pace(data,mode)
        runs.append(data['windows'])
    require(len(builds)==1,'mixed builds')
    def aggregate(rows):
        out=compare_pace.stats(rows)
        for k in ('cpu_ms','other_cpu_ms','gfx_ms','gpu_busy'):
            if all(r[k] is not None for r in rows):
                out[k]=sum(r[k]*r['count'] for r in rows)/out['frames']
        out['sealed']=sum(r['seal']['sent'] for r in rows)
        return out
    stats=[aggregate(rows) for rows in runs]
    return dict(build=builds.pop(),runs=stats,baseline=aggregate(runs[0]+runs[3]),
                sealed=aggregate(runs[1]+runs[2]),
                delta_fps=[stats[b]['fps']-stats[a]['fps'] for a,b in [(0,1),(3,2)]])


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('folder',type=Path)
    parser.add_argument('mode',choices=('off','check','pulse','probe','1'))
    parser.add_argument('--pixels',action='store_true')
    parser.add_argument('--picture',action='store_true')
    args=parser.parse_args()
    folder=args.folder
    result=judge.report(folder,'native',picture=args.picture)
    if (folder/'pace.json').exists():
        data=imports.read(folder,'pace')
        result['seal']=counters(data['before']['seal'],data['after']['seal'],args.mode)
        check_pace(data,args.mode)
    else:
        def meter(at):
            return imports.read(folder,at)['stats']['vkb']['compute']['stream']['recorder']['release_at_submit']['frame_seal']
        result['seal']=counters(meter('before'),meter('after'),args.mode)
        raw,_=imports.load(folder)
        result['path']=analyze(r.EVENT.iter_unpack(raw),args.mode,args.pixels,25 if args.mode=='pulse' else 35)
    print(json.dumps(result,indent=2))


if __name__=='__main__':
    main()
