# SPDX-License-Identifier: GPL-2.0-or-later
"""Report every paired window, including rejected workload matches."""
import argparse
import json
import statistics
from pathlib import Path
import throughput_report as throughput
from seal import require


def read(folder):
    throughput.report(folder)  # preserves the existing launch and takeover gates
    snap=json.loads((folder/'throughput.json').read_text())
    windows=json.loads((folder/'pace.json').read_text())['windows']
    out=[]
    for i,w in enumerate(windows):
        c=throughput.check(snap[f'start{i}'],snap[f'end{i}'],snap['arm'])
        require(c['taken'] and not c['fallbacks'],'incomplete particles')
        ordered=w.get('ordered_ms')
        if ordered is not None:
            require(sorted(ordered)==w['ms'],'frame sequence disagrees with sorted data')
        jitter=statistics.mean(abs(b-a) for a,b in zip(ordered,ordered[1:])) if ordered else None
        out.append(dict(draws=2*c['draws']/c['taken'], clock=w['clock'],fps=w['fps'],median=w['median'],
                        other=w['other_cpu_ms'],gpu=w['gfx_ms'],cpu=w['cpu_ms'],jitter=jitter))
    return out


def pair(a,b):
    def gap(k):
        return abs(a[k]-b[k])/max(a[k],b[k])
    # Fixed before benchmarking. This does not control every scene variable.
    return dict(a=a,b=b,comparable=gap('draws')<=.05 and gap('clock')<=.05 and
                max(a['other']*a['fps'],b['other']*b['fps'])<=2000 and
                abs(a['other']*a['fps']-b['other']*b['fps'])<=350,draw_gap=gap('draws'),clock_gap=gap('clock'))


if __name__=='__main__':
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('paths',nargs=2,type=Path)
    args=parser.parse_args()
    require(len({(p/'lib.sha256').read_text().split()[0] for p in args.paths})==1,'mixed builds')
    a,b=map(read,args.paths)
    require(len(a)==len(b) and len(a)>0,'incomplete pair')
    print(json.dumps([pair(x,y) for x,y in zip(a,b)],indent=2))
