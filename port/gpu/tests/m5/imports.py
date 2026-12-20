# SPDX-License-Identifier: GPL-2.0-or-later
"""Cross-frame audit. Only a registered full write can replace imported contents.
Timeline completion protects observed references, never unknown future users.
"""
import argparse
from collections import Counter, defaultdict
import json
from pathlib import Path
import boundaries as bb
import release_audit as r
import receipts
import spans
import versions as v

MASK_USE, MASK_TARGETS = 54, 55


def read(folder,name):
    return json.loads((folder/(name+'.json')).read_text())


def load(folder):
    meta=read(folder,'capture')
    raw=Path(meta['dump']['written']).read_bytes()
    if (meta['status']['dropped'] or meta['dump']['dropped'] or meta['status']['frames_left']
        or len(raw)!=meta['dump']['events']*r.EVENT.size or
        Path(meta['dump']['written']).stem!=folder.name):
        raise ValueError('incomplete or mismatched capture')
    def windows(name):
        return {k:(m,off,n) for k,m,off,n in read(folder,name)}
    maps=windows('windows')
    if maps!=windows('buffers-before'):
        raise ValueError('memory mapping changed')
    return raw,maps


def report(folder,name):
    return read(folder,name)['stats']['vkb']['compute']['stream']['recorder']['release_at_submit'].get('transfer_plan',{})


def draw_limits(raw,maps):
    """Freeze the producer prediction first. Look up actual grants only to
    test the counterfactual of sending every draw immediately at Hold."""
    early=v.early(v.prediction_events(raw,True),maps,logical_queues=True,uploads=True)
    deps,roots=v.predict(early)
    counts=defaultdict(Counter)
    granted=set()
    for _,_,_,_,i,k,_,_ in r.EVENT.iter_unpack(raw):
        if k==receipts.GRANT:
            granted.add(i)
        if k!=r.HOLD or i not in early.draws:
            continue
        stats=counts['shadow' if early.draws[i]==1 else 'camera']
        pending=deps[i]-early.uploads-granted
        stats['held']+=1
        stats['awaiting_dispatch']+=bool(pending)
        stats['pending_edges']+=len(pending)
        stats['external_reads']+=bool(roots[i])
        stats['unknown_bindings']+=i in early.unknown
    return dict(counts)


def inventory(raw,maps,after=0,manifest=None,*,pin_start=False):
    # Add order, never worker finish order. Epochs are resolver flip intervals.
    # Split overlaps at every observed access boundary. A byte that was
    # touched is not necessarily initialized. Even a storage image write can
    # carry old pixels through to later passes.
    epochs={}
    epochs_at={}
    roles={}
    markers={}
    programs=defaultdict(set)
    locations={}
    allocation_ids={}
    kinds={}
    frozen={}
    epoch=last=done=0
    uses=defaultdict(set)
    sources=defaultdict(set)
    aliases=Counter()
    pinned=set()
    anonymous=0
    closed=False
    for _,a,b,c,i,k,_,_ in r.EVENT.iter_unpack(raw):
        if k==r.ROUTE:
            raise ValueError('side lane not modeled')
        if k==r.FLIP:
            epoch+=1
        if k==receipts.COMPLETE and not b:
            done=max(done,a)
        if not i:
            if pin_start and k==r.ADD:
                # Jobs queued before arming have no capture ID. Only
                # tolerate one inherited submission before the first flip.
                if epoch or closed or not a or (anonymous and anonymous!=a):
                    raise ValueError('ambiguous inherited submission')
                anonymous=a
                aliases['inherited_adds']+=1
            if anonymous and k==r.SUBMIT and a==anonymous:
                closed=True
            if k in (r.USE,bb.CHOSEN_USE,MASK_USE):
                aliases['unknown_id']+=1
                if pin_start:
                    if epoch or closed or not anonymous or not a or k!=r.USE:
                        raise ValueError('unbounded anonymous use')
                    key,lo,hi,_=v.decode(a,b,c,maps)
                    pinned.add((key,lo,hi))
                    aliases['retained_at_start']+=1
            continue
        if k==r.ENQ:
            kinds[i]=a&255
        if k==bb.SOURCE:
            markers[i]=(a,b)
        if k==v.CHECKED and not (a>>25&1) and kinds.get(i)==v.DISPATCH:
            programs[i].add(c)
        if k==r.ADD:
            if not a or i in epochs or a<last:
                raise ValueError('unordered or duplicate timeline')
            last=a
            epochs[i]=a
            epochs_at[i]=epoch
        if k==r.NATIVE:
            roles[i]='shadow' if a==1 else 'camera'
        if k==bb.CHOSEN:
            roles[i]='combine' if a==bb.COMBINE else 'lighting'
        if k==MASK_TARGETS:
            roles[i]='mask'
        if k==bb.FROZEN:
            frozen[i]=(a,b)
            roles[i]='upload'
        if k in (r.USE,bb.CHOSEN_USE,MASK_USE):
            if not a:
                aliases['unknown_handle']+=1
                continue
            key,lo,hi,write=v.decode(a,b,c,maps)
            if key[0]=='mapped':
                sources[key].add(a)
            uses[i].add((key,lo,hi,write))
    if after and after<done:
        raise ValueError('completion went backwards')
    if anonymous and (not closed or not epoch or anonymous>last or after<last):
        raise ValueError('unretired inherited work')
    aliases['mapped_allocations']=len(sources)
    aliases['multi_handle_mappings']=sum(len(s)>1 for s in sources.values())
    aliases['unjoined_uses']=sum(len(u) for j,u in uses.items() if j not in epochs)
    touched=v.Frontier()
    full=v.Frontier()
    rows=defaultdict(list)
    inherited=v.Frontier()
    for key,lo,hi in pinned:
        # A conservative bound, never inferred writer or job identity.
        rows[key].append((lo,hi,last,False))
        inherited.write(key,lo,hi,1)
    if anonymous:
        aliases['inherited_stamp']=anonymous
        aliases['pin_through']=last
    counts=defaultdict(Counter)
    imports=defaultdict(set)
    records={}
    def writer_label(job):
        if job in roles:
            return roles[job]
        if kinds.get(job)==v.DISPATCH and len(programs[job])==1:
            return 'dispatch-%08x'%next(iter(programs[job]))
        return 'work-%d'%kinds.get(job,-1)

    for i,stamp in epochs.items():
        selected=i in roles
        if i in frozen:
            h,n=frozen[i]
            if i in markers:
                if locations.setdefault(h,markers[i])!=markers[i]:
                    raise ValueError('frozen buffer changed generation')
            if uses[i]!={(('buffer',h),0,n,1)}:
                raise ValueError('unproven full overwrite')
        for key,lo,hi,write in uses[i]:
            rows[key].append((lo,hi,stamp,selected))
            if not selected or write:
                continue
            role=roles[i]+'.'+key[0]
            prev,missing=touched.prior(key,lo,hi)
            _,external=full.prior(key,lo,hi)
            stats=counts[role]
            stats['reads']+=1
            if any(epochs_at[j]<epochs_at[i] for j in prev):
                stats['previous_interval']+=1
            if missing:
                stats['no_complete_declared_coverage']+=1
            held=bool(inherited.prior(key,lo,hi)[0])
            if held:
                stats['overlaps_inherited']+=1
            if held or external or missing or any(j not in frozen for j in prev):
                stats['requires_external_contract']+=1
                imports[role].add((key,lo,hi))
                if manifest is not None:
                    ident=allocation_ids.setdefault(key,len(allocation_ids)+1)
                    entry=records.setdefault((role,key,lo,hi),dict(
                        role=role,resource=ident,lo=lo,hi=hi,first_job=i,last_job=i,
                        first_stamp=stamp,last_stamp=stamp,prior_interval=0,
                        gaps=0,jobs=0,pinned=held,writers=Counter()))
                    entry['last_job']=i
                    entry['last_stamp']=stamp
                    entry['jobs']+=1
                    entry['gaps']+=int(bool(missing))
                    entry['prior_interval']+=int(any(epochs_at[j]<epochs_at[i] for j in prev))
                    entry['writers'].update(writer_label(j) for j in prev)
            else:
                stats['covered_by_owned_snapshot']+=1
        for key,lo,hi,write in uses[i]:
            if write:
                touched.write(key,lo,hi,i)
                if i in frozen:
                    full.write(key,lo,hi,i)
    for role,keys in imports.items():
        counts[role]['distinct_import_ranges']=len(keys)
    leases=[]
    totals=Counter()
    for ident,(key,history) in enumerate(sorted(rows.items()),1):
        for lo,hi,first,final in spans.intervals(history):
            totals[key[0]]+=1
            totals['pending_at_cut']+=final>done
            if final>max(done,after):
                totals['pending_after']+=1
            else:
                leases.append((ident,lo,hi,first,final))
    if manifest is not None:
        manifest.extend(records.values())
    return dict(intervals=epoch,selected=Counter(roles.values()),reads=dict(counts),
                identity=aliases,leases=totals,completed_in_trace=done,
                completed_after=after,last_add=last,admitted=len(leases)),leases


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('folder',type=Path)
    parser.add_argument('--leases',type=Path)
    parser.add_argument('--manifest',type=Path)
    parser.add_argument('--pin-start',action='store_true',
                        help='retain anonymous startup ranges to trace end, report separately')
    args=parser.parse_args()
    raw,maps=load(args.folder)
    before,after=(report(args.folder,key) for key in ('before','after'))
    if after and (before['mode']!=after['mode'] or before['completed']>after['completed']):
        raise ValueError('changed mode or completion domain')
    entries=[]
    result,leases=inventory(raw,maps,after.get('completed',0),entries,pin_start=args.pin_start)
    result['immediate_draw_limits']=draw_limits(raw,maps)
    if args.manifest:
        with args.manifest.open('x') as out:
            for entry in entries:
                print(json.dumps(entry),file=out)
    print(json.dumps(result,indent=2))
    if args.leases:
        if (result['leases']['pending_after'] or result['last_add']>result['completed_after']
            or result['identity']['unknown_id']!=result['identity']['retained_at_start']
            or not leases or any(result['identity'][k] for k in ('unknown_handle','unjoined_uses'))):
            raise ValueError('incomplete final use coverage')
        with args.leases.open('x') as out:
            for row in leases:
                print(*row,file=out)


if __name__=='__main__':
    main()
