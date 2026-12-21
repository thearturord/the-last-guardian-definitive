# SPDX-License-Identifier: GPL-2.0-or-later
"""Measure serialized scene waits on the worker, using CoordTrace Task and CPU timeline."""
import argparse
import json
from pathlib import Path
from statistics import mean
import struct
import first_batch
from frame_gaps import timeline, require, kernel, overlap


def scene(job,tasks,cpu,requests):
    l,r,tid = job
    # native_scene_draw.cpp settles the two light indices in ascending
    # order then geometry. Worker plan durations overlap, never add those.
    local = sorted((t,d,i,h) for t,d,i,h in tasks if l<=t<=r and i in (1,2,3,13,14))
    require([i for t,d,i,h in local]==[13,2,1,2,1,3,3,14] and
            len({h for t,d,i,h in local})==1,'unconfirmed scene order')
    start = l
    for t,d,i,h in local:
        require(d>=0 and t-d>=start-.005,'overlapping scene meters')
        start = t
    settle = local[-3:]
    joined = sum(d for t,d,i,h in settle)
    run = overlap(l,r,cpu[tid])
    on = sum(overlap(t-d,t,cpu[tid]) for t,d,i,h in settle)
    shadow_wait = sum(overlap(t-d,t,requests) for t,d,i,h in settle[:2])
    return dict(scene=r-l,running=run,renderer_waiting=overlap(l,r,requests),
                while_shadow=shadow_wait,while_geometry=overlap(settle[-1][0]-settle[-1][1],settle[-1][0],requests),
                light0=settle[0][1],light1=settle[1][1],
                geometry=settle[2][1],settle=joined,settle_off_cpu=joined-on,
                elsewhere_off_cpu=r-l-run-joined+on)


def analyze(folder,profile,scheduler):
    first_batch.read(folder,0,True)
    capture = json.loads((folder/'gap.json').read_text())
    detail = json.loads((folder/'detail.json').read_text())
    log = profile/'log'
    path = log/('timeline_'+folder.name+'.bin')
    require(json.loads(path.with_suffix('.json').read_text())['lost_events']==0,'lost timeline')
    _,_,events = timeline(path)
    blob = (log/'frame_jobs.bin').read_bytes()
    require(detail['run']==folder.name and detail['jobs']['dropped']==0 and
            len(blob)==40*detail['jobs']['events'] and capture['rc']==0,'bad capture')
    tasks = [(t/1e6,d/1e6,i,h) for t,d,b,c,i,k,h,_ in struct.iter_unpack('<4QIBBH',blob) if k==23]
    _,clock,cpu = kernel(scheduler,capture)
    render, = set(events['render'])
    requests = sorted((l,r) for l,r,k in events['wait',render] if k=='0x800c546e9')
    require(requests,'no renderer scene requests')
    rows = []
    for job in events['workers']:
        l,r,tid,label = job
        if not label.endswith(' Task:SceneDraw') or not (tasks[0][0]<l<r<tasks[-1][0]):
            continue
        if cpu[tid] and cpu[tid][0][0]<=l and cpu[tid][-1][1]>=r:
            rows.append(scene((l,r,tid),tasks,cpu,requests))
    require(len(rows)>=20,'too few interior scenes')
    return dict(name=folder.name,clock=clock,scenes=len(rows),
                mean_ms={k:mean(r[k] for r in rows) for k in rows[0]})


if __name__=='__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    for key in ('folder','profile','scheduler'):
        parser.add_argument(key,type=Path)
    print(json.dumps(analyze(**vars(parser.parse_args())),indent=2))
