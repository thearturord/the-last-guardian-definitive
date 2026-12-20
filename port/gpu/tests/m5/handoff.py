# SPDX-License-Identifier: GPL-2.0-or-later
"""Audit the allocation ticket for a graphics group. Never authorize a submit."""
import argparse
from collections import Counter, defaultdict
from pathlib import Path
import json

import boundaries as bb
import imports
import producer_groups as pg
import receipts
import release_audit as r
import versions as v

READ, VERSION, CUT, KEEP = range(58,62)
MATCH, WATCH, CHANGE, REBIND, BUSY, UNKNOWN = 1, 2, 4, 8, 16, 32


def classify(flags, address, identity, before, after, bind_label, cut_label):
    if bind_label > cut_label:
        raise ValueError('write label reversed')
    if flags in (MATCH, MATCH | WATCH):
        if not address or not identity or before != after:
            raise ValueError('invalid match')
        if not flags & WATCH:
            return 'unwatchable'
        if after > cut_label:
            return 'open_at_cut'
        if before > bind_label:
            return 'open_at_bind'
        return 'unchanged' if before else 'no_announced_write'
    if flags == CHANGE:
        if before == after:
            raise ValueError('invalid change')
        return 'rewritten'
    if after or flags not in (REBIND, BUSY, UNKNOWN):
        raise ValueError('invalid binding status')
    return {REBIND:'rebound', BUSY:'busy', UNKNOWN:'unknown'}[flags]


def check_job(job, decl, actual, readings, versions, cuts, grant, keep):
    if job not in cuts or job not in grant:
        raise ValueError('missing cut or grant')
    seq, bind_label, cut_label = cuts[job]
    if not seq or grant[job] != (0,seq,0):
        raise ValueError('wrong graphics publication')
    read = {i:u for i,u in enumerate(decl) if not u[3]}
    if read.keys()!=readings.keys() or read.keys()!=versions.keys():
        raise ValueError('incomplete read receipts')
    results = []
    matched = 0
    for i,(key,lo,hi,_) in read.items():
        if (key,lo,hi,0) not in actual:
            raise ValueError('published read absent from recording')
        address, identity = readings[i]
        flags, old, new = versions[i]
        status = classify(flags,address,identity,old,new,bind_label,cut_label)
        matched += bool(flags & MATCH)
        results.append((key,lo,hi,address,identity,old,status))
    expected = (seq,matched,len(read)) if matched else None
    if keep.get(job) != expected:
        raise ValueError('missing or inconsistent ticket')
    return results


def ring_info(folder):
    def sample(name):
        objects=imports.read(folder,name)['stats']['vkb_objects']
        ring=objects['frame_ring_in_device_memory']
        source=objects['in_place_sources']['ring']
        if not (ring['on'] and ring['base']==source['base'] and source['mb']>0
                and ring['route']=='device memory, placed below 40 bits'):
            raise ValueError('no matching placed frame ring')
        return ring['base'],source['mb']<<20
    before=sample('before')
    if before!=sample('after'):
        raise ValueError('ring changed during capture')
    return before


def ring_read(info,address,lo,hi):
    # InVramRing reserves 16 MiB after the logical end. Count these
    # descriptors separately. Neither size proves which bytes a shader reads.
    base,size=info
    if not base or address!=base+lo or not 0<=lo<size or not lo<hi<=size+(16<<20):
        return 'unidentified'
    return 'extends_into_slack' if hi>size else 'within_ring'


def split_ranges(ranges):
    # A range length is not a shader access bound. Do not combine the
    # large skin descriptor with independent, smaller allocations inside it.
    small=sorted((lo,hi) for _,lo,hi in ranges if hi-lo!=4<<20)
    end=total=0
    for lo,hi in small:
        total+=max(0,hi-max(lo,end))
        end=max(end,hi)
    return len(ranges)-len(small),len(small),total


def following(writes,order,job,lo,hi):
    # Recording threads may overlap. Only use the stream's addition order
    # on this single queue. A later overlapping writer is a candidate, not
    # proof that it was the source of the object-wide content stamp.
    return min((j for j,x,y in writes if j in order and order[j]>order[job]
                and x<hi and y>lo), key=order.get,default=None)


def audit(raw,maps,completed,ring=None):
    source=v.early(v.prediction_events(raw,True),maps,logical_queues=True,uploads=True)
    by_epoch,epoch={},0
    decl,actual=defaultdict(list),defaultdict(set)
    readings,versions=defaultdict(dict),defaultdict(dict)
    cuts,keep,grant,shader,draw={},{},{},{},{}
    stages=defaultdict(list)
    timeline,submitted={},{}
    writes,order=defaultdict(list),{}
    candidates,ring_counts=Counter(),Counter()
    ring_handles=set()
    by_frame=defaultdict(set)
    through=0

    def put(d,k,x):
        if k in d:
            raise ValueError('duplicate evidence')
        d[k]=x

    active_seal=None
    sealed=set()
    for _,a,b,c,i,k,_,_ in r.EVENT.iter_unpack(raw):
        if k==receipts.VERDICT and b==0:
            active_seal=a | (1<<61)
        if k==receipts.CLOSED:
            active_seal=None
        if k==CUT and a>>61:
            if active_seal!=a:
                raise ValueError('receipt outside the frame seal')
            sealed.add(i)
            put(grant,i,(0,a,0))  # publication identity, no game grant event
        if k==r.FLIP:
            epoch+=1
        if k==r.ROUTE:
            raise ValueError('different timeline domains')
        if k==r.SUBMIT:
            put(submitted,a,True)
        if k==receipts.COMPLETE and not b:
            through=max(through,a)
        if not i:
            continue
        if k==r.ADD:
            put(timeline,i,a)
            order[i]=(a,len(order))
        if k in (r.HOLD,bb.FROZEN):
            by_epoch.setdefault(i,epoch)
        if k in (r.HOLD,CUT,receipts.GRANT,r.RELEASE,r.ADD,r.BEGIN,KEEP,r.END):
            stages[i].append(k)
        if k==v.PREPARED_USE:
            decl[i].append(v.decode(a,b,c,{}))
        elif k==r.USE:
            u=v.decode(a,b,c,{})
            actual[i].add(u)
            if u[3]:
                writes[u[0]].append((i,u[1],u[2]))
        elif k==READ:
            put(readings[i],a,(b,c))
        elif k==VERSION:
            put(versions[i],a&0xffffffff,(a>>32,b,c))
        elif k in (CUT,KEEP,receipts.GRANT):
            put({CUT:cuts,KEEP:keep,receipts.GRANT:grant}[k],i,(a,b,c))
        elif k==r.NATIVE:
            draw[i]=a
        elif k==v.CHECKED and not (a>>25&1):
            shader[i]=f'{c:08x}'

    if any(source.draws.get(i)!=tag for i,tag in draw.items()):
        raise ValueError('native pass without declaration')
    selected=set()
    for i,tag,upstream,_,_ in pg.groups(source,by_epoch,preserve=True):
        if i in draw:
            if draw[i]!=tag:
                raise ValueError('incorrect native pass')
            selected.update(upstream)
    if not selected or not cuts:
        raise ValueError('no producer handoff evidence')
    # A previous shader write may be partial. Keep all reads in the
    # inventory. Separately count reads with no full prior declaration.
    stats,external,all_reads=Counter(),Counter(),Counter()
    programs=defaultdict(Counter)
    identities=defaultdict(set)
    histories=defaultdict(set)
    frame_keys=defaultdict(set)
    first,previous={},{}
    final_by_cut=defaultdict(int)
    examples=Counter()
    epoch=None
    for i in source.order:
        if by_epoch[i]!=epoch:
            epoch=by_epoch[i]
            state=v.Frontier()
        if i in selected:
            out=check_job(i,decl[i],actual[i],readings[i],versions[i],cuts,grant,keep)
            if stages[i] != [r.HOLD,CUT]+([] if i in sealed else [receipts.GRANT])+[r.RELEASE,r.ADD,r.BEGIN]+([KEEP] if i in keep else [])+[r.END]:
                raise ValueError('producer lifetime order')
            value=timeline.get(i,0)
            if not value or value>completed or value not in submitted:
                raise ValueError('no GPU completion for producer')
            seq=cuts[i][0]
            final_by_cut[seq]=max(final_by_cut[seq],value)
            stats['sealed_dispatches']+=i in sealed
            stats['dispatches']+=1
            stats['jobs_retained']+=i in keep
            stats['jobs_with_reads']+=bool(out)
            stats['jobs_all_reads_pinned']+=bool(out) and keep.get(i,(0,0))[1]==len(out)
            missing=False
            for key,lo,hi,address,identity,stamp,status in out:
                all_reads[status]+=1
                if status=='rewritten':
                    nxt=following(writes[key],order,i,lo,hi)
                    dst=shader.get(nxt,'other') if nxt else 'unseen'
                    candidates[(shader[i],dst,grant[i]==grant.get(nxt),epoch==by_epoch.get(nxt))]+=1
                if status=='unknown' and key[0]=='buffer' and ring:
                    result=ring_read(ring,address,lo,hi)
                    ring_counts[result]+=1
                    if result!='unidentified':
                        ring_handles.add(key)
                        by_frame[epoch].add((key,lo,hi))
                normalized=v.decode(key[1],lo|((key[0]=='image')<<62),hi,maps)
                _,uncovered=state.prior(*normalized[:3])
                if not uncovered:
                    continue
                missing=True
                external[status]+=1
                programs[shader[i]][status]+=1
                examples[(status,key[0],hi-lo)]+=1
                if status in ('unknown','rebound','busy','rewritten'):
                    continue
                identities[key].add(identity)
                owner=(key,identity)
                histories[owner].add(stamp)
                frame_keys[epoch].add(owner)
                first.setdefault(owner,stamp)
                previous[owner]=stamp
            stats['external_jobs']+=missing
        for key,lo,hi,write in source.uses.get(i,()):
            if write:
                state.write(key,lo,hi,i)
    if stats['dispatches']!=len(selected):
        raise ValueError('missing producer')
    stats['graphics_groups']=len({cuts[i][0] for i in selected})
    stats['groups_completed_after_trace']=sum(val>through for val in final_by_cut.values())
    stats['retained_external_objects']=len(histories)
    stats['objects_with_multiple_observed_stamps']=sum(len(s)>1 for s in histories.values())
    stats['multiple_ids_per_handle']=sum(len(s)>1 for s in identities.values())
    stats['stamp_differs_first_last']=sum(first[k]!=previous[k] for k in first)
    stats['present_every_interval']=len(set.intersection(*frame_keys.values())) if frame_keys else 0
    ring_counts['handles']=len(ring_handles)
    if len(ring_handles)>1 or any(k in maps for _,k in ring_handles):
        raise ValueError('ambiguous ring backing')
    split=Counter(split_ranges(s) for s in by_frame.values())
    return dict(counts=stats,ring=ring_counts,
                ranges_by_size=[dict(four_mib=m,others=n,other_union_bytes=b,intervals=c)
                                for (m,n,b),c in sorted(split.items())],
                distinct_ring_ranges=Counter(len(s) for s in by_frame.values()),
                following_writers=[dict(reader=k[0],writer=k[1],same_grant=k[2],
                                        same_interval=k[3],reads=n)
                                   for k,n in sorted(candidates.items())],
                reads=all_reads,external_reads=external,external_by_program=programs,
                frequent_external=[(*k,c) for k,c in examples.most_common(16)],
                last_gpu_value=max(final_by_cut.values()),completed=completed,
                scope='graphics publication and allocation lifetime only, test independent submission with seal.py')


if __name__=='__main__':
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('folder',type=Path)
    folder=p.parse_args().folder
    before,after=(imports.report(folder,k) for k in ('before','after'))
    if before['mode']!=after['mode'] or before['completed']>after['completed']:
        raise ValueError('changed completion domain')
    print(json.dumps(audit(*imports.load(folder),after['completed'],ring_info(folder)),indent=2))
