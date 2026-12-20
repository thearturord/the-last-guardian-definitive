# SPDX-License-Identifier: GPL-2.0-or-later
"""Relate S20/S21 and deferred colour across adjacent recorded intervals.

Content equality alone isn't evidence that no graphics command touched the
image. Use the actual S12 attachment chain for ordering. Never bridge bursts.
"""
import json
from pathlib import Path
import sys
from collections import Counter, defaultdict
from history import links, pieces, require, STAGES


def words(data):
    require(len(data)==320*180*4,'expected full 180p attachment')
    return memoryview(data).cast('I')


def count(seed, normals, outputs, wrong):
    require(len(outputs)==3,'need all three reader stages')
    n=changed=0
    for v,m,a,b,c,bad in zip(*map(words,(seed,normals,*outputs,wrong)),strict=True):
        if m >> 30:
            require(v==a==b==c,'lost earlier colour')
            n+=1
            changed+=bad!=v
    return n,changed


def audit(folder):
    with (folder/'frames.jsonl').open() as f:
        bursts={}
        for d in map(json.loads,f):
            require(bursts.setdefault(d['n'],d['burst'])==d['burst'],'ambiguous burst')
    groups=defaultdict(list)
    with (folder/'dispatches.jsonl').open() as f:
        for d in map(json.loads,f):
            if d.get('whole') and d['program'][-8:] in STAGES:
                groups[d['whole']['frame']].append(d)
    meta=json.loads((folder/'dataset.json').read_text())['whole_frames']
    prev={x['n']:x.get('late',{}).get('snapshots',{}) for x in meta}
    pairs=[]
    stats=Counter()
    for i in sorted(prev):
        if i not in bursts or i-1 not in bursts or bursts[i]!=bursts[i-1]:
            stats['open_start']+=1
            continue
        if not groups[i]:
            stats['unavailable']+=1
            continue
        require([d['program'][-8:] for d in groups[i]]==list(STAGES),'partial lighting')
        direct=groups[i][0]['whole']['images']
        require(direct[0]['format']==64 and direct[5]['format']==122,'wrong normal or colour')
        normal=direct[0]['before']
        colours=[]
        for d in groups[i]:
            output,=[x for x in d['whole']['images'] if x['written']]
            colours.append(output)
        seeds=links(colours)
        def snap(stage):
            x,=prev[i-1][stage]
            require(x['size'][:2]==[320,180] and x['format']==122,'invalid snapshot')
            return x['piece']
        require(snap('before23')==seeds[0], 'previous S23 entry does not match')
        if 'after21' in prev[i-1]:
            require(snap('after21')==seeds[0], 'later intervening colour')
            stats['verified_at_s21']+=1
        else:
            stats['s23_only']+=1
        pairs.append((seeds,normal,snap('after20')))
    require(pairs,'no adjacent lighting inputs')
    raw=pieces(folder/'pieces',{k for seq,n,w in pairs for k in (*seq,n,w)})
    for seq,n,w in pairs:
        surviving,different=count(raw[seq[0]],raw[n],[raw[k] for k in seq[1:]],raw[w])
        stats['adjacent']+=1
        stats['inherited']+=surviving
        stats['changed_since_temporal']+=different
        stats['pairs_sensitive_to_older_input']+=different>0
    return stats


if __name__=='__main__':
    total=Counter()
    for folder in map(Path,sys.argv[1:]):
        result=audit(folder)
        print(folder.name,json.dumps(result,sort_keys=True))
        total.update(result)
    require(total['adjacent'] and total['inherited'],'no evidence')
    print('total',json.dumps(total,sort_keys=True))
