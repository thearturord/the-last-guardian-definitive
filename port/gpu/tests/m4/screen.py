# SPDX-License-Identifier: GPL-2.0-or-later
"""Bound five-command AO coverage without attributing seven-command frames to it."""
from pathlib import Path
import json
import sys

from retirement import require


def review(row):
    x = row['screen_only']
    require(x['plans'] > 0, 'no screen-only plans')
    require(not any(row['dropped'].values()), 'dropped site')
    if row['mode'] == 'own':
        require(row['live'] and x['mode'] == 1, 'screen path off')
        require(x['whole'] > 0 and not x['partial'], 'missing or partial screen stage')
        for site in ('half_depth', 'screen', 'blur_x', 'blur_y', 'lighting'):
            require(row['ours'][site] >= x['whole'], 'missing '+site)
        return x
    require(row['mode'] == 'check' and x['mode'] == 2, 'missing private check')
    checks = row['check']
    require(not checks['first_difference'] and not any(checks['different_command'].values())
            and not any(checks['undescribed'].values()), 'command mismatch')
    total, screen = checks['complete'], x['checks']
    require(total >= screen > x['controls'] > 0, 'no screen-only controls or baseline')
    for key in ('half_depth','screen','blur_x','blur_y','lighting','tile_cull','capsules'):
        want = total - screen if key in ('tile_cull','capsules') else total
        require(checks['same_command'][key] == want, 'incomplete sample boundary '+key)
    p = checks['pictures']['by_view']['160']
    require(not p['different'] and not p['control_missed_original_changed'], 'bad picture')
    # All stages share the same picture identifier. Conservatively allow every
    # other private check, including a pending one, to have been a visible hit.
    other = total - screen
    good = p['equal_changed'] - other
    caught = p['control_caught'] - other
    require(good > 0 and caught > 0, 'no independently attributable comparison and control')
    return dict(**x, completed_checks=total, changed_at_least=good, caught_at_least=caught)


if __name__ == '__main__':
    samples = (Path(sys.argv[1])/'samples.jsonl').read_text().splitlines()
    rows = [a for s in samples if (a := json.loads(s)['others'].get('m4_ao'))]
    require(rows, 'no AO data')
    print(json.dumps(review(rows[-1])))
