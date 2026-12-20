# SPDX-License-Identifier: GPL-2.0-or-later
"""Read the counter snapshot without using dispatch dimensions as input facts."""
import argparse
import json
from pathlib import Path

BLOCKS = {'54b67dbe': (48,0), 'c47e2cf0': (32,0),
          '13c0900c': (496,0), '3720723f': (496,0), '5d756296': (496,0),
          'e15f3156': (96,2), '9369a7f3': (96,2), 'b664417a': (96,2)}
OFFSET = {'2c06b143':0, 'e9523c39':12, 'f3d1253d':0, 'c7bc26c4':12}

def check(key, row):
    missing = row['missing']
    omitted = row['overflow']
    total = row['total']
    seen = wrong = multi = 0
    for sample, n in row['samples']:
        if len(sample)!=13 or n<=0:
            raise ValueError('bad sample')
        seen += n
        if key in OFFSET:
            ok = sample[4]==OFFSET[key] and sample[:3]==[0,0,0]
        else:
            size, word = BLOCKS[key]
            count = sample[5+word]
            x = (count+63)//64
            ok = (0 < x <= 65535 and sample[:5]==[x,1,1,64,size])
            if ok and x>1:
                multi+=n
        if not ok:
            wrong+=n
    if seen+omitted != total or min(missing,omitted,total)<0:
        raise ValueError('sample total')
    return dict(total=total, checked=seen, wrong=wrong, missing=missing, omitted=omitted, multi=multi)

def verify(stats):
    plan = stats['vkb']['compute']['m4_plan']
    report = {}
    problems = []
    for key in sorted(BLOCKS.keys()|OFFSET.keys()):
        row = check(key,plan['count_sources'][key])
        counters = plan['extra_shapes'][key]
        report[key]=row
        if (row['wrong'] or row['missing'] or row['omitted'] or not row['checked']
                or counters['differ'] or row['total']!=counters['indirect' if key in OFFSET else 'agree']):
            problems.append(key)
    return dict(version=1, sources=report, incomplete=problems,
                unseen_large_batches=[k for k in ('3720723f','5d756296') if not report[k]['multi']])

if __name__=='__main__':
    a=argparse.ArgumentParser(description=__doc__)
    a.add_argument('stats',type=Path)
    report=verify(json.loads(a.parse_args().stats.read_text()))
    print(json.dumps(report,indent=2))
    raise SystemExit(int(bool(report['incomplete'] or report['unseen_large_batches'])))
