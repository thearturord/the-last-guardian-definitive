# SPDX-License-Identifier: GPL-2.0-or-later
"""Judge an omission probe only in the cave rope's projected box.
Usage: rope_region.py RUN_DIRECTORY. No change to full-frame verdicts.
"""
import json
from pathlib import Path
import re
import sys


def require(condition, reason):
    if not condition:
        raise ValueError(reason)


def judge(report, lines):
    checks = {}
    for c in report['checked']['checks']:
        require(c['seq'] not in checks, 'duplicate first-light check')
        checks[c['seq']] = c
    regions, workers, actions = {}, {}, {}
    for line in lines:
        if not line.startswith(('packed-reference ', 'packed-region ')):
            continue
        row = dict(re.findall(r'(\w+)=(\w+)', line))
        seq = int(row['seq'])
        if seq not in checks:  # last snapshot precedes the failure windows
            continue
        if line.startswith('packed-region '):
            k = seq, int(row['omitted'])
            require(k not in regions and k[1] in (0, 1), 'ambiguous readback')
            if row['available'] != '1':
                continue
            inside, outside = int(row['inside']), int(row['outside'])
            require((inside + outside == 0) == bool(int(row['exact'])), 'raw result disagrees')
            regions[k] = inside, outside
        elif 'object' in row:
            require(seq not in workers, 'ambiguous draw')
            workers[seq] = int(row['object'], 16), row['key'], int(row['variant'], 16)
        else:
            require(seq not in actions, 'duplicate draw decision')
            require((row.get('issued') == '1') != (row.get('skipped') == 'unlearned'), 'unknown decision')
            actions[seq] = row.get('issued') == '1'

    positive, control = [], []
    for seq in sorted(workers):
        obj, key, variant = workers[seq]
        if (seq, 0) not in regions or (seq, 1) not in regions or seq not in actions:
            continue
        c = checks[seq]
        boxes = [p['place'] for p in c['pieces'] if p['object'] == obj]
        if c['control'] or len(boxes) != 1:
            continue
        x, y, right, bottom = boxes[0]
        if not actions[seq] and boxes[0] != [332, 502, 408, 571]:
            continue
        # The same object swings and its bounds expand after load. The
        # positive control must affect the original ROI within those bounds.
        if actions[seq] and not (x <= 332 and y <= 502 and right >= 408 and bottom >= 571):
            continue
        normal, omitted = regions[seq, 0], regions[seq, 1]
        if not actions[seq] and not variant and normal[0] and not omitted[0]:
            positive.append((seq, obj, key, normal, omitted))
        if actions[seq] and variant and not normal[0] and omitted[0]:
            control.append((seq, obj, key))
    require(positive, 'no matched omission resolving the rope box')
    matches = [(s, later, normal, omitted) for s, obj, key, normal, omitted in positive
               for later, o, k in control if later > s and obj == o and key == k]
    require(matches, 'no later visible control with the same object and shader key')
    return matches[0]


if __name__ == '__main__':
    root = Path(sys.argv[1])
    try:
        s, later, normal, omitted = judge(json.loads((root / 'costs.json').read_text()),
                                          (root / (root.name + '.log')).read_text(errors='replace').splitlines())
    except (ValueError, KeyError, OSError) as exc:
        sys.exit(f'OPEN {exc}')
    print(f'Observed only within rope box at {s}, later control {later}. '
          f'Inside/outside differences before {normal}, after omission {omitted}. '
          'Preserve the complete picture result.')
