# SPDX-License-Identifier: GPL-2.0-or-later
"""Submitted depth comparisons for the cave rope. Run submitted.py with
a fourth argument of shadow. Arguments here: active.jsonl and slot image.
Only checks draw presence and index identity, not vertex contents or pixels.
"""
import json
from collections import Counter
import sys
from rows import require


def pairs(path,target):
    # Outcheck stores before, reference, candidate at 2*half, 0, half.
    result=[]
    pending=None
    for line in open(path):
        item=json.loads(line)
        if isinstance(item,dict):
            require(len(item['queues'])==1,'multiple queues')
            break
        seq,_,idx,kind,a=item
        if pending and not result and phase==1 and pending==[[],[]] and seq>last+1:
            print('UNAVAILABLE empty startup reference without native readback',last)
            pending=None
        if pending:
            require(seq==last+1,'gap in comparison')
            last=seq
            if kind.startswith('Draw') and any(t and t[0]==target for t in a['targets']):
                require(kind in ('DrawIndexed','DrawIndexedIndirect'),'unmodelled geometry')
                pending[phase].append((idx,a))
        if kind!='CopyImageToBuffer' or a['srcImage']!=target:
            continue
        r,=a['pRegions']
        e=r['imageExtent']
        if (e['width'],e['height'])!=(2048,2048):
            continue
        off=r['bufferOffset']
        if off==2*2048*2048*4:
            require(not pending,'nested comparison')
            last=seq
            pending=[[],[]]
            phase=0
            dst=a['dstBuffer']
        elif pending:
            require(dst==a['dstBuffer'] and off==phase*2048*2048*4,'mispaired readbacks')
            phase+=1
            if phase==2:
                result.append(pending)
                pending=None
    else:
        raise ValueError('incomplete extraction')
    require(not pending,'incomplete last comparison')
    return result


def compare(path,target):
    # First sighting of the unique packed signature. Compare all following
    # references against this same index buffer, even where nobody binds it.
    key=None
    counts=Counter()
    for ref,actual in pairs(path,target):
        packed=[(idx,a) for idx,a in actual if a.get('indexCount')==49320 and a['firstIndex']==0
                and sorted(x[3] for x in a['descriptors'] if x[0]=='STORAGE_BUFFER')==[1920,39120,312960]]
        if not packed and key is None:
            continue
        require(len(packed)==1,'ambiguous or missing native packed draw')
        idx,a=packed[0]
        if key is None:
            key=a['index']['buffer']
        require(a['index']['buffer']==key,'changed packed index allocation')
        legacy,native=[Counter(x['index']['buffer'] for _,x in draws) for draws in (ref,actual)]
        require(native[key]==1 and legacy[key]<=1,'ambiguous index reuse')
        counts['both' if legacy[key] else 'only native']+=1
        if not legacy[key]:
            print('native command',idx,'index buffer',key,'legacy',len(ref),'native',len(actual),
                  'shared index uses',(legacy&native).total(),'only native',native-legacy,'only legacy',legacy-native)
    require(key and counts['both'],'no paired control')
    print('packed draws',dict(counts))


if __name__=='__main__':
    compare(sys.argv[1],int(sys.argv[2]))
