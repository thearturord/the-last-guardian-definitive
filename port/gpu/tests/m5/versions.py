# SPDX-License-Identifier: GPL-2.0-or-later
"""M5 early producer audit. Replay the graphics Hold stream without grants.
Compare with a second implementation using recording and Add order. The
frontier only names last *declared* writers. Keep previous versions for
partial writes. No permission to release, initialize or recycle storage.
"""
import argparse
from collections import Counter, defaultdict
from dataclasses import dataclass, field
import json
from pathlib import Path

import boundaries as bb
import release_audit as r
from receipts import GRANT, ADMITTED
from spans import ALL

CHECKED, PREPARED_USE, PREPARED = 25, 40, 41
DISPATCH, UPLOAD = 1, 10


def decode(h, b, e, maps):
    if not h:
        raise ValueError('null binding')
    write = b >> 63
    if b >> 62 & 1:
        return ('image', h), 0, 1, write
    key = ('buffer', h)
    lo, hi = b & ((1 << 62)-1), ALL if e == ALL else e & ((1 << 63)-1)
    if h in maps:
        mem, base, size = maps[h]
        if not mem or lo >= size:
            raise ValueError('invalid mapped range')
        lo, hi = base + lo, base + min(size, hi)
        key = ('mapped', mem)
    if lo >= hi:
        raise ValueError('empty binding')
    return key, lo, hi, write


@dataclass
class Source:
    order: list = field(default_factory=list)
    uses: dict = field(default_factory=lambda: defaultdict(set))
    draws: dict = field(default_factory=dict)
    unknown: set = field(default_factory=set)
    uploads: set = field(default_factory=set)


def prediction_events(raw,contracts):
    rows=r.EVENT.iter_unpack(raw)
    if contracts:
        return bb.prepared(rows)
    return (v for v in rows if v[5] in (r.ENQ,r.HOLD,PREPARED_USE,PREPARED))


def early(events, maps, *, logical_queues=False, uploads=False):
    """Only receives creation, prepared bindings and logical Hold order."""
    out = Source()
    enq, counts, declared, held = {}, Counter(), {}, set()
    for _, a, b, c, i, k, _, _ in events:
        if not i:
            continue
        if k == r.ENQ:
            if i in enq:
                raise ValueError('duplicate job')
            enq[i] = a
        elif k == bb.FROZEN and uploads:
            if i in out.uploads or i in held or i not in enq:
                raise ValueError('duplicate or late upload')
            out.uploads.add(i)
            out.uses[i].add(decode(a,1<<63,b,maps))
            out.order.append(i)
        elif k == PREPARED_USE:
            if i in held or i in declared:
                raise ValueError('late binding')
            counts[i] += 1
            out.uses[i].add(decode(a,b,c,maps))
        elif k == PREPARED:
            if i in held or i in declared or b != counts[i] or a not in (0,1,2):
                raise ValueError('late or damaged declaration')
            declared[i] = (a, c == 1)
        elif k == r.HOLD and i in enq:
            if i in held:
                raise ValueError('duplicate hold')
            held.add(i)
            if enq[i] >> 16 & 255 or (enq[i] >> 8 & 255) > (64 if logical_queues else 0):
                continue
            tag, known = declared.get(i, (0, False))
            if tag:
                out.draws[i] = tag
            elif (enq[i] & 255) != DISPATCH:
                continue
            if not known or not counts[i]:
                out.unknown.add(i)
                out.uses.pop(i, None)
            out.order.append(i)
    return out


class Frontier:
    """Disjoint byte spans of the most recent declared write in stream order."""
    def __init__(self):
        self.by_key = defaultdict(list)

    def prior(self, key, lo, hi):
        missing = hi-lo
        writers = set()
        for start, end, job in self.by_key.get(key, ()):
            if start < hi and lo < end:
                missing -= min(hi,end) - max(lo,start)
                writers.add(job)
        return writers, missing

    def write(self, key, lo, hi, job):
        spans = []
        for start,end,prev in self.by_key[key]:
            if end <= lo or start >= hi:
                spans.append((start,end,prev))
            else:
                if start < lo:
                    spans.append((start,lo,prev))
                if end > hi:
                    spans.append((hi,end,prev))
        spans.append((lo,hi,job))
        self.by_key[key] = spans


def predict(source):
    # Ordered writes also depend on earlier writes (e.g. pose and normalize).
    # Process all reads before changing the version for this job.
    state = Frontier()
    deps, roots = {}, defaultdict(Counter)
    for job in source.order:
        deps[job] = set()
        uses = source.uses.get(job, ())
        for key, lo, hi, write in uses:
            if job in source.draws and (write or key[0]=='image'):
                continue
            prior, missing = state.prior(key,lo,hi)
            deps[job].update(prior)
            if missing and not write:
                roots[job][key[0]] += 1
        if job not in source.draws:
            for key,lo,hi,write in uses:
                if write:
                    state.write(key,lo,hi,job)
    return deps, roots


def observe(events, maps, contracts=False):
    out = Source()
    programs = defaultdict(set)
    work, added, grants, times = {}, {}, {}, {}
    held = set()
    for n, (_,a,b,c,i,k,_,_) in enumerate(events):
        if not i:
            continue
        if k==r.ENQ:
            work[i] = a
        elif k==r.HOLD:
            held.add(i)
        elif k==r.ADD:
            if i in added:
                raise ValueError('duplicate submission')
            added[i] = a
        elif k==r.NATIVE:
            out.draws[i] = a
        elif (k==r.USE or (contracts and k==bb.CHOSEN_USE)) and a:
            out.uses[i].add(decode(a,b,c,maps))
        elif k==CHECKED and not (a >> 25 & 1):
            programs[i].add(c)
        elif k==GRANT:  # Grant, used only in the report
            grants[i] = (n,a,b)
        if k==r.HOLD:
            times[i] = n
    for i in added:
        if i not in held or i not in work or work[i] >> 8 & 0xffff:
            continue
        if work[i] & 255 == DISPATCH or i in out.draws:
            out.order.append(i)
    return out, programs, added, grants, times


def oracle(source):
    # Independent reference: walk earlier writes backwards, subtracting
    # their coverage from each query. Do not rely on the predictor's splits.
    writes = defaultdict(list)
    deps, roots = {}, defaultdict(Counter)
    for i in source.order:
        deps[i] = set()
        uses = source.uses.get(i, ())
        for key,lo,hi,w in uses:
            if i in source.draws and (w or key[0]=='image'):
                continue
            holes = [(lo,hi)]
            for a,b,prev in reversed(writes.get(key, ())):
                if not holes:
                    break
                residual = []
                for x,y in holes:
                    if b <= x or a >= y:
                        residual.append((x,y))
                    else:
                        deps[i].add(prev)
                        if x < a:
                            residual.append((x,a))
                        if b < y:
                            residual.append((b,y))
                holes = residual
            if holes and not w:
                roots[i][key[0]] += 1
        if i not in source.draws:
            for key,lo,hi,w in uses:
                if w:
                    writes[key].append((lo,hi,i))
    return deps, roots


def all_writers(source, values):
    """Cross-check with *all* observed buffer writers, including uploads
    and dispatches of the other logical queues. This is post hoc only.
    Reject a current-frame dependency inference when its author differs.
    """
    state=Frontier()
    deps,imports={},defaultdict(Counter)
    for job in values:
        uses=source.uses.get(job, ())
        if job in source.draws:
            deps[job]=set()
            for key,lo,hi,write in uses:
                if write or key[0]=='image':
                    continue
                prev,missing=state.prior(key,lo,hi)
                deps[job].update(prev)
                if missing:
                    imports[job][key[0]]+=1
        for key,lo,hi,write in uses:
            if write and key[0]!='image':
                state.write(key,lo,hi,job)
    return deps,imports


def extended_audit(raw, maps, observed, whole, values, positions, name, contracts):
    """Diagnostic only. Predict from all logical dispatch queues, then
    classify gaps in the observed stream. RecEnd can never prove a GPU
    write completed or that its source remained immutable.
    """
    prepared=early(prediction_events(raw,contracts),maps,logical_queues=True,uploads=contracts)
    predicted,_=predict(prepared)
    # Only now read observed job kinds and upload timing.
    kinds,ends={},{}
    for n,(_,a,_,_,i,k,_,_) in enumerate(r.EVENT.iter_unpack(raw)):
        if k==r.ENQ:
            kinds[i]=(a>>8 & 255,a & 255)
        elif k==r.END:
            ends[i]=n
    unknown=Counter(name(i) for i in prepared.unknown if i in values)
    stats,others=Counter(),Counter()
    uploads,late=defaultdict(set),defaultdict(list)
    for i,parents in whole.items():
        seen=predicted.get(i,set())
        if (i not in predicted or i in prepared.unknown or
                prepared.uses.get(i)!=observed.uses.get(i)):
            stats['unverified_draws']+=1
        stats['extra_pairs']+=len(seen-parents)
        for j in parents:
            queue,work=kinds.get(j,(-1,-1))
            if work==DISPATCH:
                if j not in seen:
                    stats['missed_dispatch_pairs']+=1
                    continue
                stats['matched_dispatch_pairs']+=1
                if prepared.uses.get(j)!=observed.uses.get(j):
                    stats['changed_producer_pairs']+=1
                if queue:
                    others[name(j)]+=1
            elif (queue,work)==(255,UPLOAD):
                if contracts:
                    stats['matched_snapshot_pairs' if j in seen else 'missed_upload_pairs']+=1
                sizes=tuple(sorted(hi-lo for k,lo,hi,w in observed.uses[j]
                                   if w and k[0]!='image'))
                uploads[str(sizes)].add(j)
                if j not in ends or i not in positions:
                    stats['upload_unknown']+=1
                elif ends[j]<positions[i]:
                    stats['upload_recorded_before_hold']+=1
                else:
                    stats['upload_recorded_after_hold']+=1
                    late[j].append(i)
            else:
                stats['unclassified_pairs']+=1
    return prepared,dict(observed_pairs=stats,other_dispatches=others,opaque=unknown,
                upload_jobs_by_write_sizes={k:len(v) for k,v in uploads.items()},
                late_upload_consumers=dict(late))


def summarize(raw, maps, reference_only=False, contracts=False, reference=None):
    # A physical queue split would require timeline edges between the queues.
    if any(v[5]==r.ROUTE for v in r.EVENT.iter_unpack(raw)):
        raise ValueError('side lane not modeled')
    if not reference_only:
        prepared=early(prediction_events(raw,contracts),maps)
        expected, pending = predict(prepared)
    observed, programs, values, grants, positions = observe(r.EVENT.iter_unpack(raw), maps, contracts)
    actual, external = oracle(observed)
    consumers={}
    for _,a,b,c,i,k,_,_ in r.EVENT.iter_unpack(raw):
        if k==ADMITTED and i in observed.draws:
            if i in consumers or i in grants or a not in actual[i] or observed.draws[i]!=b:
                raise ValueError('invalid native predecessor or duplicate authority')
            if a not in grants or grants[a][0]<=positions[i]:
                raise ValueError('predecessor outside publication')
            key=decode(c,0,1,maps)[0]
            if not any(w and z==key and not rw and rk==z and x<hi and y>lo
                       for z,x,y,w in observed.uses[a] for rk,lo,hi,rw in observed.uses[i]):
                raise ValueError('unrelated anchor')
            consumers[i]=a
    whole, unresolved = all_writers(observed, values)
    errors, metrics = Counter(), Counter()
    groups, writers, follows = defaultdict(Counter), defaultdict(Counter), Counter()
    cases, failures = [], []

    def fail(i, reason):
        errors[reason] += 1
        if len(failures)<12:
            failures.append([i,reason])

    def name(i):
        hashes=programs.get(i,())
        return f'{next(iter(hashes)):08x}' if len(hashes)==1 else 'unknown'

    if not observed.draws or not observed.order:
        raise ValueError('no native draws with recorded dependencies')
    if not reference_only:
        if {i:t for i,t in prepared.draws.items() if i in values}!=observed.draws:
            fail(0,'wrong_tags')
        # Exclude only the tail still held when the dump ends.
        count=len(observed.order)
        if prepared.order[:count]!=observed.order:
            fail(0,'graphics_order')
        tail=prepared.order[count:]
        if any(i in values for i in tail):
            fail(0,'submitted_tail')
        metrics['pending_tail']=len(tail)
        metrics['pending_draws']=sum(i in prepared.draws for i in tail)
        metrics['unavailable_declarations']=len(prepared.unknown.intersection(observed.order))
    if set(observed.draws)-actual.keys():
        fail(0,'incomplete_native')
    for i in observed.order:
        if not reference_only:
            if i in prepared.unknown:
                fail(i,'unknown_declaration')
            if prepared.uses.get(i,set())!=observed.uses.get(i,set()):
                fail(i,'changed_binding')
            if actual[i]!=expected.get(i):
                fail(i,'wrong_predecessors')
            if external[i]!=pending[i]:
                fail(i,'wrong_imports')
        if i not in observed.draws:
            metrics['dispatches']+=1
            if not observed.uses.get(i):
                fail(i,'missing_uses')
            continue
        tag=observed.draws[i]
        group=groups[tag]
        group['draws']+=1
        parents=actual[i]
        if not parents:
            fail(i,'no_writers')
        group['direct']+=len(parents)
        group['other_writers']+=len(whole[i]-parents)
        group['replaced_parents']+=len(parents-whole[i])
        group['unresolved_after_all_writers']+=sum(unresolved[i].values())
        group['draws_with_other_writer']+=bool(whole[i]-parents)
        group['mapped_without_writer']+=unresolved[i]['mapped']
        if whole[i]!=parents:
            metrics['whole_stream_differs']+=1
        group['external_buffers']+=external[i]['buffer']+external[i]['mapped']
        if external[i]:
            group['draws_with_imports']+=1
        else:
            group['draws_without_unresolved_read_ranges']+=1
        row=[]
        for j in sorted(parents):
            if j not in grants or consumers.get(i,i) not in grants:
                fail(i,'no_grant')
                continue
            if name(j)=='unknown':
                fail(i,'unknown_program')
            writers[tag][name(j)]+=1
            group['pending_at_hold']+=grants[j][0]>positions[i]
            if i in consumers:
                group['same_parent_publication']+=grants[j][1:]==grants[consumers[i]][1:]
            else:
                group['same_grant']+=grants[j][1:]==grants[i][1:]
            group['same_timeline']+=values[j]==values[i]
            group['earlier_timeline']+=values[j]<values[i]
            if values[j]>values[i]:
                fail(i,'future_value')
            row.append([j,name(j),values[j]])
        cases.append(dict(job=i,tag=tag,value=values[i],writers=row,other_writers=sorted(whole[i]-parents),
                          unresolved=dict(unresolved[i])))
        # One more hop to expose prior pose and count versions. Count a
        # shared producer per draw, not as a distinct GPU dispatch.
        for j in parents:
            for prev in actual[j]:
                follows[name(prev)+' -> '+name(j)]+=1
    extended=boundary=None
    if not reference_only:
        projected,extended=extended_audit(raw,maps,observed,whole,values,positions,name,contracts)
        if contracts:
            boundary=bb.verify(raw,maps,observed,programs,values,positions,projected,whole,decode,reference)
            errors.update(boundary['errors'])
            if boundary['paths'].get('fallback') or boundary['paths'].get('comparison'):
                fail(0,'non_native_branch')
            if extended['opaque']:
                fail(0,'opaque_programs')
            for key in ('extra_pairs','missed_dispatch_pairs','changed_producer_pairs',
                        'missed_upload_pairs','unclassified_pairs','unverified_draws'):
                if extended['observed_pairs'][key]:
                    fail(0,key)
    return dict(reference_only=reference_only,metrics=metrics,groups=dict(groups),
                logical_queues=extended,boundaries=boundary,
                programs=dict(writers),previous=follows,errors=errors,examples=failures), cases


def merged(ranges):
    result=[]
    for key,lo,hi in sorted(ranges):
        if result and result[-1][0]==key and result[-1][2]>=lo:
            result[-1]=(key,result[-1][1],max(result[-1][2],hi))
        else:
            result.append((key,lo,hi))
    return result


def slices(source):
    # A camera draw bounds a sample, without using the game's submit
    # points. Carry prior history as imports. Retain every overlapping
    # write, even if a later job names the same range.
    writes=defaultdict(list)
    for i in source.order:
        if i in source.unknown:
            raise ValueError('unknown early inputs')
        if i not in source.draws:
            writes[i]=[(k,l,h) for k,l,h,w in source.uses[i] if w and k[0]!='image']
            continue
        reads=defaultdict(list)
        for k,l,h,w in source.uses[i]:
            if not w and k[0]!='image':
                reads[k].append((l,h))
        rows=[]
        for j,ranges in writes.items():
            overlap=merged((k,max(l,a),min(h,b)) for k,l,h in ranges
                           for a,b in reads.get(k,()) if a<h and l<b)
            if overlap:
                rows.append((j,overlap))
        rows.append((i,merged((k,l,h) for k,spans in reads.items() for l,h in spans)))
        yield source.draws[i],rows
        if source.draws[i]==2:
            writes.clear()


def export(raw,maps,path,contracts=False):
    prepared=early(prediction_events(raw,contracts),maps,logical_queues=contracts,uploads=contracts)
    # No retrospective selection. Even a draw pending at the end of
    # the trace is included if it reached Hold.
    plans=list(slices(prepared))
    with path.open('w') as stream:
        print(len(plans),file=stream)
        for tag,rows in plans:
            print(tag,len(rows),file=stream)
            keys={}
            for job,uses in rows:
                if job>=1<<31:
                    raise ValueError('job id cannot encode transfer')
                print(job | ((job in prepared.uploads)<<31),len(uses),file=stream)
                for k,lo,hi in uses:
                    print(keys.setdefault(k,len(keys)+1),lo,hi,file=stream)


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('capture',type=Path)
    parser.add_argument('folder',type=Path)
    parser.add_argument('--reference-only',action='store_true',
                        help='describe older captures without early declarations, never certify them')
    parser.add_argument('--jobs',type=Path,help='write trace-local producer/consumer IDs and timeline values')
    parser.add_argument('--plans',type=Path,help='write early buffer slices for routes.cpp')
    parser.add_argument('--boundaries',action='store_true',
                        help='require all logical dispatch queues, composite decisions and shared CPU uploads')
    parser.add_argument('--datasets',type=Path,help='root containing light11 and m4ref1')
    args=parser.parse_args()
    if args.boundaries and args.reference_only:
        parser.error('boundary checks require early observations')
    def mappings(name):
        return {k:(m,o,n) for k,m,o,n in json.loads((args.folder/name).read_text())}
    maps=mappings('buffers-before.json')
    if maps!=mappings('windows.json'):
        raise ValueError('changed memory windows')
    meta=json.loads((args.folder/'capture.json').read_text())
    raw=args.capture.read_bytes()
    if (args.capture.name!=Path(meta['dump']['written']).name or meta['dump']['dropped']
            or meta['status']['dropped'] or meta['status']['frames_left']
            or len(raw)!=meta['dump']['events']*r.EVENT.size):
        raise ValueError('wrong or incomplete capture')
    refs=None
    if args.boundaries:
        refs=bb.recipes(args.datasets or args.folder.resolve().parents[1]/'scene-replay')
    summary,cases=summarize(raw,maps,args.reference_only,args.boundaries,refs)
    if args.jobs:
        args.jobs.write_text(json.dumps(cases)+'\n')
    print(json.dumps(summary,indent=2))
    if args.plans:
        if args.reference_only or summary['errors']:
            raise ValueError('cannot export an unverified prediction')
        export(raw,maps,args.plans,args.boundaries)
    return int(bool(summary['errors']))


if __name__=='__main__':
    raise SystemExit(main())
