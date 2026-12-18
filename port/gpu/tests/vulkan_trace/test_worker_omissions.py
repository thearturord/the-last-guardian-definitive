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

# A changed material flag alone is insufficient. Require a primitve-specific
# bound version, both image comparisons and a unique join on this light.
evidence=[
    'unlearned-pass light=0 seq=69 total=0 named=0',
    'version-draw seq=69 object=abc material=def section=12 from=8 to=9',
    'version-test seq=69 examined=4 changed=1 ambiguous=0',
    'unlearned-test seq=69 named=0 removed=0 matched=1',
    'packed-region seq=69 omitted=0 exact=0',
    'packed-region seq=69 omitted=1 exact=1',
    'packed-probe seq=69 equal_without=1 view=6f001',
]
check(evidence,{(0,69)})
for i in range(len(evidence)):
    check(evidence[:i]+evidence[i+1:],set())
    check(evidence+[evidence[i]],set())
for a,b in [('to=9','to=8'),('view=6f001','view=6f002'),('ambiguous=0','ambiguous=1'),
            ('changed=1','changed=2'),('equal_without=1','equal_without=0')]:
    check([s.replace(a,b) for s in evidence],set())
print('PASS changed version, 19 incomplete, duplicated or false explanations rejected')

# Light 0 and light 1 can have the same sequence number in different
# frames. Named tests should still join. Missing light tags cannot help.
tagged=[s+' light=0' if s.startswith(('version-','unlearned-test')) else s for s in evidence]
peer=[s.replace('light=0','light=1').replace('6f001','6f002')
      for s in tagged if not s.startswith('packed-region')]
check(tagged+peer,{(0,69)})
check([s for s in tagged if not s.startswith('version-test')]+peer,set())
print('PASS independent light identities under sequence reuse')
