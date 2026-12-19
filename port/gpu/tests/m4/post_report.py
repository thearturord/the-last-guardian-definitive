"""Conservative verdicts for the short, instrumented M4 post runs."""
import json
from pathlib import Path
import sys
from particle_report import check_log, require

SITES = ('bright', 'x3', 'y3', 'add2', 'x2', 'y2', 'add1', 'x1', 'y1', 'add0', 'x0', 'y0',
         'dof_y', 'dof_x', 'post1', 'post2')
PROGRAMS = {'bright', 'x', 'y', 'add', 'dof_y', 'dof_x', 'post1', 'post2'}


def compare(end, windows):
    rows = end['commands']
    require(len(rows) == len(SITES) and end['mode'] == 2, 'missing check sites or mode')
    views = (end.get('pictures') or {}).get('by_view', {})
    failures = []
    for i, (name, row) in enumerate(zip(SITES, rows)):
        picture = views.get(str(0x150 + i), {})
        print(name, row, picture)
        def gained(key):
            def at(snapshot):
                by_view = (snapshot.get('pictures') or {}).get('by_view', {})
                return by_view.get(str(0x150 + i), {}).get(key, 0)
            return sum(at(w['after']) - at(w['before']) for w in windows)
        if not (row['checked'] > row['spoiled'] > 0 and not row['issued'] and
                row['equal'] == row['checked'] and row['different'] == 0 and
                gained('equal_changed') > 0 and picture.get('different') == 0 and
                gained('control_caught') > 0 and gained('control_missed_original_changed') == 0):
            failures.append(name)
    require(not failures, 'missing or incorrect check at ' + ', '.join(failures))


def replacement(a, b, exercise):
    require(a['mode'] == b['mode'] == 1, 'wrong post mode')
    require(len(a['commands']) == len(b['commands']) == len(SITES), 'missing site')
    require(set(a['gpu']) == set(b['gpu']) == PROGRAMS, 'missing GPU timers')
    for k in PROGRAMS:
        start, stop = a['gpu'][k], b['gpu'][k]
        require(stop['ours_n'] > start['ours_n'], 'no GPU work for ' + k)
        if not exercise:
            require(stop['game_n'] == start['game_n'], 'also running original ' + k)
    refused = {key for key, n in b['refused'].items() if n != a['refused'].get(key, 0)}
    expected = {'exercise_discard', '15_bloom_not_of_the_picture'} if exercise else set()
    require(refused <= expected, 'unexpected refusal during replacement ' + str(refused - expected))
    discarded = []
    for name, old, new in zip(SITES, a['commands'], b['commands']):
        seen, ours, failed = (new[k]-old[k] for k in ('seen', 'issued', 'discarded'))
        require(ours > 0 and seen > 0 and failed >= 0 and (exercise or failed == 0), name + ' inactive')
        # Counters are sampled during recording. At most one command for
        # this site can be between entry and completion at either endpoint.
        skipped = 0
        if exercise and name == 'post2':
            key = '15_bloom_not_of_the_picture'
            skipped = b['refused'].get(key, 0) - a['refused'].get(key, 0)
        require(abs(seen - ours - failed - skipped) <= 1, name + ' unexplained handback')
        discarded.append(failed)
    return discarded


def report(path):
    env = dict(s.split('=', 1) for s in (path/'env').read_text().splitlines())
    data = json.loads((path/'windows.json').read_text())
    require(data['library'] == (path/'lib.sha256').read_text().split()[0], 'wrong library')
    check_log((path/'game.log').read_text(errors='replace').lower())
    windows = [w for w in data['windows'] if w['verified'] and w['cave'] and w['before'] and w['after']]
    last = data['report']
    print('verified cave windows', len(windows), 'refusals', last['refused'])
    require(windows, 'no verified cave window')
    if env['TLG_M4_POST'] == 'check':
        compare(last, windows)
    else:
        exercise = env.get('TLG_M4_POST_EXERCISE') == '1'
        print('commands', last['commands'])
        counts = [replacement(w['before'], w['after'], exercise) for w in windows]
        dropped = list(map(sum, zip(*counts)))
        print('deliberate discards during verified windows', dropped)
        if exercise:
            require(all(n > 0 for n in dropped), 'not all sites discarded')
            for name in PROGRAMS:
                require(sum(w['after']['gpu'][name]['game_n'] - w['before']['gpu'][name]['game_n']
                            for w in windows) > 0, 'missing GPU handback for ' + name)
    print('PASS post', path.name)


if __name__ == '__main__':
    report(Path(sys.argv[1]))
