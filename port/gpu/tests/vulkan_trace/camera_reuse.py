# SPDX-License-Identifier: GPL-2.0-or-later
"""Check S6 and map later mask bindings in a cave GFXReconstruct export.
Run after boundaries.py. Descriptor bindings are potential uses, not pixel reads.
"""
from collections import defaultdict
from copy import deepcopy
import json
from pathlib import Path
import sys
from handoffs import history
from rows import events, require, resolve


def verify_copy(args, src, dst, memory):
    require(src != dst and (args['srcImage'], args['dstImage']) == (src, dst), 'wrong S6 roles')
    a, left, n = memory[str(src)]
    b, right, m = memory[str(dst)]
    require(n > 0 and m > 0 and (a != b or left+n <= right or right+m <= left), 'overlap')
    require(args['regionCount'] == len(args['pRegions']) == 1, 'unexpected regions')
    region = args['pRegions'][0]
    require(region['extent'] == dict(width=320, height=180, depth=1), 'partial copy')
    for role in ('src','dst'):
        require(args[role+'ImageLayout'] == 'VK_IMAGE_LAYOUT_GENERAL', 'layout')
        require(region[role+'Offset'] == dict(x=0,y=0,z=0), 'offset')
        require(region[role+'Subresource'] == dict(aspectMask='0x00000006', mipLevel=0,
                baseArrayLayer=0, layerCount=1), 'missing depth or stencil')


def guards(args, src, dst, memory):
    damaged = deepcopy(args)
    damaged['pRegions'][0]['dstSubresource']['aspectMask'] = '0x00000002'
    for case in [(args,dst,src,memory), (damaged,src,dst,memory),
                 (args,src,dst,{str(src):memory[str(src)],str(dst):memory[str(src)]})]:
        try:
            verify_copy(*case)
        except ValueError:
            continue
        raise ValueError('missed damaged copy')


def inventory(root):
    with (root/'resolved.jsonl').open() as stream:
        data = list(map(json.loads,stream))
    memory = data.pop()['memory']
    submits, views, _, slots = events(root)
    # Conservatively include every recorded version of every bound set.
    known, images = set(), defaultdict(set)
    for (ds,_,_), changes in slots.items():
        known.add(ds)
        for _, resource in changes:
            if resource.get('imageView'):
                images[ds].add(views[resource['imageView']])
    possible=defaultdict(list)
    for (ds,_,_), changes in slots.items():
        for image in {views[v['imageView']] for _,v in changes if v.get('imageView')}:
            possible[ds,image].append(changes)
    out=[]
    for i,(_,_,_,op,args) in enumerate(data):
        if (op!='DispatchIndirect' or args['offset']!=12 or
                sum(x[3]=='CopyImageToBuffer' for x in data[max(0,i-49):i])<3):
            continue
        r, _, _ = history(data,i)
        src, dst, mask = r[7], r[1], r[6]
        copy = next(j for j in range(i-1,i-601,-1) if data[j][3]=='CopyImage'
                    and data[j][4]['dstImage']==dst)
        verify_copy(data[copy][4],src,dst,memory)
        guards(data[copy][4],src,dst,memory)
        clears = [j for j in range(i,min(i+600,len(data))) if data[j][3]=='ClearColorImage'
                  and data[j][4]['image']==mask]
        require(len(clears)>=2,'missing mask reuse')
        first, end = clears[:2]
        require(data[end][0]-data[i][0]==end-i,'incomplete mask history')
        def uses(span):
            result=dict(draw=0,dispatch=0,set_candidates=0,unknown=0,with_sets=0,targets=0,current=0,ambiguous=0,pipelines=[])
            for _,sub,when,k,a in span:
                if k=='BeginRendering':
                    result['targets'] += int(any(t and t[0]==mask for t in a))
                if not k.startswith(('Draw','Dispatch')):
                    continue
                if ['SAMPLED_IMAGE',mask] in a['descriptors']:
                    result['draw' if k.startswith('Draw') else 'dispatch'] += 1
                sets=a['sets']
                result['with_sets'] += int(bool(sets))
                result['unknown'] += int(any(s not in known for s in sets))
                result['set_candidates'] += int(any(mask in images[s] for s in sets))
                for ds in sets:
                    if mask not in images[ds]:
                        continue
                    if sub not in submits:
                        result['ambiguous']+=1
                        continue
                    try:
                        bindings = [resolve(seq,when,submits[sub][0])[1] for seq in possible[ds,mask]]
                    except ValueError:
                        result['ambiguous']+=1
                        continue
                    if any(views.get(v.get('imageView'))==mask for v in bindings):
                        result['current'] += 1
                        result['pipelines'].append(a['pipeline'])
            return result
        require(not any(x[3].startswith('Copy') and x[4].get('dstImage')==dst for x in data[copy+1:i]),
                'replaced camera copy')
        # Identify the first depth-only scope after the copy independently
        # of program IDs and ensure no mask work slipped into the interval.
        start = next(j for j in range(copy+1, i) if data[j][3]=='BeginRendering')
        require([t[0] for t in data[start][4]]==[src,src], 'unexpected depth destination')
        stop = next(j for j in range(start+1, i) if data[j][3]=='EndRendering')
        draws = [x for x in data[start+1:stop] if x[3].startswith('Draw')]
        require(draws and all(x[3]=='DrawIndexed' for x in draws), 'unknown depth draw mode')
        out.append(dict(anchor=data[i][0],copy=[src,dst],mask=mask,
                        depth_draws=len(draws),depth_pipelines=sorted({x[4]['pipeline'] for x in draws}),
                        before=uses(data[i:first]),reuse=uses(data[first:end])))
    require(len(out)==12,'expected twelve complete camera frames')
    return out


if __name__=='__main__':
    print(json.dumps(inventory(Path(sys.argv[1])),indent=2))
