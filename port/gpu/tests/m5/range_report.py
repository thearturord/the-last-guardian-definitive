# SPDX-License-Identifier: GPL-2.0-or-later
"""Judge range audits and same-library ABBA runs after the standard M5 checks."""
import argparse
import json
from pathlib import Path

import first_batch
import parallel
from seal import require

FIELDS = ('completed','compare_ns','pages','changed','runs','published','eligible',
          'audits','candidate_pages','saved_pages')


def interval(a, b, mode):
    for sample in (a, b):
        require(sample['on'] and sample['mode'] == mode, 'wrong upload mode')
        require(not sample['suffix_misses'], 'unreported write detected')
    r = {k:b[k]-a[k] for k in FIELDS}
    require(min(r.values()) >= 0 and r['completed'], 'empty sample or reset')
    if mode:
        require(r['published'] and r['eligible'] and r['candidate_pages'], 'no producer coverage')
        if mode == 1:
            require(r['audits']==r['eligible'] and not r['saved_pages'], 'incomplete differential')
        else:
            require(r['saved_pages'] and r['saved_pages'] <= r['candidate_pages'], 'no page saving')
    else:
        require(not any(r[k] for k in FIELDS[5:]), 'baseline narrowed a job')
    return r


def audit(p, mode):
    def stats(name):
        return json.loads((p/(name+'.json')).read_text())['stats']['vkb_objects']['changed_pages']
    return interval(stats('before'),stats('after'),mode)


def summarize(launches, mode):
    d = parallel.summary([w for windows in launches for w in windows])
    # PublishObjects is only refreshed every 64 calls. Use one delta per
    # launch, including the small intervals between frame-time windows.
    # Dividing page counters by the frame sample durations would be biased.
    ranges = [interval(rows[0]['pages_before'],rows[-1]['pages_after'],mode)
              for rows in launches]
    counts = {k:sum(r[k] for r in ranges) for k in FIELDS}
    return dict(**d, **counts,
                ms_per_job=counts['compare_ns']/1e6/counts['completed'],
                pages_per_job=counts['pages']/counts['completed'],
                source_MiB_per_job=counts['pages']/256/counts['completed'])


def report(paths):
    import throughput_report  # imports M4 under its own test path
    require(len(paths)==4 and len({p.resolve() for p in paths})==4, 'need four distinct ABBA runs')
    require(len({(p/'lib.sha256').read_text().split()[0] for p in paths})==1, 'mixed binaries')
    runs=[]
    for p,mode in zip(paths,(0,2,2,0)):
        require(throughput_report.report(p)['arm']=='b','other trial active')
        windows,_=first_batch.read(p,0,False)
        require(len(windows)==3,'need three complete windows')
        runs.append(windows)
    return dict(names=[p.name for p in paths],
                runs=[summarize([w],m) for w,m in zip(runs,(0,2,2,0))],
                baseline=summarize([runs[0],runs[3]],0),
                trial=summarize(runs[1:3],2))


if __name__ == '__main__':
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--audit',type=int,choices=(1,2))
    parser.add_argument('paths',nargs='+',type=Path)
    args=parser.parse_args()
    if args.audit:
        require(len(args.paths)==1,'one audit at a time')
        print(json.dumps(audit(args.paths[0],args.audit),indent=2))
    else:
        print(json.dumps(report(args.paths),indent=2))
