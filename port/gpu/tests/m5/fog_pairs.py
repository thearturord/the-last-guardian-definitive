# SPDX-License-Identifier: GPL-2.0-or-later
"""Summarize paired headless fog_lane.sh --time output. Times are GPU ms."""
import argparse
import math
from pathlib import Path
import statistics as stats


def require(ok, what):
    if not ok:
        raise ValueError(what)


def report(path):
    lines = path.read_text().splitlines()
    require(bool(lines) and lines[-1].startswith('PASS frames '), 'no final verdict')
    parts = lines[-1].replace('compute family ', 'compute_family ').split()[1:]
    require(len(parts) % 2 == 0, 'bad counter fields')
    counters = dict(zip(parts[::2], map(int, parts[1::2])))
    n = counters['frames']
    require(n > 0 and counters['validation'] == 0 and counters['compute_family'] > 0, 'need timed runs')
    require(counters['checked'] == 34*n and counters['omissions'] == n, 'incomplete controls')
    rows = {}
    for line in lines:
        if not line.startswith('sample '):
            continue
        _, frame, repeat, lane, *values = line.split()
        key = (int(frame), int(repeat), int(lane))
        require(key not in rows and len(values) == 4, 'duplicate or partial sample')
        t = list(map(float, values))
        require(all(math.isfinite(x) and x >= 0 for x in t), 'invalid measurement')
        total, fog, partner, overlap = t
        require(0 < min(fog, partner) and max(fog, partner) <= total and overlap <= min(fog, partner), 'invalid interval')
        require(key[-1] or not overlap, 'serial overlap')
        rows[key] = t
    pairs = [(frame, r) for frame in range(n) for r in range(16)]
    require(set(rows) == {(*k, lane) for k in pairs for lane in (0, 1)}, 'unmatched trials')
    delta = [rows[k + (1,)][0] - rows[k + (0,)][0] for k in pairs]
    med = lambda lane: [round(stats.median(col), 4) for col in zip(*(rows[k + (lane,)] for k in pairs))]
    print(path.name, 'packets', counters['packets'], 'shared', counters.get('shared', 0), 'pairs', len(pairs),
          'serial', med(0), 'parallel', med(1), 'paired delta', round(stats.median(delta), 4),
          'wins', sum(x < 0 for x in delta))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('paths', type=Path, nargs='+')
    print('Medians in ms [interval, fog, partner, overlap]. Delta is parallel minus serial.')
    for file in parser.parse_args().paths:
        report(file)
