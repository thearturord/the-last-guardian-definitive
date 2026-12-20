# SPDX-License-Identifier: GPL-2.0-or-later
"""How far back does an independent native draw have to go?

Rebuild the declared producer slice before looking at grants or timestamps.
Stop at a flip boundary. An uncovered read there needs an explicit external
input contract (including previous-frame history). Count even declared writes
optimistically as complete. A positive deficit therefore rules out release
from those declarations alone. A zero deficit does NOT prove readiness.
"""
import argparse
from collections import Counter, defaultdict
from pathlib import Path
import json

import boundaries as bb
import imports
import receipts
import release_audit as r
import versions as v


def groups(source, epochs, *, preserve=False):
    at = None
    parents, missing = {}, {}
    for job in source.order:
        if job in parents or job not in epochs:
            raise ValueError('missing or duplicate producer identity')
        now = epochs[job]
        if at is None or now != at:
            if at is not None and now < at:
                raise ValueError('flip order reversed')
            state = v.Frontier()
            at = now
        parents[job] = set()
        missing[job] = Counter()
        if job in source.unknown:
            missing[job]['undeclared'] += 1
            continue
        uses = source.uses[job]
        if not uses:
            raise ValueError('empty declaration')
        for key, lo, hi, write in uses:
            # Some shaders only write part of a range (instance counts
            # in particular). Also report the conservative write order.
            if not write or preserve:
                prev, absent = state.prior(key, lo, hi)
                parents[job].update(prev)
                if absent and not write:
                    missing[job][key[0]] += 1
        for key, lo, hi, write in uses:
            if write:
                state.write(key, lo, hi, job)
    for job, tag in source.draws.items():
        seen = set()
        pending = list(parents[job])
        while pending:
            pred = pending.pop()
            if pred not in seen:
                seen.add(pred)
                pending.extend(parents[pred])
        # Do not let the direct imports of the draw itself dominate the
        # report. Determine whether the dispatches are closed independently.
        upstream = seen - source.uploads - source.draws.keys()
        roots = {i:missing[i] for i in upstream if missing[i]}
        yield job, tag, upstream, roots, missing[job]


def footprint(source,epochs,producers,*,only_uploads):
    """Count distinct byte ranges, not per-reader declared sizes.

    At each flip every prior byte becomes external history. With only_uploads
    a declared shader write gets no initialization credit. Treat images and
    device-only buffers as diagnostic handle identities, never proven storage.
    """
    epochs_seen=defaultdict(lambda:defaultdict(list))
    epoch=None
    for job in source.order:
        if epochs[job]!=epoch:
            epoch=epochs[job]
            state=v.Frontier()
        if job in source.unknown:
            # Unknown work must never make this model more permissive.
            state=v.Frontier()
            continue
        if job in producers:
            by_key=epochs_seen[epoch]
            for key,lo,hi,write in source.uses[job]:
                if write:
                    continue
                start=lo
                for a,b,_ in sorted(state.by_key.get(key,())):
                    if b<=start: continue
                    if a>=hi: break
                    if start<a: by_key[key].append((start,a))
                    start=max(start,b)
                if start<hi: by_key[key].append((start,hi))
        if not only_uploads or job in source.uploads:
            for key,lo,hi,write in source.uses[job]:
                if write:
                    state.write(key,lo,hi,job)
    stats=[]
    for by_key in epochs_seen.values():
        sizes=Counter()
        for (kind,_),ranges in by_key.items():
            sizes[kind+'_keys']+=1
            if kind=='image': continue
            end=-1
            for lo,hi in sorted(ranges):
                if lo>end:sizes[kind+'_ranges']+=1
                if hi==v.ALL:
                    sizes[kind+'_open_ended']=1
                elif hi>end:
                    sizes[kind+'_bytes']+=hi-max(lo,end)
                end=max(hi,end)
        stats.append(sizes)
    return {k:[min(c[k] for c in stats),max(c[k] for c in stats)]
            for k in sorted({k for c in stats for k in c})}


def audit(raw, maps, *, preserve=False):
    # The input projection contains no release, queue-cut or oracle data.
    epoch = 0
    epochs = {}
    for _, _, _, _, i, k, _, _ in r.EVENT.iter_unpack(raw):
        if k == r.FLIP:
            epoch += 1
        if i and k in (r.HOLD, bb.FROZEN):
            epochs.setdefault(i, epoch)
    source = v.early(v.prediction_events(raw,True), maps, logical_queues=True, uploads=True)
    predicted = list(groups(source, epochs, preserve=preserve))
    # Now score the projection. Earlier writer jobs that were already granted
    # are not the reason why this particular admission must remain held.
    holds, grants, admits, actual, programs = {}, {}, {}, {}, defaultdict(set)
    cuts = {}
    for step, (_, a, b, c, i, k, _, _) in enumerate(r.EVENT.iter_unpack(raw)):
        if not i:
            continue
        if k == r.HOLD:
            holds[i] = step
        elif k == receipts.GRANT:
            grants[i] = step
            cuts[i] = (a,b)
        elif k == receipts.ADMITTED:
            admits[i] = a
        elif k == r.NATIVE:
            actual[i] = a
        elif k == v.CHECKED and not (a >> 25 & 1):
            programs[i].add(c)
    counts, root_jobs, producers = Counter(), set(), set()
    signatures = Counter()
    witnesses = Counter()
    for i, tag, upstream, roots, direct in predicted:
        if i not in actual:
            continue
        if tag != actual[i] or i not in admits or i in grants:
            raise ValueError('missing independent admission')
        counts['camera' if tag == 2 else 'spot'] += 1
        counts['draws_with_imports'] += bool(direct)
        counts['draws_with_producer_imports'] += bool(roots)
        counts['dispatch_edges_including_transitive'] += len(upstream)
        pending = {j for j in roots if j in grants and holds[j] < holds[i] < grants[j]}
        root_jobs.update(pending)
        producers.update(upstream)
        if admits[i] not in cuts or any(j not in cuts for j in pending):
            raise ValueError('missing producer receipt')
        signatures[(tag,len(pending),len(upstream),len({cuts[j] for j in pending}))] += 1
        counts['same_publication_for_pending_imports'] += bool(pending and all(
            cuts[j] == cuts[admits[i]] for j in pending))
        if len(programs[admits[i]]) != 1:
            raise ValueError('unidentified anchor')
        witnesses[f'{next(iter(programs[admits[i]])):08x}'] += 1
        counts['draws_waiting_on_importing_dispatch'] += bool(pending)
        counts['anchor_with_uncovered_read'] += admits[i] in pending
        counts['anchor_outside_slice'] += admits[i] not in upstream
    if len(actual) != counts['camera']+counts['spot'] or counts['camera'] < 40 or counts['spot'] != 2*counts['camera']:
        raise ValueError('incomplete sample')
    shaders, rest = Counter(), Counter()
    for job in producers - root_jobs:
        if len(programs[job]) != 1:
            raise ValueError('unidentified intermediate')
        rest[f'{next(iter(programs[job])):08x}'] += 1
    for job in root_jobs:
        if len(programs[job]) != 1:
            raise ValueError('unidentified producer')
        shaders[f'{next(iter(programs[job])):08x}'] += 1
    histogram = Counter(epochs[j] for j in root_jobs)
    return dict(counts=counts, dispatches=len(producers), waiting_producers=len(root_jobs),
                per_flip=Counter(histogram.values()), programs=shaders, intermediate=rest, anchor=witnesses,
                signatures=[dict(tag=t,pending=p,total=n,publications=g,draws=count)
                            for (t,p,n,g),count in sorted(signatures.items())],
                credit_declared_writes=footprint(source,epochs,producers,only_uploads=False),
                credit_only_frozen=footprint(source,epochs,producers,only_uploads=True),
                preserve_writer_order=preserve, scope='prepared reads since flip, no release authorization')


if __name__ == '__main__':
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('folder',type=Path)
    p.add_argument('--preserve', action='store_true', help='include overlapping previous writes')
    args=p.parse_args()
    print(json.dumps(audit(*imports.load(args.folder),preserve=args.preserve), indent=2))
