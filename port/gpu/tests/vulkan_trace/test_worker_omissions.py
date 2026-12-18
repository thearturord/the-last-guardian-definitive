# SPDX-License-Identifier: GPL-2.0-or-later
"""Run on the unlearned1 fixture. No attribution on incomplete evidence."""
from pathlib import Path
import json
import sys
from worker_omissions import review

root=Path(sys.argv[1])
data=json.loads((root/'costs.json').read_text())['checked']
log=(root/'unlearned1.log').read_text().splitlines()


def check(lines,expected):
    found={(r['light'],r['seq']) for r in review(data,lines) if r['whole_map_restored']}
    if found!=expected:
        raise ValueError(f'{found} instead of {expected}')


check(log,{(0,69),(1,8)})
for token in ('unlearned-draw light=1 seq=8 ', 'unlearned-pass light=1 seq=8 ',
              'section-depth seq=8 omitted=1', 'section-depth seq=8 omitted=0',
              'unlearned-test seq=8 '):
    check((line for line in log if token not in line),{(0,69)})
    check(log+[line for line in log if token in line],{(0,69)})
check(log+['unlearned-pass light=0 seq=8 total=0 named=0'],{(0,69)})
check([line.replace('exact=1','exact=0') for line in log],set())
print('PASS omissions, incomplete check 4 stays open, 12 bad traces rejected')
