# SPDX-License-Identifier: GPL-2.0-or-later
"""Untraced, fixed-mode cave windows. Loaded by the workspace run.sh."""
from pathlib import Path
import json
import statistics
import struct
import sys
import time

folder=Path(sys.argv[1]).resolve()
sys.path.insert(0,str(folder.parent))
from common import get, now, passes_window, proof, save_proof, _cave
import native_passes


def meters():
    stats=get('stats')
    stream=stats['vkb']['compute']['stream']['recorder']['release_at_submit']
    return dict(m5=stream['m5'], early=stream['released_early'], display=stats['vkb_objects']['conversion_lifetime'])


def main():
    save_proof()
    if not _cave(46):
        raise SystemExit('cave unavailable')
    first=native_passes.counters(get)
    while now()<50:
        time.sleep(1)
        last=native_passes.counters(get)
        gate=native_passes.verdict(first,last)
        if native_passes.right(gate,'two'):
            proof['gate']=gate
            save_proof()
            break
        first=last
    else:
        raise SystemExit('no two-light gate')
    metrics=next(Path('/sys/class/drm').glob('card*/device/gpu_metrics'))
    before=meters()
    time.sleep(1.0)
    rows=[]
    for n in range(3):
        if now()>52:
            break
        close=passes_window('two')
        a=get('frames?n=1')['now_ms']
        clocks=[]
        for _ in range(20):
            clocks.append(struct.unpack_from('<H',metrics.read_bytes(),64)[0])
            time.sleep(.2)
        b=get('frames?n=1000')
        ms=sorted(d for t,d in b['frames'] if a<t<=b['now_ms'])
        if len(ms)<30 or not all(0<d<2000 for d in ms):
            raise SystemExit('missing frame samples')
        verdict=close(len(ms))
        rows.append(dict(n=n,count=len(ms),ok=verdict['ok'],clock=statistics.mean(clocks),
                         fps=1000/statistics.mean(ms),median=statistics.median(ms),
                         p95=ms[int(.95*len(ms))],p99=ms[int(.99*len(ms))],ms=ms))
    report=dict(before=before,after=meters(),windows=rows)
    (folder/'pace.json').write_text(json.dumps(report))
    if not rows or not all(v['ok'] for v in rows):
        raise SystemExit('incomplete takeover')
    print([(w['count'],round(w['fps'],2)) for w in rows])


if __name__=='__main__':
    main()
