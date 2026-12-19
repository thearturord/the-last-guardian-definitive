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
    errors = []
    for key, row in sorted(rows.items()):
        p = programs[key]
        counts = [row[k] for k in ('agree', 'differ', 'refused', 'indirect')]
        if (min(counts) < 0 or sum(counts) != p['dispatches'] or not sum(counts)
                or sum(p['shapes'].values()) != p['dispatches'] or p['in_more_shapes']):
            errors.append(f'{key}: incomplete shapes or samples taken at different times')
        if row['differ']:
            errors.append(f"{key}: {row['differ']} differences")
    for key in ('3720723f', '5d756296'):
        if key not in rows:
            errors.append(key + ': no particle samples')
            continue
        p, row = programs[key], rows[key]
        multi = sum(n for text, n in p['shapes'].items()
                    if (m := re.match(r'groups (\d+)x', text)) and int(m[1]) > 1)
        print(f"{key}: {row['agree']}/{p['dispatches']} agree, {row['multi_agree']}/{multi} with X > 1")
        if not multi or multi != row['multi_agree'] or row['agree'] != p['dispatches']:
            errors.append(key + ': incomplete independent particle grid evidence')
    print(len(rows), 'programs,', sum(r['agree'] > 0 for r in rows.values()), 'with matches,',
          {k: sum(row[k] for row in rows.values()) for k in ('agree', 'differ', 'refused', 'indirect')})
    if errors:
        raise ValueError(', '.join(errors))


if __name__ == '__main__':
    try:
        report(json.loads(Path(sys.argv[1]).read_text()))
    except (ValueError, KeyError) as error:
        sys.exit(f'Incomplete or differing: {error}')
