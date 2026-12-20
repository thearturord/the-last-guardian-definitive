# SPDX-License-Identifier: GPL-2.0-or-later
"""Compare host publication with the source at recording and every captured GPU consumer.
Run reference.py first. These checks cover sampled contents, not intervening writes.
"""
from pathlib import Path
import collections
import copy
import json
import re
import sys

# Four tables, eight uses in the six dispatches before fog.
expected={'63375a84':{2:0,5:1,7:2}, 'c7bc26c4':{4:0},
          'f3d1253d':{2:3,5:0}, '775d0654':{1:3,4:1}}


def check(obs):
    errors=[]
    versions={}
    serials={}
    for frame,program,slot,table,address,size,actual,v in obs:
        label=(frame,program,slot)
        if not v:
            errors.append(('missing',label))
            continue
        _,serial,pub,rec=v[:4]
        if not isinstance(serial,int) or serial<=0 or not address or size!=(94208 if table==0 else 16384):
            errors.append(('identity',label))
        if not re.fullmatch('[a-f0-9]{32}',actual) or int(actual,16)==0:
            errors.append(('invalid',label))
        if pub!=rec:
            errors.append(('host changed',label))
        if rec!=actual:
            errors.append(('device differs',label))
        key=(frame,table)
        if versions.setdefault(key,(address,serial,actual))!=(address,serial,actual):
            errors.append(('split version',label))
        if serials.setdefault(serial,key)!=key:
            errors.append(('stale',label))
    return errors


def collect(root):
    frames=json.loads((root/'dataset.json').read_text())['whole_frames']
    obs=[]
    seen=set()
    with (root/'dispatches.jsonl').open() as stream:
        for line in stream:
            r=json.loads(line)
            p=r['program'][-8:]
            if 'whole' not in r or p not in expected:
                continue
            w=r['whole']
            f=w['frame']
            if w.get('missing') or (f,p) in seen:
                raise ValueError('incomplete or duplicated lighting pass')
            seen.add((f,p))
            rows=w.get('upload_versions',[])
            indexed={x[0]:x for x in rows}
            if len(rows)!=len(indexed) or indexed.keys()-expected[p].keys():
                raise ValueError('duplicate or unknown upload')
            for i,t in expected[p].items():
                a,n,write,name=r['bindings'][i]
                if write:
                    raise ValueError('expected a reader')
                obs.append([f,p,i,t,a,n,name,indexed.get(i)])
    if len(frames)!=12 or seen!={(i,p) for i in range(len(frames)) for p in expected}:
        raise ValueError('need all 12 recorded frames')
    return obs


def controls(obs):
    for fault in ['missing','host changed','device differs','stale','split version']:
        v=copy.deepcopy(obs)
        target=next(x for x in v if x[0]==1 and x[3]==0)
        if fault=='missing':
            target[-1]=None
        elif fault=='host changed':
            target[-1][2]=''
        elif fault=='device differs':
            target[-2]='1'*32 if target[-2]!='1'*32 else '2'*32
        elif fault=='stale':
            target[-1][1]=next(x[-1][1] for x in v if x[0]==0 and x[3]==0)
        else:
            target[-1][1]=max(x[-1][1] for x in v)+1
        if fault not in {e[0] for e in check(v)}:
            raise ValueError('undetected '+fault)


if __name__=='__main__':
    obs=collect(Path(sys.argv[1]))
    errors=check(obs)
    if errors:
        print('OPEN',collections.Counter(x[0] for x in errors),errors[:4])
        sys.exit(3)
    controls(obs)
    frozen=collections.Counter(o[3] for o in obs if o[-1][4:]==[True])
    print("Private snapshot uses by table",dict(frozen))
    if "--frozen" in sys.argv and sum(frozen.values())!=len(obs):
        raise SystemExit("OPEN missing private table copies")
    print('PASS 48 distinct uploads, 96 matching consumer hashes, 5 controls rejected')
