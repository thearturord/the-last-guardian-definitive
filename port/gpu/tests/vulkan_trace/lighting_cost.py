# SPDX-License-Identifier: GPL-2.0-or-later
"""Summarize L4 handoff and matched benchmarks from the same tested library.

Arguments are a correctness directory followed by the two reversed runs.
GPU cost is the sum of pass means per window. FPS pools frame intervals.
"""
import json
from pathlib import Path
import statistics
import sys

from lighting_handoff import inspect, require


def measured(check, runs):
    require(len(runs) == 2 and len({check, *runs}) == 3, 'need three distinct directories')
    library = (check / 'lib.sha256').read_text().split()[0]
    stamp = (check / 'replayed.txt').read_bytes()
    require(len(library) == 64 and stamp.count(b' refused\n') >= 7, 'missing replay proof')
    paths = {'game': [], 'own': []}
    orders, differences = [], []
    for directory in [check, *runs]:
        require((directory / 'lib.sha256').read_text().split()[0] == library
                and (directory / 'replayed.txt').read_bytes() == stamp, 'different builds or replays')
        settings = dict(line.split() for line in (directory / 'switches.txt').read_text().splitlines()[1:])
        for name in ('LIGHT_GRAPH', 'LIGHT_EXIT', 'LIGHT_PUBLISH', 'LIGHT_OWN',
                     'SHADOW_OWN', 'GBUFFER_OWN', 'GBUFFER_VARIANTS'):
            require(settings[name] == '1', 'disabled '+name)
        require(settings['SHADOW_LIGHTS'] == '2' and settings['RESOLUTION'] == '320x180',
                'other lights or resolution')
        require(settings['LIGHT_CHECK'] == settings['QUERY_TRACE'] ==
                ('1' if directory == check else 'unset'), 'instrumentation')
        result = inspect(directory)
        data = json.loads((directory / 'lighting.json').read_text())
        require(result['status'] == 'PASS' and all('total_us' in r for r in result['windows']),
                'missing L4 verdict at '+directory.name)
        if directory == check:
            require(not data['bench'], 'no correctness run')
            pictures = result['pictures']
            continue
        orders.append(data['bench'])
        rows = {r['index']: r for r in result['windows']}
        for pair in result['pairs']:
            times = {}
            for i in pair:
                w, r = data['windows'][i], rows[i]
                paths[r['mode']].append((w, r))
                times[r['mode']] = r['total_us']
            differences.append(times['own'] - times['game'])
    require(orders[0].translate(str.maketrans('ag','ga')) == orders[1], 'order not reversed')
    output = dict(library=library, pictures=pictures, pairs=len(differences),
                  deltas_us=differences, mean_delta_us=statistics.mean(differences))
    for mode, entries in paths.items():
        durations = sorted(x for w, _ in entries for x in w['ms'])
        output[mode] = dict(frames=len(durations), fps=1000/statistics.mean(durations),
                            median=statistics.median(durations), p95=durations[int(len(durations)*.95)],
                            cpu_ms=statistics.mean(w['cpu'] for w, _ in entries),
                            **{k: statistics.mean(r[k] for _, r in entries)
                               for k in ('mask_us', 'tile_us', 'us', 'total_us')})
    return output


if __name__ == '__main__':
    print(json.dumps(measured(Path(sys.argv[1]), list(map(Path, sys.argv[2:]))), indent=2))
