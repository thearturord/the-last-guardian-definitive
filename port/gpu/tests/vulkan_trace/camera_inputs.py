# SPDX-License-Identifier: GPL-2.0-or-later
"""Cave camera vertex fetch contract and conservative physical read spans.
Requires dynamic layouts and resolved descriptors. The missing index contents
of an indirect draw require the whole tail. Never infer a read from stale
bindings after vkCmdSetVertexInputEXT sets an empty layout.
"""
from collections import Counter
import json
from pathlib import Path
import sys
from handoffs import history
from rows import require
from row_memory import spans

CORNER = [(16, 'R32G32B32A32_SFLOAT', 0)]
SKY = [(32, fmt, off) for fmt, off in zip(
    ('R32G32B32_SFLOAT','R8G8B8A8_SNORM','R8G8B8A8_UNORM','R8G8B8A8_SNORM','R32G32_SFLOAT'),
    (0,12,16,20,24), strict=True)]
FULL = 2**64-1


def vertex(scope, b):
    layout = b.get('vertex_layout')
    require(layout is not None, 'missing dynamic vertex layout')
    bindings = layout['pVertexBindingDescriptions'] or []
    attrs = layout['pVertexAttributeDescriptions'] or []
    want = CORNER if 4 <= scope <= 7 else SKY if scope == 8 else []
    require(len(bindings)==layout['vertexBindingDescriptionCount']==len(want)
            and len(attrs)==layout['vertexAttributeDescriptionCount']==len(want), 'vertex declaration')
    if not want:
        return []
    buf = b['vertex']
    require(buf and buf['firstBinding']==0 and
            len(buf['pBuffers'])==buf['bindingCount']==len(buf['pOffsets'])==len(want)
            and len(set(buf['pBuffers']))==1, 'vertex streams')
    for j,(stride,fmt,off) in enumerate(want):
        a, v = attrs[j], bindings[j]
        require(a['location']==a['binding']==v['binding']==j and a['offset']==0 and
                a['format']=='VK_FORMAT_'+fmt and v['stride']==stride and
                v['divisor']==1 and v['inputRate']=='VK_VERTEX_INPUT_RATE_VERTEX'
                and buf['pOffsets'][j]==off, 'vertex fetch')
    key=buf['pBuffers'][0]
    if scope==8:
        # The index data is not present in the assisted capture.
        return [(key,0,FULL)]
    first,count=(0,4) if scope%2 else (36*((scope-4)//2),36)
    require((b['firstVertex'],b['vertexCount'],b['instanceCount'])==(first,count,1),'corner range')
    return [(key,first*16,count*16)]


def run(root):
    with (root/'resolved.jsonl').open() as f:
        rows=list(map(json.loads,f))
    meta=rows.pop()
    require(len(meta['queues'])==1,'unexpected queue topology')
    memory=meta['memory']
    counts=Counter()
    frames=0
    leases=[]
    pipelines=set()
    for i,(_,_,_,kind,a) in enumerate(rows):
        if kind!='DispatchIndirect' or a['offset']!=12 or sum(
                x[3]=='CopyImageToBuffer' for x in rows[i-49:i])<3:
            continue
        images,_,_=history(rows,i)
        start=next(j for j in range(i-1,i-3000,-1)
                   if rows[j][3]=='ClearDepthStencilImage' and rows[j][4]['image']==images[7])
        require(rows[i][0]-rows[start][0]==i-start,'camera gap')
        ranges=[]
        def read(role,key,off=0,size=FULL):
            mem,base,n=memory[str(key)]
            end=n if size==FULL else off+size
            require(mem and 0<=off<end<=n,('outside allocation',role,key,off,end,n))
            ranges.append((mem,base+off,base+end))
            counts[role]+=1
        scope=-1
        seen=set()
        for seq,_,_,op,b in rows[start:i]:
            if op=='BeginRendering':
                scope+=1
            if not op.startswith('Draw'):
                continue
            seen.add(scope)
            pipelines.add((seq,b['pipeline']))
            fetch=vertex(scope,b)
            if b['vertex'] and not fetch:
                counts['stale bindings ignored']+=1
            for args in fetch:
                read('vertex',*args)
            if 'Indexed' in op:
                idx=b['index']
                width={'VK_INDEX_TYPE_UINT16':2,'VK_INDEX_TYPE_UINT32':4}[idx['indexType']]
                if op=='DrawIndexed':
                    read('index',idx['buffer'],idx['offset']+width*b['firstIndex'],width*b['indexCount'])
                else:
                    require(op=='DrawIndexedIndirect' and b['drawCount']==1,'unexpected indirect draw')
                    read('indirect',b['buffer'],b['offset'],20)
                    read('index tail',idx['buffer'],idx['offset'])
            else:
                require(op=='Draw','unknown draw')
            if b['sets']:
                require('selected' in b,'unresolved descriptor row')
            if 'table' in b.get('selected',{}):
                read('row',*b['selected']['table'])
            for typ,*args in b['descriptors']:
                if typ=='SAMPLER':
                    continue
                require(typ in ('STORAGE_BUFFER','IMAGE','SAMPLED_IMAGE'),typ)
                read(typ,*args)
            if scope in (4,8):
                from copy import deepcopy
                for field,err in [('stride','vertex fetch'),('offset','vertex fetch'),('missing','missing dynamic vertex layout')]:
                    fake=deepcopy(b)
                    if field=='stride':
                        fake['vertex_layout']['pVertexBindingDescriptions'][0]['stride']+=4
                    elif field=='offset':
                        fake['vertex']['pOffsets'][0]+=4
                    else:
                        del fake['vertex_layout']
                    try:
                        vertex(scope,fake)
                    except ValueError as ex:
                        require(str(ex)==err,'unexpected refusal')
                        counts['controls']+=1
                    else:
                        raise ValueError('missed '+field)
        require(seen==set(range(12)),'incomplete scopes')
        leases.extend((frames,*s) for s in spans(ranges))
        frames+=1
    require(frames==12 and counts['controls']==72 and counts['stale bindings ignored'],'capture incomplete')
    with (root/'camera-inputs.txt').open('w') as f:
        for record in leases:
            print(*record,file=f)
    with (root/'camera-draws.txt').open('w') as f:
        for record in sorted(pipelines):
            print(*record,file=f)
    print('PASS',frames,'frames',len(pipelines),'draws',len(leases),'merged ranges',dict(counts))


if __name__=='__main__':
    run(Path(sys.argv[1]))
