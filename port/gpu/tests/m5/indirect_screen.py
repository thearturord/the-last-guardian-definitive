# SPDX-License-Identifier: GPL-2.0-or-later
"""Upper bounds for a narrow multi-draw change preserving this draw order.

A shader-visible per-draw table or repacked argument buffer is a different
design. This checks neither equivalence of arbitrary resources nor savings.
"""
import argparse
from collections import Counter
import json
from pathlib import Path
import re
from history import pieces, require


def shadow(lines):
    # These are the native recorded shadow commands, *before* live elimination.
    state={}
    for line in lines:
        key=line.partition(' ')[0]
        if key in ('constants','streams','instances','alpha','pipeline','vertex','index'):
            state[key]=line
        if key=='draw':
            m=re.search(r' arguments (\S+) at (\d+)$',line)
            require(bool(m)==(' arguments ' in line),'unparsed shadow command')
            yield (m[1],int(m[2]),dict(state)) if m else None


def geometry(draws):
    # Captured game G-buffer ordering. No inference about tied native draws.
    for d in draws:
        require(d['submitted'] and d['kind'] in (0,2),'unclassified geometry')
        if d['kind']==2:
            obj,base,size,offset=d['args']
            require(obj and base and offset+20<=size,'missing indirect buffer')
            yield ((base,size),offset,tuple(d[k] for k in ('program','state','index','vertex','vs','ps')))
        else:
            yield None


def count(draws):
    stats=Counter(passes=1,draws=0,indirect=0,adjacent=0,same_buffer=0,contiguous=0,same_state=0)
    prev=None
    for d in draws:
        stats['draws']+=1
        if d:
            stats['indirect']+=1
        if d and prev:
            stats['adjacent']+=1
            if prev[0]==d[0]:
                stats['same_buffer']+=1
                if prev[1]+24==d[1]:
                    stats['contiguous']+=1
                    stats['same_state']+=int(prev[2]==d[2])
        prev=d
    return stats


def audit(path):
    frames=list(map(json.loads,(path/'frames.jsonl').read_text().splitlines()))
    roles=('commands','depth_draws','colour_draws')
    texts=pieces(path/'pieces',{f['texts'][r] for f in frames for r in roles if r in f.get('texts',{})})
    summary={r:Counter() for r in roles}
    for f in frames:
        for r in roles:
            if r not in f.get('texts',{}):
                continue
            raw=texts[f['texts'][r]]
            draws=shadow(raw.decode().splitlines()) if r=='commands' else geometry(json.loads(raw)['draws'])
            stats=count(draws)
            require(stats['draws']>0,'empty pass')
            summary[r].update(stats)
    require(all(x['passes'] for x in summary.values()),'incomplete dataset')
    return summary


if __name__=='__main__':
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('folder',type=Path)
    print(json.dumps(audit(parser.parse_args().folder),indent=2))
