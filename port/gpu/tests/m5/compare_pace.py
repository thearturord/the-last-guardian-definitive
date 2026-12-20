# SPDX-License-Identifier: GPL-2.0-or-later
"""Aggregate four qualified ABBA launches by observed frame interval."""
import argparse
import json
from pathlib import Path
import statistics
import judge


def stats(rows):
    ms = sorted(t for row in rows for t in row['ms'])
    return dict(frames=len(ms), fps=1000 / statistics.mean(ms),
                median_ms=statistics.median(ms), p95_ms=ms[int(.95 * len(ms))],
                p99_ms=ms[int(.99 * len(ms))],
                clock_mhz=statistics.mean(w['clock'] for w in rows))


def transfers(folders):
    if len(set(p.resolve() for p in folders))!=4:
        raise ValueError('reused runs')
    builds=set()
    runs=[]
    for path,mode in zip(folders,(0,2,2,0)):
        judge.report(path,'native')
        builds.add((path/'lib.sha256').read_text().split()[0])
        data=json.loads((path/'pace.json').read_text())
        rows=data['windows']
        if (len(rows)!=3 or any(data[phase]['transfer']['mode']!=mode for phase in ('before','after')) or
            any(len(r['ms'])!=r['count'] or r['count']<30 or min(r['ms'])<=0 or max(r['ms'])>=2000
                or not 0<=r['gpu_busy']<=100 or r['cpu_ms']<=0
                or r['transfers']['refused'] or r['transfers']['sent']!=r['transfers']['ready']
                or bool(r['transfers']['sent'])!=bool(mode) for r in rows)):
            raise ValueError(f'{path} incomplete or wrong arm')
        runs.append(rows)
    if len(builds)!=1:
        raise ValueError('mixed builds')
    def aggregate(rows):
        out=stats(rows)
        for k in ('cpu_ms','other_cpu_ms','gfx_ms','gpu_busy'):
            if all(r[k] is not None for r in rows):
                out[k]=sum(r[k]*r['count'] for r in rows)/out['frames']
        out['sent']=sum(r['transfers']['sent'] for r in rows)
        # Device-wide sampled activity includes unrelated desktop clients.
        out['sampled_gpu_idle_pct']=100-out['gpu_busy']
        return out
    results=[aggregate(x) for x in runs]
    return dict(build=builds.pop(),runs=results,baseline=aggregate(runs[0]+runs[3]),
                packets=aggregate(runs[1]+runs[2]),
                paired_delta_fps=[results[b]['fps']-results[a]['fps'] for a,b in [(0,1),(3,2)]])


def compare(folders):
    if len(set(p.resolve() for p in folders)) != 4:
        raise ValueError('require four distinct launch directories')
    builds = set()
    runs = []
    for path, mode in zip(folders, ('legacy', 'native', 'native', 'legacy')):
        judge.report(path, mode)
        builds.add((path/'lib.sha256').read_text().split()[0])
        rows = json.loads((path/'pace.json').read_text())['windows']
        if len(rows) != 3 or any(w['count'] != len(w['ms']) or w['count'] < 30 or
                                not all(0 < t < 2000 for t in w['ms']) for w in rows):
            raise ValueError(f'{path} incomplete or invalid windows')
        runs.append(rows)
    if len(builds) != 1:
        raise ValueError('mixed builds')
    results = [stats(rows) for rows in runs]
    return dict(build=builds.pop(), runs=results, legacy=stats(runs[0]+runs[3]),
                native=stats(runs[1]+runs[2]),
                paired_delta_fps=[results[b]['fps']-results[a]['fps'] for a,b in [(0,1),(3,2)]])


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--transfers',action='store_true')
    parser.add_argument('folders', nargs=4, type=Path)
    args=parser.parse_args()
    print(json.dumps((transfers if args.transfers else compare)(args.folders), indent=2))
