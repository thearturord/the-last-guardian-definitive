# SPDX-License-Identifier: GPL-2.0-or-later
"""Check S6 and map later mask bindings in a cave GFXReconstruct export.
Run after boundaries.py. Descriptor bindings are potential uses, not pixel reads.
"""
from collections import defaultdict
from copy import deepcopy
import json
from pathlib import Path
from handoffs import history
from tables import latest
from camera_roles import pipelines
from rows import bind, events, ordinary, parse, require, resolve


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


def footprint(images, memory):
    """Bound requirements including driver padding, never an allocator peak."""
    ranges = defaultdict(list)
    unique = set(images)
    for image in unique:
        alloc, offset, size = memory[str(image)]
        require(alloc and offset>=0 and size>0, 'unbound camera image')
        ranges[alloc].append((offset,offset+size,image))
    for group in ranges.values():
        group.sort()
        for (_,hi,left),(lo,_,right) in zip(group,group[1:]):
            require(hi<=lo, ('overlapping camera images',left,right))
    return dict(images=len(unique),allocations=len(ranges),
                bytes=sum(end-start for group in ranges.values() for start,end,_ in group))


def entry_loads(data, copy, src):
    """Classify explicit clears between the camera depth clear and S6 only."""
    first = next(i for i in range(copy-1,max(-1,copy-6000),-1)
                 if data[i][3]=='ClearDepthStencilImage' and data[i][4]['image']==src)
    require(data[copy][0]-data[first][0]==copy-first, 'incomplete camera entry interval')
    interval=data[first:copy]
    scopes=[(seq,a) for seq,_,_,op,a in interval if op=='BeginRendering'
            and len(a)==7 and a[5] and a[5][0]==src]
    require(scopes, 'missing camera scope')
    begin, attachments=scopes[0]
    require(all(a==attachments for _,a in scopes),'different G-buffer scopes')
    require(all(t and t[1:]==['LOAD','STORE'] for t in attachments),'camera attachment not preserved')
    names=[t[0] for t in attachments]
    require(names[5:]==[src,src] and len(set(names))==6,'wrong camera roles')
    cleared=[]
    for seq,_,_,op,a in interval:
        if op not in ('ClearDepthStencilImage','ClearColorImage') or a['image'] not in names:
            continue
        depth=op=='ClearDepthStencilImage'
        require(depth==(a['image']==src) and seq<begin and a['rangeCount']==1
                and a['pRanges']==[dict(aspectMask='0x00000006' if depth else '0x00000001',
                    baseMipLevel=0,levelCount=1,baseArrayLayer=0,layerCount=1)], 'wrong clear range')
        if depth:
            require(a['pDepthStencil']==dict(depth=1.0,stencil=128),'unexpected camera depth/stencil')
        else:
            require(a['pColor']['uint32']==[0,0,0,0],'unexpected camera colour clear')
        cleared.append(names.index(a['image']))
    require(cleared==[5,4,2,3], ('unexpected clear order',cleared))
    return dict(colours=names[:5],depth=src,scopes=len(scopes),clears=cleared,preserved=[0,1])


def selection(record, draw, trace, mask):
    """Only slot indices actually present in this draw's argument row."""
    require(record[1][:2] == (320,180), 'wrong camera extent')
    resolved = bind(record, draw, trace)
    return [[binding,slot] for binding,slot,_,value in resolved['uses']
            if value == ['IMAGE',mask]]


def forward_blend(attachments,dynamic):
    require(not any('BLEND_EQUATION' in k or 'BLEND_ENABLE' in k for k in dynamic),
            'dynamic forward blend needs command state')
    require([a['blendEnable'] for a in attachments]==[True]+[False]*5,'forward scene blend')
    first=attachments[0]
    for lane,src,dst in [('Color','SRC_ALPHA','ONE_MINUS_SRC_ALPHA'),('Alpha','ONE','ZERO')]:
        require(first['src'+lane+'BlendFactor']=='VK_BLEND_FACTOR_'+src and
                first['dst'+lane+'BlendFactor']=='VK_BLEND_FACTOR_'+dst and
                first[lane.lower()+'BlendOp']=='VK_BLEND_OP_ADD','unexpected forward blend factors')


def forward_pair(span, forward, order):
    # S6 identifies the second list by storage and indexed ranges. The
    # preceding list can span a release and resume after buffer uploads.
    require(order and order[0]>0 and order[-1]==len(forward)-1, 'forward list boundary')
    split=order[0]
    start=forward[0][0]-span[0][0]-1
    require(start>=0, 'missing forward scope start')
    def scope(count):
        return ['BeginRendering']+['DrawIndexed']*count+['EndRendering']
    end=forward[-1][0]-span[0][0]+2
    group=span[start:end]
    require([d[0] for d in group if d[3]=='DrawIndexed']==[d[0] for d in forward],
            'extra forward draw')
    ops=[d[3] for d in group]
    if ops==scope(split)+scope(len(order)):
        require(len({d[1] for d in group})==1,'unexpected forward release')
    else:
        require(split==15 and ops==scope(11)+['CopyBuffer']*15+scope(4)+scope(len(order)),
                'unrecognised forward scopes')
        before,after=group[0][1],group[-1][1]
        require(before+1==after and [d[1] for d in group]==[before]*13+[after]*(len(group)-13),
                'misplaced forward release')
    for j,event in enumerate(forward):
        s=event[4]['dynamic']
        require(s.get('depth')==(j>=split) and s.get('depthTest') and
                s.get('depthBounds') is False and s.get('depthCompare')=='VK_COMPARE_OP_LESS_OR_EQUAL',
                'unproven forward depth tests')
        for face in ('0x00000001','0x00000002'):
            require(s.get('stencilCompare'+face)=='VK_COMPARE_OP_ALWAYS' and
                    s.get('stencilRef'+face)==0 and s.get('stencilMask'+face)==255 and
                    s.get('stencilCompareMask'+face)==255, 'unproven forward stencil tests')
    return forward[:split]


def forward_upload(span, earlier, memory):
    # Check the transfer feeding the two ordinary descriptor sets. This
    # verifies copy coverage, not the absence of shader or host writes.
    def phys(k,start,n):
        m,base,size=memory[str(k)]
        require(m and 0<=start<start+n<=size,'forward transfer out of bounds')
        return m,base+start,base+start+n
    require([r['kind'] for r in earlier]==['indexed']*11+['ordinary']*2+['indexed','push'],
            'unexpected leading descriptor layouts')
    first,last=earlier[11:13]
    ranges=[[b for b in r['buffers'] if b[2]==12288] for r in (first,last)]
    require(len(ranges[0])==1 and ranges[0]==ranges[1],'unmatched forward ranges')
    key,off,size=ranges[0][0]
    target=phys(key,off-20,size+20)
    writes=[]
    for seq,sub,_,op,a in span:
        if seq>=last['event']:
            break
        if op=='CopyBuffer':
            for reg in a['pRegions']:
                dest=phys(a['dstBuffer'],reg['dstOffset'],reg['size'])
                writes.append((seq,dest,(sub,a['srcBuffer'],reg['srcOffset'])))
        elif op in ('UpdateBuffer','FillBuffer'):
            n=a['dataSize'] if op=='UpdateBuffer' else a['size']
            if n==2**64-1:
                n=memory[str(a['dstBuffer'])][2]-a['dstOffset']
            writes.append((seq,phys(a['dstBuffer'],a['dstOffset'],n),None))
    seq,source=latest(writes,target,last['event'])
    require(source and seq<first['event'] and source[0]==first['submit']==last['submit'],
            'late or missing forward upload')
    phys(source[1],source[2],size+20)
    return dict(copy=seq,source=source[1:],destination=ranges[0][0],split=earlier[0]['submit']!=source[0])


def forward_resources(draws,roles,trace,extra,unique,writes=True):
    # Resolve only the descriptors each draw selects.
    a,early,b,c,d,scene,mask,depth,velocity,overlay=roles
    targets=[scene,a,b,c,d,velocity,early,early]
    result=[]
    for event in draws:
        seq,sub,_,op,args=event
        require(op=='DrawIndexed' and args['instanceCount']==1, 'unknown forward draw')
        require(args['targets']==[[k,'LOAD','STORE'] for k in targets], 'unexpected forward targets')
        dyn=args['dynamic']
        require(dyn['depth']==writes and dyn['stencil'] and dyn['color']==[15]*6 and
                all(dyn['stencilOp'+face]==['KEEP']*3 for face in ('0x00000001','0x00000002')),
                'unrecognised forward depth/stencil or colour lanes')
        key=(trace[0][sub][2],(320,180,6,0,args['firstIndex'],args['indexCount']))
        rows=extra.get(key,())
        if rows or writes:
            require(len(rows)==1 and key not in unique, ('ambiguous forward row',key))
            unique.add(key)
            values=[u[3] for u in bind(rows[0],event,trace)['uses']]
            kind='indexed'
        elif args['sets']:
            bound=ordinary(event,trace,bindings=39)
            require(bound is not None,'missing indexed or ordinary forward row')
            values=[u[3] for u in bound['uses']]
            kind='ordinary'
        else:
            values=args['descriptors']
            require([v[0] for v in values]==['STORAGE_BUFFER']*3+['SAMPLED_IMAGE']*2+
                    ['STORAGE_BUFFER']*6, 'unrecognized forward push descriptors')
            values=[list(v) for v in values]
            for v in values:
                if v[0]=='STORAGE_BUFFER':
                    n=trace[2][v[1]]
                    if v[3]==2**64-1:
                        v[3]=n-v[2]
                    require(0<=v[2]<v[2]+v[3]<=n,'forward push range')
            kind='push'
        images=[value[1] for value in values if value[0] in ('IMAGE','SAMPLED_IMAGE')]
        if writes:
            require(mask in images,'forward pass missing its light mask')
        result.append(dict(event=seq,submit=sub,pipeline=args['pipeline'],images=images,kind=kind,
                           mask=mask in images,depth=depth in images,
                           buffers=[value[1:] for value in values
                                    if value[0]=='STORAGE_BUFFER']))
    return result


def inventory(root, sidecar=None, *, pair=False):
    require(not pair or sidecar is not None, 'paired scopes need indexed rows')
    with (root/'resolved.jsonl').open() as stream:
        data = list(map(json.loads,stream))
    memory = data.pop()['memory']
    trace = events(root)
    submits, views, _, slots = trace
    extra = defaultdict(list)
    if sidecar:
        with sidecar.open() as stream:
            for line in stream:
                if line.startswith('+'):
                    record=parse(line)
                    extra[record[0],record[1]].append(record)
    unique = set()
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
        def uses(span, indexed=False):
            result=dict(draw=0,dispatch=0,set_candidates=0,unknown=0,with_sets=0,targets=0,current=0,ambiguous=0,pipelines=[])
            if indexed:
                result['selections']=[]
            for event in span:
                seq,sub,when,k,a=event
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
                        if indexed:
                            require(k=='DrawIndexed' and a['instanceCount']==1, 'unexpected mask reader')
                            key=(submits[sub][2],(320,180,len(a['targets'])-2,0,a['firstIndex'],a['indexCount']))
                            matches=extra.get(key,())
                            require(len(matches)==1 and key not in unique, ('ambiguous mask row',key))
                            unique.add(key)
                            indices=selection(matches[0],event,trace,mask)
                            result['selections'].append(dict(event=seq,pipeline=a['pipeline'],indices=indices))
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
        # S16 binds six colours plus the early copy as depth and stencil. Keep index
        # storage, base and instance ranges in the key. An equal triangle
        # count by itself does not identify a section.
        def signature(a):
            return tuple(a[k] for k in ('index','firstIndex','indexCount','vertexOffset',
                                         'firstInstance','instanceCount'))
        forward=[x for x in data[i:first] if x[3]=='DrawIndexed' and
                 len(x[4]['targets'])==8 and [t[0] for t in x[4]['targets'][-2:]]==[dst,dst]]
        original=[signature(x[4]) for x in draws]
        matches=[[j for j,b in enumerate(forward) if signature(b[4])==sig] for sig in original]
        require(all(len(row)==1 for row in matches), 'missing or ambiguous S16 reader')
        order=[row[0] for row in matches]
        require(order==list(range(order[0],order[0]+len(draws))), 'S16 reader order changed')
        shading=forward_resources([forward[j] for j in order],r,trace,extra,unique) if sidecar else None
        earlier=upload=None
        if pair:
            leading=forward_pair(data[i:first],forward,order)
            earlier=forward_resources(leading,r,trace,extra,unique,writes=False)
            upload=forward_upload(data[copy:first],earlier,memory)
        reuse=uses(data[first:end],sidecar is not None)
        if sidecar:
            require(reuse['unknown']==reuse['ambiguous']==0 and
                    len(reuse['selections'])==reuse['current']==3,'incomplete mask reader history')
        out.append(dict(entry=entry_loads(data,copy,src),forward_indices=order,
                        storage=footprint(r,memory),images=r,shading=shading,earlier=earlier,upload=upload,anchor=data[i][0],copy=[src,dst],mask=mask,
                        depth_draws=len(draws),depth_pipelines=sorted({x[4]['pipeline'] for x in draws}),
                        before=uses(data[i:first]),reuse=reuse))
    require(len(out)==12,'expected twelve complete camera frames')
    # Both velocity images recur. Keep their two allocations live across scene
    # updates and distinguish one handle changing role from two aliased handles.
    all_images={image for row in out for image in row['images']}
    if sidecar:
        wanted={s['pipeline'] for frame in out for s in frame['shading']}
        pipelines(root/'states.jsonl',wanted,check_blend=forward_blend,tests=pair)
        if pair:
            opaque={s['pipeline'] for frame in out for s in frame['earlier']}
            blend=pipelines(root/'states.jsonl',opaque,tests=True)
            require(all(b==(False,)*6 for b in blend.values()), 'earlier forward blend')
    combined=footprint(all_images,memory)
    for row in out:
        row['all_frames_storage']=combined
    return out


if __name__=='__main__':
    import argparse
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('root',type=Path)
    parser.add_argument('sidecar',nargs='?',type=Path)
    parser.add_argument('--forward-pair',action='store_true')
    args=parser.parse_args()
    print(json.dumps(inventory(args.root,args.sidecar,pair=args.forward_pair),indent=2))
