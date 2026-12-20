# SPDX-License-Identifier: GPL-2.0-or-later
"""Compare adjacent facing-only windows. Benchmark mode has no cull stamps.
The pass counters are needed separately because a requested arm can fall back.
"""
import json
from pathlib import Path
import statistics
import sys


def eligible(w):
    a = w['arm']
    c = w['cull']
    return (w['settled'] and w['as_asked'] and a in ('ours', 'game') and w['passes']['ok']
            and all(w['passes'][k]['drew'] == 'native' for k in ('geometry', 'shadow'))
            and len(w['raw_ms']) == w['frames'] > 0 and min(w['raw_ms']) > 0
            and not any(w['cull_gpu'].values()) and not c['fallback']
            and c['recorded' if a == 'ours' else 'off'] > 0
            and not c['off' if a == 'ours' else 'recorded'] and w['clk_mhz'] > 0)


def pairs(windows):
    valid, excluded = [], []
    for i in range(0, len(windows), 2):
        chunk = windows[i:i+2]
        if all(map(eligible, chunk)) and {w['arm'] for w in chunk} == {'ours', 'game'}:
            valid.append({w['arm']:w for w in chunk})
        else:
            excluded.append(i)
    return valid, excluded


def report(rows):
    for arm in ('game', 'ours'):
        ws = [p[arm] for p in rows]
        ms = sorted(t for w in ws for t in w['raw_ms'])
        n = len(ms)
        if not n:
            raise ValueError('no eligible pairs')
        print(arm, 'intervals', n, 'fps %.3f' % (1000*n/sum(ms)),
              'frame ms median/p95/p99 %.3f %.3f %.3f' % (statistics.median(ms), ms[int(.95*n)], ms[int(.99*n)]),
              'cpu ms/update %.2f' % (1000*sum(w['dt']*w['cpu_cores'] for w in ws)/n),
              'graphics pct %.1f' % statistics.mean(w['game_gpu_pct']['gfx'] for w in ws),
              'MHz %.1f' % statistics.mean(w['clk_mhz'] for w in ws))
    print('paired FPS changes', [round(r['ours']['fps']-r['game']['fps'],2) for r in rows])


if __name__ == '__main__':
    rows = []
    for run in sys.argv[1:]:
        data = json.loads((Path(run)/'windows.json').read_text())
        accepted, excluded = pairs(data)
        print(run, 'pairs', len(accepted), 'excluded start indices', excluded,
              'other engines', [w['others_gpu_pct'] for w in data if w['others_gpu_pct']])
        rows.extend(accepted)
    report(rows)
