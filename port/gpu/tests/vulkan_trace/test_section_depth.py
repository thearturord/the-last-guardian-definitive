# SPDX-License-Identifier: GPL-2.0-or-later
"""Run on the actual launch log, removing one piece of evidence at a time."""
from pathlib import Path
import json
import sys

from section_depth import judge, pixel_evidence

root=Path(sys.argv[1])
report=json.loads((root/'costs.json').read_text())
lines=(root/(root.name+'.log')).read_text().splitlines()


def check(condition):
    if not condition:
        raise SystemExit('FAIL omission evidence')


def classify(log):
    return list(pixel_evidence(list(judge(report,log))))


rows=list(judge(report,lines))
check(list(pixel_evidence(rows))==[(9,'100e99d560',13)])
check(not next(r for r in rows if r['seq']==9)['whole_map_equal'])
for token in ('packed-reference seq=9 skipped=unlearned',
              'packed-reference seq=9 object=100e99d560',
              'section-depth seq=9 omitted=1',
              'section-depth seq=9 omitted=0',
              'issued=1 object=100e99d560 first=48'):
    check(not classify(line for line in lines if token not in line))
for slot in range(3):
    check(not classify(line for line in lines if not (
        line.startswith('section-depth seq=9 omitted=1') and f'slot={slot}' in line)))
check(not classify(line.replace('candidate=3f7b03f2','candidate=00000000')
                   if 'seq=9 omitted=1' in line else line for line in lines))
print('PASS sections2 pixel evidence, whole-map mismatch retained, 9 broken traces rejected')
