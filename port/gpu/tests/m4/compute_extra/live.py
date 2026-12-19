# SPDX-License-Identifier: GPL-2.0-or-later
"""Reconcile one saved /stats sample. A dispatch match says nothing about pixels or ownership."""
import json
import re
import sys
from pathlib import Path


def report(stats):
    compute = stats['vkb']['compute']
    plan, census = compute['m4_plan'], compute['m4_shapes']
    rows = plan.get('extra_shapes', {})
    if not plan['on'] or not rows or census['dispatches_of_programs_left_out']:
        raise ValueError('missing plan counters or incomplete census')
    programs = census['programs']
    if rows.keys() != programs.keys():
        raise ValueError('unpaired programs: ' + str(sorted(rows.keys() ^ programs.keys())))
    errors, incomplete = [], []
    for key, row in sorted(rows.items()):
        p = programs[key]
        counts = [row[k] for k in ('agree', 'differ', 'refused', 'indirect')]
        overflow = p['in_more_shapes']
        if (min(*counts, overflow) < 0 or sum(counts) != p['dispatches'] or not sum(counts)
                or sum(p['shapes'].values()) + overflow != p['dispatches']):
            errors.append(f'{key}: counts disagree, check snapshot timing')
        if overflow:
            incomplete.append(f'{key}: {overflow} counted beyond shape detail limit')
        if row['differ']:
            errors.append(f"{key}: {row['differ']} differences")
    for key in ('3720723f', '5d756296'):
        if key not in rows:
            incomplete.append(key + ': no particle samples')
            continue
        p, row = programs[key], rows[key]
        multi = sum(n for text, n in p['shapes'].items()
                    if (m := re.match(r'groups (\d+)x', text)) and int(m[1]) > 1)
        print(f"{key}: {row['agree']}/{p['dispatches']} agree, {row['multi_agree']}/{multi} with X > 1")
        if not multi:
            incomplete.append(key + ': no multi-group sample')
        if not p['in_more_shapes'] and multi != row['multi_agree']:
            errors.append(key + ': multi-group agreements do not cover the sample')
        if row['agree'] != p['dispatches']:
            incomplete.append(key + ': incomplete particle comparison')
    print(len(rows), 'programs,', sum(r['agree'] > 0 for r in rows.values()), 'with matches,',
          {k: sum(row[k] for row in rows.values()) for k in ('agree', 'differ', 'refused', 'indirect')})
    if errors:
        raise ValueError(', '.join(errors))
    for reason in incomplete:
        print('OPEN', reason)
    return not incomplete


if __name__ == '__main__':
    try:
        if not report(json.loads(Path(sys.argv[1]).read_text())):
            sys.exit(3)
    except (ValueError, KeyError) as error:
        sys.exit(f'Incomplete or differing: {error}')
