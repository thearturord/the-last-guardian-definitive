# SPDX-License-Identifier: GPL-2.0-or-later
"""Check all retained cave lighting allocations against host mappings.
Use after verify_handoff.sh. Conservative over the entire trace, even
before the first use or after the last. Does not check device writers.
"""
from collections import Counter
import json
from pathlib import Path
import sys
from rows import require


def allocations(source):
    size={}
    exposed=set()
    counts=Counter()
    for item in map(json.loads,source.open()):
        f=item['function']
        if f.get('return','VK_SUCCESS')!='VK_SUCCESS':
            continue
        name=f['name']
        a=f['args']
        counts[name]+=1
        if name=='vkAllocateMemory':
            key=a['pMemory']
            require(key and key not in size,'unknown allocation generation')
            info=a['pAllocateInfo']
            size[key]=info['allocationSize']
            ext=info.get('pNext')
            while ext:
                if ext['sType'] not in {'VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO',
                                        'VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO'}:
                    exposed.add(key)
                    counts['external or unknown']+=1
                ext=ext.get('pNext')
        elif name.startswith(('vkMapMemory','vkUnmapMemory')):
            exposed.add(a.get('pMemoryMapInfo',a.get('pMemoryUnmapInfo',a))['memory'])
        elif name=='vkFlushMappedMemoryRanges':
            exposed.update(x['memory'] for x in a['pMemoryRanges'])
        elif name=='vkGetMemoryFdKHR':
            exposed.add(a['pGetFdInfo']['memory'])
        else:
            require(name in {'vkGetMemoryHostPointerPropertiesEXT','vkFreeMemory'},name)
    require(counts['vkMapMemory'] and counts['external or unknown'] and exposed<=size.keys(),
            'missing mapping or allocation coverage')
    return size,exposed,counts


def isolated(bound,private,exposed):
    require(not bound.keys() & exposed,'pinned resource may be host written')
    require(private.total()==96 and private.keys()<=exposed,'unexpected host-visible control')


def check(dataset,root):
    size,exposed,counts=allocations(root/'mappings.jsonl')
    rows=list(map(json.loads,(root/'resolved.jsonl').open()))
    mem=rows.pop()['memory']
    whole=[r['whole'] for r in map(json.loads,(dataset/'dispatches.jsonl').open()) if 'whole' in r]
    require(len(whole)==96,'incomplete capture')
    bound=Counter()
    private=Counter()
    f=0
    for i,(_,_,_,kind,a) in enumerate(rows):
        if kind!='DispatchIndirect' or a['offset']!=12 or sum(
                x[3]=='CopyImageToBuffer' for x in rows[max(0,i-49):i])<3:
            continue
        jobs=[j for j in range(max(0,i-120),min(len(rows),i+160)) if rows[j][3].startswith('Dispatch')]
        k=jobs.index(i)
        for step,j in enumerate(jobs[k-3:k+3]):
            d=rows[j][4]
            buffers=[x[1] for x in d['descriptors'] if x[0]=='STORAGE_BUFFER']
            images=[x[1] for x in d['descriptors'] if 'IMAGE' in x[0]]
            if rows[j][3]=='DispatchIndirect':
                buffers.append(d['buffer'])
            for typ,slot,owner,stamp,held in whole[8*f+step]['device_borrow']['rows']:
                key=(buffers if typ=='buffer' else images)[slot]
                alloc,off,n=mem[str(key)]
                require(alloc in size and 0<=off<off+n<=size[alloc],'missing or short allocation')
                (bound if held else private)[alloc]+=1
        f+=1
    print('host events',dict(counts),'pinned',bound.total(),'on',len(bound),
          'allocations, exposed',dict((x,bound[x]) for x in bound.keys() & exposed),
          'unheld',private.total(),'exposed',sum(private[x] for x in exposed))
    require(f==12 and bound.total()==732,'incomplete borrowed set')
    isolated(bound,private,exposed)
    for alloc in bound:
        try:
            isolated(bound,private,exposed|{alloc})
        except ValueError as exc:
            require(str(exc)=='pinned resource may be host written','wrong exposure rejection')
        else:
            raise ValueError('host mapping escaped')
    print('PASS retained device allocations separate from mapped or external memory')


if __name__=='__main__':
    check(*map(Path,sys.argv[1:]))
