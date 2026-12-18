# SPDX-License-Identifier: GPL-2.0-or-later
"""Judge an M2 serial-engine check. Count all refusals and unpaired records.
This is evidence about depth only. A scan miss is not proof of visible impact.
"""
import json
from pathlib import Path
import sys


def review(lines):
    calls, images, versions, probes, changes = {}, {}, {}, {}, {}
    for line in lines:
        if 'Fault: exception' in line or 'VUID-' in line or 'device lost' in line.lower():
            raise ValueError('fault in launch')
        if not line.strip():
            continue
        tag, *fields = line.split()
        if tag in ('serial-version','version-test','version-draw'):
            item = dict(f.split('=',1) for f in fields)
            key = int(item['light']), int(item['seq'])
            if tag == 'version-draw':
                changes.setdefault(key,[]).append(item)
            else:
                dst = versions if tag == 'serial-version' else probes
                if key in dst:
                    raise ValueError('duplicate material evidence')
                dst[key] = item
            continue
        if tag not in ('serial-engine', 'serial-depth'):
            continue
        row = dict(f.split('=', 1) for f in fields)
        key = int(row['light']), int(row['seq'])
        table = calls if tag == 'serial-engine' else images
        if key in table or key[0] not in (0, 1) or key[1] < 1:
            raise ValueError(f'bad key {tag} {key}')
        if row['control'] not in ('0','1'):
            raise ValueError('control flag')
        table[key] = row
    if images.keys() - calls.keys():
        raise ValueError('unmatched depth')
    results = []
    for light in (0, 1):
        refused, pending, diff, failed, cold = [], [], [], [], []
        ordinary = controls = restored = 0
        explained = []
        unscanned = []
        unknown = {}
        for key, r in sorted(calls.items()):
            if key[0] != light:
                continue
            seq = key[1]
            if r['entry'] != '01c74a00' or r['compared'] not in ('0','1'):
                raise ValueError('missing engine reference')
            kinds = [int(r[k]) for k in ('unknown','ambiguous','incomplete')]
            if min(kinds) < 0 or int(r['missing']) != sum(kinds) or not sum(kinds) <= int(r['steps']):
                raise ValueError('scan counts')
            if r['scanned'] != '1':
                unscanned.append(seq)
            else:
                unknown[r['reason']] = unknown.get(r['reason'],0) + kinds[0]
            if (r['compared'] == '1') != (r['reason'] == 'none'):
                raise ValueError('inconsistent reference outcome')
            recovery = (r.get('fallback') == '1' and r.get('observed') == '1'
                        and r['control'] == '0' and r['reason'] == 'unplanned')
            if r['compared'] == '1' and r.get('fallback','0') != '0':
                raise ValueError('fallback credited as native')
            if r['compared'] == '0' and not recovery:
                if key in images:
                    raise ValueError('refused with depth')
                refused.append([seq,r['reason']])
                continue
            if key not in images:
                pending.append(seq)
                continue
            d = images[key]
            pixels = int(d['pixels'])
            if (r['control'] != d['control'] or d['exact'] != str(int(pixels == 0))
                    or not 0 <= pixels <= 2048**2 or not 0 < int(d['active']) <= 2048**2):
                raise ValueError(f'invalid depth {key}')
            if recovery:
                restored += 1
                if pixels:
                    diff.append([seq,int(r['frame']),pixels])
            elif r['control'] == '1':
                controls += 1
                if not pixels:
                    failed.append(seq)
            else:
                ordinary += 1
                if r['scanned'] == '1' and kinds[0]:
                    cold.append(dict(seq=seq,frame=int(r['frame']),unknown=kinds[0],pixels=pixels))
                if pixels:
                    draws = changes.get(key, [])
                    p = probes.get(key, {})
                    distinct = {(x['object'], x['material'], x['section']) for x in draws}
                    ok = (versions.get(key,{}).get('exact') == '1' and
                          p.get('ambiguous') == '0' and
                          int(p['examined']) >= int(p['changed']) == len(draws) == len(distinct) > 0 and
                          all(int(x['to'],16) and int(x['from'],16) != int(x['to'],16) for x in draws))
                    if ok:
                        explained.append([seq,int(r['frame']),pixels,len(draws)])
                    else:
                        diff.append([seq,int(r['frame']),pixels])
        # Do not let a warm exact match substitute for a first-use sample.
        status = ('FAIL' if failed or diff else 'OPEN' if not cold or not controls
                  or pending or refused or unscanned else 'PASS')
        results.append(dict(light=light,status=status,ordinary=ordinary,controls=controls,
                            material_reproduced=explained,restored=restored,failed_controls=failed,cold=cold,differences=diff,
                            pending=pending,refusals=refused,unknown_steps=unknown,unscanned=unscanned))
    return results


if __name__ == '__main__':
    with Path(sys.argv[1]).open(errors='replace') as f:
        out = review(line for line in f if line.strip())
    print(json.dumps(out))
    sys.exit(0 if all(x['status']=='PASS' for x in out) else 1)
