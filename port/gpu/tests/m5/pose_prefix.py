# SPDX-License-Identifier: GPL-2.0-or-later
"""Counterfactual only. Look back from actual pose batches to the last Hold.
Bound how much could move while preserving the original physical order.
This uses later observations and cannot authorize any release.
"""
import argparse
from collections import Counter, defaultdict
from pathlib import Path
import json
import statistics

import handoff as h
import imports
import receipts as s
import release_audit as r
import snapshots as snap
import versions as v


def hazard(a,b):
    return any(k==key and (w or write) and lo<end and begin<hi
               for k,lo,hi,w in a for key,begin,end,write in b)


def eligible(flags,private,known,retained):
    # A single private pose is required. Exactly the remaining buffer
    # reads must be watched and retained. A rewrite always stops the scan.
    if not private or flags[h.UNKNOWN]!=1:
        return 'original'
    if flags[h.CHANGE]:
        return 'changed'
    if not retained or flags[h.MATCH|h.WATCH]!=retained:
        return 'ticket'
    if not known or known!=retained+1 or sum(flags.values())!=known:
        return 'uncertain'
    return ''


def before_pose(held, enq, decisions, grant, needs, admitted, actual, end):
    # Mark jobs have no Release event. They resolve in queue order after
    # their own grant and every signal generation named by a wait.
    tail,when,prior={},{},{}
    for i in held:
        _,q,mark=enq[i]
        prior[i]=tail.get(q,-1)
        if i in admitted:
            if prior[i]<0 or i in grant:
                raise ValueError('bad admission')
            finish=prior[i]
        else:
            pub=grant.get(i)
            if pub and (pub[0]!=q or pub[2]):
                raise ValueError('grant queue or emergency')
            finish=max(prior[i],decisions[pub[:2]] if pub else end)
        if mark==r.WAIT:
            if not needs.get(i):
                raise ValueError('missing signal')
            for j in needs[i]:
                if j not in when or enq[j][2]!=r.SIGNAL:
                    raise ValueError('unresolved signal')
                finish=max(finish,when[j])
        if not mark and actual.get(i,end)!=finish:
            raise ValueError('release prediction failed')
        tail[q]=when[i]=finish
    return prior


def review(raw,maps):
    enq,program,hold,grant,order,add,issued,cut={}, {}, {}, {}, {}, {}, {}, {}
    adds_at={}
    batches=defaultdict(list)
    uses=defaultdict(set)
    flags=defaultdict(Counter)
    pose=set()
    binds=set()
    stamps=defaultdict(list)
    labels={}
    async_submit=[]
    queues=Counter()
    values={}
    sent={}
    chunked=set()
    late_programs=Counter()
    seen_release={}
    decisions,needs,admitted={},defaultdict(list),set()
    current=-1
    prepared=defaultdict(list)
    for n,(t,a,b,c,i,k,_,_) in enumerate(r.EVENT.iter_unpack(raw)):
        if k==s.DECISION:
            current=n
            decisions[a,b]=n
        if k==s.NEEDS:
            needs[i].append(a)
        if k==s.ADMITTED:
            admitted.add(i)
        if k==s.DECISION and not a:
            cut[b]=n,t
        if k==s.DECISION and 0<a<=64:
            async_submit.append((n,a))
        if k==r.CHUNK:
            chunked.add(a)
        if k==r.SUBMIT:
            sent[a]=n
        if not i:
            continue
        if k==r.ENQ:
            enq[i]=a&255,(a>>8)&255,(a>>16)&255
        elif k==r.HOLD:
            hold[i]=n,t
        elif k==r.RELEASE:
            seen_release[i]=current
        elif k==s.GRANT:
            grant[i]=a,b,c
        elif k==r.ADD:
            if i in order:
                raise ValueError('duplicate add')
            order[i]=len(add)
            add[i]=n
            values[i]=a
            adds_at[i]=t
        elif k==r.USE:
            uses[i].add(v.decode(a,b,c,maps))
        elif k==v.PREPARED_USE:
            prepared[i].append(v.decode(a,b,c,maps))
        elif k==h.CUT:
            batches[a].append(i)
            labels[i]=b
        elif k==h.VERSION:
            flags[i][a>>32]+=1
            if a>>32==h.MATCH|h.WATCH:
                stamps[i].append(b)
        elif k==v.CHECKED and not (a>>25&1):
            program[i]=f'{c:08x}'
        elif k==snap.READ and a>>62&1:
            pose.add(i)
        elif k==snap.BIND and a>>63:
            if i in pose:
                binds.add(i)
        elif k==h.KEEP:
            issued[i]=b

    ids=list(add)
    counts,classes,preceding,windows,missing=Counter(),Counter(),Counter(),[],Counter()
    stops=Counter()
    position=Counter()
    interrupted=Counter()
    prior_graphics=Counter()
    at_end=len(raw)//r.EVENT.size
    prior=before_pose([j for j in hold if j in enq],enq,decisions,grant,needs,
                      admitted,seen_release,at_end)
    first=0

    later=[]
    sides=Counter()
    logical=defaultdict(list)
    for j in hold:
        if j in grant and grant[j][0]==0:
            logical[grant[j][1]].append(j)
    by_cut=sorted(batches,key=lambda seq:cut[seq])
    for seq in by_cut:
        js=[i for i in batches[seq] if program.get(i) in snap.POSE]
        if not js:
            continue
        if js!=sorted(js,key=lambda j:order[j]):
            raise ValueError('pose order changed')
        if not all(i in hold and i in order and grant.get(i)==(0,seq,0)
                   and enq[i]==(v.DISPATCH,0,0) for i in js):
            raise ValueError('incomplete pose publication')
        last,ts=max(hold[i] for i in js)
        if last>=cut[seq][0]:
            raise ValueError('late hold')
        counts['groups']+=1
        counts['poses']+=len(js)
        counts['snapshot_seen']+=len(pose.intersection(js))
        counts['snapshot_bound']+=len(binds.intersection(js))
        counts['shared_ticket']+=len(issued.keys() & set(js))
        for i in js:
            if not prepared[i] or not set(prepared[i]).issubset(uses[i]):
                raise ValueError('binding not recorded')
            for bits,num in flags[i].items():
                classes[bits]+=num
        windows.append((cut[seq][1]-ts)/1e6)
        start=min(order[i] for i in js)
        stop=max(order[i] for i in js)+1
        if first>start:
            raise ValueError('reversed release')
        while first<start and add[ids[first]]<last:
            first+=1
        earlier=ids[first:start]
        # Hold order also contains labels with no graphics commands.
        pending=[j for j in logical[seq] if hold[j][0]<hold[js[0]][0]]
        if prior[js[0]]>=last:
            counts['old_graphics_at_hold']+=1
        for j in pending:
            prior_graphics[str(enq[j])]+=1
        length=0
        for j in ids[start:stop]:
            if j not in js:
                interrupted[str(enq.get(j))]+=1
                stops['interleaved']+=1
                break
            reason=eligible(flags[j],j in binds,sum(not x[3] for x in prepared[j]),issued.get(j))
            if not reason and any(value>labels[j] for value in stamps[j]):
                reason='write still open at binding'
            if reason:
                late_programs[program[j]]+=1
                stops[reason]+=1
                break
            length+=1
        else:
            stops['full']+=1
        position[length]+=1
        if not pending and start and max(prior[js[0]],add[ids[start-1]])<cut[seq][0]:
            # A different queue decision is a possible physical cut only
            # after earlier work has entered the stream. Never piggyback on
            # a decision whose own jobs have yet to be processed here.
            ready=max(last,prior[js[0]],add[ids[start-1]])
            opportunities=[(n,q) for n,q in async_submit if ready<n<cut[seq][0]]
            if length and opportunities:
                counts['existing_later_cut']+=1
                when,q=opportunities[0]
                queues[q]+=1
                predecessor=values[ids[start-1]]
                if predecessor in chunked:
                    counts['split_predecessor']+=1
                if predecessor<values[js[0]] and sent.get(predecessor,at_end)<when:
                    counts['predecessor_submitted_before_cut']+=1
                successor=values[js[0]]
                if predecessor not in sent or successor not in sent or sent[predecessor]>sent[successor]:
                    raise ValueError('missing or reversed GPU submit')
                if sent[predecessor]>=cut[seq][0]:
                    counts['submit_event_after_graphics']+=1
                if predecessor==successor:
                    counts['same_physical_submission']+=1
            counts['candidate_dispatches']+=length
            counts['candidate_groups']+=bool(length)
        counts['prefix_clear']+=not earlier
        # The original last preceding add must be observed before the
        # graphics grant. An earlier unit in the same Add loop does not count.
        at,now=cut[seq]
        if start and add[ids[start-1]]<at:
            later.append((now-max(ts,adds_at[ids[start-1]]))/1e6)
        for j in earlier:
            if add[j]>=at:
                sides[str(enq.get(j))]+=1
        counts['unobstructed_before_grant']=len(later)
        counts['contiguous']+=stop-start==len(js)
        counts['pending_before']+=len(earlier)
        bound=set().union(*(uses[i] for i in js))
        for j in earlier:
            label=(str(enq.get(j,('?','?','?'))),program.get(j,'other'))
            preceding[str(label)]+=1
            if not uses[j]:
                missing[str(label)]+=1
            elif hazard(uses[j],bound):
                counts['crossing_with_overlap']+=1
        first=stop
    if not windows:
        raise ValueError('no observations')
    # Emit explicit zeros for absence of GPU execution evidence.
    for name in ('predecessor_submitted_before_cut','submit_event_after_graphics',
                 'split_predecessor','same_physical_submission','crossing_with_overlap'):
        counts[name]+=0
    return dict(counts=counts,versions=classes,queue_decisions=queues,stops=stops,position=position,
                interrupted=interrupted,prior_graphics=prior_graphics,blocked_by=late_programs,
                median_ms_to_grant=round(statistics.median(windows),3),
                median_ms_after_prefix=round(statistics.median(later),3) if later else None,
                requires_graphics_cut=sides,preceding=preceding,without_uses=missing)


if __name__=='__main__':
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('folder',type=Path)
    print(json.dumps(review(*imports.load(p.parse_args().folder)),indent=2))
