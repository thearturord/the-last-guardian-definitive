"""Judge particle_monitor.py --endpoint ao_fog. No timings from correctness runs."""
import json
from pathlib import Path
import sys

from particle_report import check_log, require

SITES = {
    'm4_ao': 'half_depth tile_cull capsules screen blur_x blur_y lighting'.split(),
    'm4_fog': 'volume rasterize aberration'.split(),
}
GPU = {'m4_ao': {'tile_cull', 'capsules', 'blur_x', 'blur_y'}, 'm4_fog': set(SITES['m4_fog'])}


def pictures(key, end, verify):
    p = end['verify' if verify else 'check']
    if not verify:
        require(not p['first_difference'], f'{key}: {p["first_difference"]}')
        for site in SITES[key]:
            require(p['same_command'][site] > 0 and not p['different_command'][site] and
                    not p['undescribed'][site], f'{key}: command {site}')
    for view in (('242', '243') if verify else ('160',) if key == 'm4_ao' else ('240', '241')):
        c = p['pictures']['by_view'][view]
        print(key, view, c)
        require(c['equal_changed'] > 0 and c['different'] == 0, 'no useful picture comparison or different')
        if not verify:
            require(c['control_caught'] > 0, 'no visible control')


def delta(a, b, key, exercise, stamps):
    def diff(field, k):
        return b[field].get(k, 0) - a[field].get(k, 0)
    require(a['live'] and b['live'] and a['mode'] == b['mode'] == 'own', key + ' inactive')
    require(b['ours_whole'] > a['ours_whole'], key + ' no whole stage')
    for stats in (a, b):
        require(all(set(stats[field]) == set(SITES[key]) for field in ('ours', 'game', 'dropped')), 'incomplete site counts')
    handbacks, expected = [], 0
    counts = []
    for site in SITES[key]:
        lost = diff('refused', site + ':exercise_discard')
        require(lost >= 0 and (exercise or not lost), 'unexpected exercise')
        expected += lost
        handbacks.append(lost)
        require(diff('ours', site) > 0 and diff('game', site) == expected, f'{site} inconsistent handback')
        counts.append(diff('ours', site) + diff('game', site))
        require(diff('dropped', site) == 0, site + ' dropped')
        if stamps and site in GPU[key]:
            x, y = a['gpu'][site], b['gpu'][site]
            require(y['ours_n'] > x['ours_n'], site + ' no native timestamp')
            if expected >= 2:
                require(y['game_n'] > x['game_n'], site + ' no fallback timestamp')
    require(max(counts) - min(counts) <= 1, 'commands missing across the window')
    return handbacks


def report(path):
    meta = dict(line.split('=', 1) for line in (path / 'env').read_text().splitlines())
    d = json.loads((path / 'windows.json').read_text())
    require(d['library'] == (path / 'lib.sha256').read_text().split()[0], 'wrong library')
    check_log((path / 'game.log').read_text(errors='replace').lower())
    windows = [w for w in d['windows'] if w['verified'] and w['cave'] and w['before'] and w['after']]
    require(windows, 'no proven two-light and geometry cave window')
    print('cave windows with native lights and geometry', len(windows), 'of', len(d['windows']))
    for key in SITES:
        setting = 'TLG_' + key.upper()
        last = d['report'][key]
        print(key, last['mode'], 'whole/part/game', last['ours_whole'], last['ours_part'], last['game_whole'],
              'refusals', last['refused'], 'drops', last['dropped'])
        require(not any(last['dropped'].values()), key + ' unexpected drop')
        if meta[setting] == 'check':
            require(last['mode'] == 'check', key + ' expected check mode')
            pictures(key, last, False)
            continue
        if meta.get(setting + '_VERIFY') == '1':
            pictures(key, last, True)
        exercise = meta.get(setting + '_EXERCISE') == '1'
        totals = [0] * len(SITES[key])
        good = 0
        for w in windows:
            try:
                handbacks = delta(w['before'][key], w['after'][key], key, exercise, meta.get('TLG_VKB_STAMPS') == '1')
            except ValueError as exc:
                print(key, 'excluded', round(w['at'], 1), exc)
                continue
            good += 1
            totals = [x + y for x, y in zip(totals, handbacks)]
        print(key, good, 'windows, staged discards', dict(zip(SITES[key], totals)))
        require(good and (not exercise or min(totals) > 0), key + ' incomplete')


if __name__ == '__main__':
    report(Path(sys.argv[1]))
