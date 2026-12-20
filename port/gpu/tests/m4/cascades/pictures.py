# SPDX-License-Identifier: GPL-2.0-or-later
"""One claim per layer. Empty, refused and blind samples cannot establish equivalence."""
from collections import Counter
import json
from pathlib import Path
import sys


def report(rows):
    seen = set()
    layers = [Counter() for _ in range(4)]
    for row in rows:
        layer = row['layer']
        if type(layer) is not int or not 0 <= layer < 4:
            raise ValueError('bad layer')
        counts = layers[layer]
        if 'refused' in row or row.get('result') == 'not compared':
            counts['refused'] += 1
            continue
        if row['n'] in seen:
            raise ValueError('duplicate verdict')
        seen.add(row['n'])
        picture, control = row['drawn_sections'], row['control']
        for d in (picture, control):
            if d['texels'] != 2048**2 or not 0 <= d['differing'] <= d['texels']:
                raise ValueError('partial image')
        if (row['result'] != ('different' if picture['differing'] else 'equal') or
                picture['drawn_theirs'] != control['drawn_theirs'] or
                control['drawn_ours'] != 0 or control['differing'] != control['drawn_theirs']):
            raise ValueError('inconsistent reference or control')
        counts['compared'] += 1
        counts['raw_texels'] += picture['differing']
        if picture['differing']:
            counts['wrong'] += 1
        elif not row['draw_count'] or not control['differing']:
            counts['blind'] += 1
        else:
            counts['visible_exact'] += 1
    return [dict(c, supported=bool(c['visible_exact'] and not c['wrong'] and not c['refused'])) for c in layers]


if __name__ == '__main__':
    verdict = report(json.loads(s) for s in Path(sys.argv[1]).read_text().splitlines())
    print(json.dumps(verdict))
    if not all(x['supported'] for x in verdict):
        sys.exit(1)
