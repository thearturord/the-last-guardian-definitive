# SPDX-License-Identifier: GPL-2.0-or-later
"""Supplement seal.py with the worker overlap and input availability of the head."""
import argparse
from collections import Counter, defaultdict
import json
from pathlib import Path
import release_audit as r
import receipts as s
import seal
import statistics
import versions


def classify(source,jobs):
    """Diagnose whether the prefix is self-contained, not whether it can run.
    Even giving prior declared writes full credit, external reads need a
    separate readiness and lifetime contract. Do not grant early execution.
    """
    prior=versions.Frontier()
    counts=Counter()
    for i in jobs:
        uses=source.uses.get(i)
        if i in source.unknown or not uses:
            counts['unclassified']+=1
            continue
        external=internal=False
        for key,lo,hi,write in uses:
            if not write:
                writers,missing=prior.prior(key,lo,hi)
                internal |= bool(writers)
                external |= bool(missing)
        for key,lo,hi,write in uses:
            if write:
                prior.write(key,lo,hi,i)
        counts['reads_prior_prefix_write']+=internal
        counts['reads_outside_prefix']+=external
    counts['frames_with_imports']+=bool(counts['reads_outside_prefix'])
    return counts


def analyze(events,source=None):
    jobs=defaultdict(list)
    assigned={}
    begins={}
    ends={}
    submitted={}
    gpu={}
    holds={}
    prepared=set()
    verdicts={}
    current=None
    for t,a,b,c,i,k,h,_ in events:
        if k==s.VERDICT and b==0:
            current=a
            verdicts[a]=t
        elif k==s.CLOSED:
            current=None
        elif k==r.RELEASE and current and i:
            assigned[i]=current
        elif k==r.ADD and i in assigned:
            jobs[assigned[i]].append((a,i))
        elif k==r.BEGIN:
            begins[i]=(t,h)
        elif k==r.END:
            ends[i]=t
        elif k==r.SUBMIT:
            submitted[a]=t
        elif k==r.GPU:
            gpu[a]=(b,c)
        elif k==r.HOLD:
            holds[i]=t
        elif k==41 and c:
            prepared.add(i)
    counts=Counter()
    metrics=defaultdict(list)
    for frame,group in sorted(jobs.items())[1:-1]:
        units=defaultdict(list)
        for v,i in group: units[v].append(i)
        values=list(units)
        seal.require(len(values)>=2 and values==sorted(values),'no ordered prefix')
        a,b=values[:2]
        x,y=units[a],units[b]
        seal.require(a in submitted and b in submitted and
                     verdicts[frame]<=submitted[a]<=submitted[b],'submit inversion')
        counts['frames']+=1
        counts['first_jobs']+=len(x)
        if source is not None:
            counts.update(classify(source,x))
        counts['known_bindings_before_recording']+=sum(i in prepared for i in x)
        counts['held_before_approval']+=sum(holds.get(i,verdicts[frame])<verdicts[frame] for i in x)
        if all(i in begins and i in ends for i in x+y):
            left=min(begins[i][0] for i in x)
            right=min(begins[i][0] for i in y)
            stop=max(ends[i] for i in x)
            seal.require(min(left,right)>=verdicts[frame],'unapproved prefix recording')
            counts['paired_recordings']+=1
            counts['distinct_workers']+=begins[x[0]][1]!=begins[y[0]][1]
            counts['second_started_before_first_submit']+=right<submitted[a]
            counts['overlapping_worker_spans']+=right<stop and left<max(ends[i] for i in y)
            metrics['first_job_count'].append(len(x))
            if a in gpu:
                start,finish=gpu[a]
                # Count only actual job scopes, not the enclosing worker span.
                counts['gpu_intervals']+=1
                counts['first_gpu_intersects_second_recording']+=any(
                    begins[i][0]<finish and ends[i]>start for i in y)
        for i in x:
            if i in holds:
                metrics['held_to_decision_ms'].append((verdicts[frame]-holds[i])/1e6)
    seal.require(counts['frames']>=30 and counts['paired_recordings']==counts['frames'],
                 'incomplete recording coverage')
    return dict(counts=counts,median={k:statistics.median(v) for k,v in metrics.items()})


def run(folder,weight,picture):
    base=seal.judge.report(folder,'native',picture=picture)
    def meters(at):
        return json.loads((folder/(at+'.json')).read_text())['stats']['vkb']['compute']['stream']['recorder']['release_at_submit']
    first,last=meters('before'),meters('after')
    delta=seal.counters(first['frame_seal'],last['frame_seal'],'1')
    start,end=first['first_batch'],last['first_batch']
    seal.require(start['weight']==end['weight']==weight and not end['timing'],'wrong arm')
    seal.require(end['cuts']-start['cuts']==delta['sent']>0,'missing prefix')
    raw,maps=seal.imports.load(folder)
    source=versions.early(versions.prediction_events(raw,True),maps,logical_queues=True,uploads=True)
    base['authority']=seal.analyze(r.EVENT.iter_unpack(raw),'1',not picture,35)
    base['prefix']=analyze(r.EVENT.iter_unpack(raw),source)
    return base


if __name__=='__main__':
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('folder',type=Path)
    parser.add_argument('--weight',type=int,required=True)
    parser.add_argument('--picture',action='store_true')
    a=parser.parse_args()
    print(json.dumps(run(a.folder,a.weight,a.picture),indent=2))
