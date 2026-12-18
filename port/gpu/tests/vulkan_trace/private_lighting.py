# SPDX-License-Identifier: GPL-2.0-or-later
"""Judge an S14 private comparison. Do not infer replacement or timing."""
import json
from pathlib import Path
import sys


def review(lines):
    seen = set()
    wrong = []
    ordinary = controls = refusals = 0
    reasons = set()
    for line in lines:
        if ('Fault: exception' in line or 'VUID-' in line or 'device lost' in line.lower()
                or 'assertion failed' in line.lower()):
            raise ValueError('fault during comparison')
        if not line.startswith('light-check '):
            continue
        if line.startswith('light-check refused='):
            number, reason = line[20:].strip().split(' reason=', 1)
            if int(number) <= refusals or not reason:
                raise ValueError('invalid refusal count')
            refusals = int(number)
            reasons.add(reason)
            continue
        row = dict(part.split('=', 1) for part in line.split()[1:])
        seq = int(row['serial'])
        if seq in seen or seq <= 0 or row['control'] not in ('0', '1'):
            raise ValueError('invalid or duplicate trial')
        seen.add(seq)
        diff, first, clock = [[int(v) for v in row[k].split(',')]
                              for k in ('stages', 'first', 'timeline')]
        if any(len(x) != 3 for x in (diff, first, clock)) or min(clock) <= 0 or clock != sorted(clock):
            raise ValueError('missing or reversed GPU completion')
        for d, p in zip(diff, first):
            if not (0 <= d <= 57600 and 0 <= p <= 57600 and (d == 0) == (p == 57600)):
                raise ValueError('invalid image evidence')
        control = int(row['control'])
        controls += control
        ordinary += 1 - control
        if any(diff[:2]) or bool(diff[2]) != bool(control):
            wrong.append(dict(serial=seq, control=control, pixels=diff, first=first))
    status = 'FAIL' if wrong else 'PASS' if ordinary and controls else 'OPEN'
    return dict(status=status, ordinary=ordinary, controls=controls, errors=wrong,
                last_refusal_counter=refusals, sampled_reasons=sorted(reasons))


if __name__ == '__main__':
    with Path(sys.argv[1]).open(errors='replace') as stream:
        result = review(stream)
    print(json.dumps(result))
    sys.exit(0 if result['status']=='PASS' else 1)
