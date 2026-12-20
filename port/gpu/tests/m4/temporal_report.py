# SPDX-License-Identifier: GPL-2.0-or-later
"""S20 audit. Each sampled draw must have both named outputs."""
from collections import Counter
import json
from pathlib import Path
import re
import sys


def report(lines, replace):
    plans, planes = {}, {}
    refused = Counter()
    seen = {k:set() for k in ('issued','discard','gpu','aborted','seeded')}
    for line in lines:
        if 'm4-temporal ' not in line:
            continue
        row = dict(re.findall(r'(\w+)=(\S+)',line.partition('m4-temporal ')[2]))
        if 'refused' in row:
            refused[row['refused']] += 1
        elif 'scene' in row:
            seq = int(row['seq'])
            if seq in plans or row['read'] == row['write'] or row['scene'] == row['history']:
                raise ValueError('ambiguous plan or self-alias')
            plans[seq] = row
        elif 'plane' in row:
            key = (int(row['seq']), row['plane'])
            if key in planes or row['size'] != '320x180' or row['format'] != '122':
                raise ValueError('duplicate or unsupported picture')
            planes[key] = row
        else:
            field = next(k for k in seen if k in row)
            n = int(row[field])
            if n in seen[field] or (field=='gpu' and int(row['ns']) <= 0):
                raise ValueError('duplicate or invalid execution')
            seen[field].add(n)
    if not seen['gpu'] <= seen['issued'] or seen['issued'] & seen['discard']:
        raise ValueError('receipt without issuance, or dual issuance')
    if not set().union(*seen.values()) <= plans.keys():
        raise ValueError('execution without a plan')
    counts = Counter({k:len(v) for k,v in seen.items()})
    demonstrated = {k:set() for k in ('control','exact','recovery')}
    for n,r in plans.items():
        prev=plans.get(n-1)
        if prev:
            counts['linked' if r['read']==prev['write'] else 'breaks'] += 1
        if n in seen['discard'] and n+1 in seen['issued']:
            counts['next_native'] += 1
        pair=[planes.pop((n,r[k]),None) for k in ['scene','history']]
        if not any(pair):
            continue
        if n not in seen['seeded'] or n in seen['aborted']:
            raise ValueError('unchecked history precondition')
        if not all(pair) or pair[0]['mode']!=pair[1]['mode']:
            raise ValueError('incomplete pair')
        mode=int(pair[0]['mode'])
        if mode not in (0,1,2) or (n in seen['discard'])!=(mode==2) or n in seen['issued']:
            raise ValueError('inconsistent mode')
        verdict=['exact','control','recovery'][mode]
        if pair[1]['pattern']!=str(int(mode==1)):
            verdict='wrong'
        elif mode==1:
            if pair[1]['exact']!='0':
                verdict='wrong'
            elif pair[0]['exact']!='0':
                verdict='blind'
        elif any(x['exact']!='1' for x in pair):
            verdict='wrong'
        elif pair[0]['changed']!='1':
            verdict='unchanged'
        if verdict in demonstrated:
            demonstrated[verdict].add(r['write'])
        counts[verdict]+=1
    if planes:
        raise ValueError('unmatched output')
    need=('gpu','recovery','next_native') if replace else ('exact','control')
    passed=all(counts[k] for k in need) and counts['linked'] and not any(
        counts[k] for k in ('wrong','aborted','breaks'))
    for k,v in demonstrated.items():
        counts[k+'_backings']=len(v)
    return dict(plans=len(plans), evidence=counts, refused=refused, supported=bool(passed))


if __name__=='__main__':
    with Path(sys.argv[1]).open(errors='replace') as f:
        result=report(f,'--fault' in sys.argv)
    print(json.dumps(result))
    if not result['supported']:
        sys.exit(1)
