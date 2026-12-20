# SPDX-License-Identifier: GPL-2.0-or-later
"""Check original Vulkan bindings independently against light4 dispatch records.
This is a scoped witness, not a proof of native submission or memory lifetime.
Run after reference.py and submitted.py, on the same cave recording.
"""
from collections import Counter, defaultdict
from pathlib import Path
import json
import sys


def require(cond, detail):
    if not cond:
        raise ValueError(detail)


def attachments(draw):
    return [t[0] if t else 0 for t in draw['targets']]


def check(root, trace, states, output):
    leases=set()
    rows = list(map(json.loads, trace.open()))
    meta = rows.pop()
    require(len(meta['queues']) == 1, 'no total queue order')
    memory = {int(k): v for k,v in meta['memory'].items()}
    captures = defaultdict(list)
    for d in map(json.loads,(root/'dispatches.jsonl').open()):
        if 'whole' in d:
            captures[d['whole']['frame']].append(d)
    geom = {d['n']:d['snapshots']['after'] for d in map(json.loads,(root/'frames.jsonl').open())
            if 'snapshots' in d}
    frames = json.loads((root/'dataset.json').read_text())['whole_frames']
    anchors = [i for i,(_,_,_,op,b) in enumerate(rows)
               if op == 'DispatchIndirect' and b['offset'] == 12 and
               sum(x[3]=='CopyImageToBuffer' for x in rows[i-49:i]) >= 3]
    require(len(anchors) == len(frames) == len(captures) == 12, 'frame pairing')
    counts, ids, origins, descriptors = Counter(), {}, {}, defaultdict(set)
    for line in states.open():
        if '"name":"vkUpdateDescriptorSets"' not in line:
            continue
        a = json.loads(line)['function']['args']
        require(not a['descriptorCopyCount'], 'untracked descriptor copy')
        for w in a['pDescriptorWrites']:
            descriptors[w['dstSet']].add(w['descriptorType'])
    def span(key, offset=0, size=None):
        mem,start,length = memory[key]
        if size is None or size == (1<<64)-1:
            size = length - offset
        require(offset >= 0 and size > 0 and offset+size <= length, ('range',key,offset,size,length))
        return mem,start+offset,start+offset+size

    def verify(f,i):
        ds = captures[f]
        require([d['program'][-8:] for d in ds] ==
                '9c667237 d3bcee20 63375a84 c7bc26c4 f3d1253d 775d0654 572b61b9 1930bb5e'.split(), 'order')
        commands = [x for x in rows[i-120:i+450] if x[3].startswith('Dispatch')]
        k = commands.index(rows[i])
        extra = [x for x in commands[k+4:] if [z[3] for z in x[4]['descriptors']
                 if z[0]=='STORAGE_BUFFER']==[480,4416,32]]
        require(k>=3 and len(extra)==1, 'ambiguous dispatch')
        selected = commands[k-3:k+4]+extra
        refs = set()
        bound = set()
        fog_constants = set()
        for step,(d,(seq,_,_,op,b)) in enumerate(zip(ds,selected,strict=True)):
            require(not b['sets'], 'unmodelled compute set')
            bb = [x for x in b['descriptors'] if x[0]=='STORAGE_BUFFER']
            images = [x for x in b['descriptors'] if 'IMAGE' in x[0]]
            require(len(bb)+len(images)==len(b['descriptors']), 'unexpected descriptor')
            for (addr,size,*_),(_,key,off,n) in zip(d['bindings'],bb,strict=True):
                require(size==n, ('buffer length',f,step,size,n))
                if step==7 and n==32:
                    fog_constants.add(span(key,off,n))
                else:
                    bound.add(span(key,off,n))
                leases.add((f,*span(key,off,n)))
                refs.add(key)
                if addr and step<6:
                    require(origins.setdefault(key,addr-off)==addr-off, ('buffer remap',key))
                counts['buffer ranges']+=1
            for src,(kind,key) in zip(d['whole']['images'],images,strict=True):
                require(ids.setdefault(src['texture'],key)==key, ('image changed',f,step))
                require(not src['written'] or kind=='STORAGE_IMAGE','write to sampled image')
                bound.add(span(key))
                leases.add((f,*span(key)))
                refs.add(key)
                counts['images']+=1
            if step in (3,4):
                require(op=='DispatchIndirect' and b['offset']==(12 if step==3 else 0)
                        and b['buffer']==selected[0][4]['descriptors'][0][1], 'indirect args')
                bound.add(span(b['buffer'],b['offset'],12))
                leases.add((f,*span(b['buffer'],b['offset'],12)))
                counts['indirect ranges']+=1
            else:
                require(op=='Dispatch', 'unexpected indirect dispatch')
            counts['dispatches']+=1

        # Between the tile clear and final deferred dispatch allow copies
        # only outside active ranges. Fog constants can be uploaded here.
        window = rows[i-120:i+160]
        section = window[window.index(selected[0]):window.index(selected[5])+1]
        require(section[-1][0]-section[0][0]+1==len(section),'incomplete range')
        require([x for x in section if x[3].startswith('Dispatch')]==selected[:6],'extra dispatch')
        for _,_,_,op,b in section:
            if op.startswith('Dispatch'):
                continue
            require(op in ('CopyImageToBuffer','CopyBuffer'),'unexpected intervening work')
            # A ring can have disjoint copy and shader ranges. Check every
            # copy region against all bindings. Keep the whole destination
            # for images, whose buffer footprint depends on format and pitch.
            require(b['regionCount']==len(b['pRegions']) and b['regionCount']>0,'unresolved region')
            dests=([span(b['dstBuffer'],r['dstOffset'],r['size']) for r in b['pRegions']]
                   if op=='CopyBuffer' else [span(b['dstBuffer'])])
            for mem,lo,hi in dests:
                for m,l,h in bound:
                    require(m!=mem or l>=hi or lo>=h,('readback overwrites input',f,op,b['dstBuffer'],(mem,lo,hi),(m,l,h)))
                for m,l,h in fog_constants:
                    if m==mem and l<hi and lo<h:
                        require(op=='CopyBuffer' and lo<=l and h<=hi,'partial fog upload')
                        counts['later fog constant producers']+=1
            if b['dstBuffer'] in refs:
                counts['same-buffer transfers outside deferred inputs']+=1
            counts['intervening copies']+=1
        # The two lists have to refer to the same images even as the depth pair swaps.
        surface0,early,surface1,surface2,surface3,colour,mask = [
            ids[t['texture']] for t in ds[3]['whole']['images']]
        depth = ids[ds[1]['whole']['images'][-1]['texture']]
        require(depth!=early,'depth version collapsed')
        def latest(op, pred):
            for j in range(i-1,max(-1,i-3900),-1):
                if rows[j][3]==op and pred(rows[j][4]):
                    return j
            raise ValueError(('missing producer',op))
        copy = latest('CopyImage',lambda b:b['srcImage']==depth and b['dstImage']==early)
        clear = latest('ClearColorImage',lambda b:b['image']==mask)
        require(copy<clear and rows[i][0]-rows[copy][0]==i-copy,'missing boundary commands')
        draws = [(j,rows[j][4]) for j in range(copy+1,i) if rows[j][3].startswith('Draw')]
        first = [b for j,b in draws if j<clear]
        require(first and all(attachments(b)==[depth,depth] for b in first),'depth-only import')
        counts['post-copy depth draws']+=len(first)
        after = [b for j,b in draws if j>clear]
        require(len(after)>=7,'missing mask or overlay')
        shadows=set()
        for c,b in enumerate(after[:4]):
            require(attachments(b)==([mask] if c%2 else [])+[depth,depth], 'mask target')
            dyn=b['dynamic']
            require(not dyn['depth'] and dyn['stencil'], 'mask depth/stencil')
            require((b['vertexCount'],b['firstVertex'],b['instanceCount'])==
                    ((4,0,1) if c%2 else (36,18*c,1)), 'mask vertex selection')
            block,clip=[z for z in b['descriptors'] if z[0]=='STORAGE_BUFFER']
            require(block[3]==(80 if c%2 else 688) and clip[3]==(1<<64)-1,'mask constants')
            if c%2==0:
                require(block==selected[3][4]['descriptors'][1], 'different mask camera')
            for z in (block,clip):
                refs.add(z[1])
                leases.add((f,*span(*z[1:])))
            for s in b['sets']:
                require(descriptors[s]=={'VK_DESCRIPTOR_TYPE_STORAGE_BUFFER','VK_DESCRIPTOR_TYPE_SAMPLER','VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE'},'unexpected mask set')
            for buf,off in zip(b['vertex']['pBuffers'],b['vertex']['pOffsets'],strict=True):
                # Conservative, includes padding and the sibling volume.
                leases.add((f,*span(buf,off)))
                refs.add(buf)
            if c%2:
                require(dyn['color']==[1 if c==1 else 2], 'mask channel')
                d,shadow=[z[1] for z in b['descriptors'] if z[0]=='SAMPLED_IMAGE']
                require(d==depth and shadow!=depth and shadow not in shadows, 'shadow or depth')
                shadows.add(shadow)
                leases.add((f,*span(shadow)))
                refs.add(shadow)
                start=latest('BeginRendering',lambda at:at[-2] and at[-2][0]==shadow)
                require(start<copy and rows[i][0]-rows[start][0]==i-start, 'wrong shadow frame')
                counts['shadow reads']+=1
            counts['mask draws']+=1
        writers=[b for b in after[4:] if colour in attachments(b)]
        require(len(writers)==1 and attachments(writers[0])[:2]==[colour,surface0]
                and writers[0]['dynamic']['color'][:2]==[15,15], 'scene colour import')
        require(attachments(after[-1])[:2]==[surface2,surface3] and
                after[-1]['dynamic']['color'][:2]==[15,1], 'later material writes')
        raw=geom[frames[f]['n']]
        same=[raw[j]['piece']==ds[3]['whole']['images'][p]['before'] for j,p in enumerate((0,2,3,4))]
        # Surfaces 2/3 are imports even if a later draw leaves the same bytes.
        # Its target, order and colour masks were verified above.
        require(same[:2]==[True,True], ('material handoff',f,same))
        for j in (2,3):
            require(raw[j]['piece'] and ds[3]['whole']['images'][j+1]['before'],'missing later import')
            counts[f'surface {j} unchanged after later draw']+=int(same[j])
        # Count conservative overlaps of bound allocation ranges. No lifetimes inferred.
        for key in refs:
            mem,lo,hi=span(key)
            for other in refs:
                if other>=key:
                    continue
                m,l,h=span(other)
                if m==mem and l<hi and lo<h:
                    raise ValueError(('overlapping allocation',key,other))
                counts['allocation pairs']+=1
        counts['frames']+=1
    for f,i in enumerate(anchors):
        verify(f,i)
    # Negative controls alter only the submitted side. Reuse the already
    # established pointer translations. Refusal must name the planted fault.
    verdict=dict(counts)
    i=anchors[0]
    def spoil(container,key,value,reason):
        old=container[key]
        container[key]=value
        try:
            verify(0,i)
        except ValueError as e:
            require(reason in str(e), ('wrong refusal',reason,str(e)))
        else:
            raise ValueError(('undetected',reason))
        finally:
            container[key]=old
    b=rows[i][4]
    copy=next(x for x in rows[i-32:i+32] if x[3]=='CopyBuffer' and x[0]>rows[i][0])
    spoil(copy,4,dict(srcBuffer=copy[4]['srcBuffer'],dstBuffer=b['buffer'],
                       regionCount=1,pRegions=[dict(dstOffset=b['offset'],size=1)]),
          'readback overwrites input')
    spoil(b,'offset',0,'indirect args')
    spoil(b['descriptors'][0],3,1,'buffer length')
    target=next(z[1] for z in b['descriptors'] if z[0]=='STORAGE_IMAGE')
    mask=next(x[4] for x in reversed(rows[:i]) if x[3]=='ClearColorImage')['image']
    spoof=list(memory[target])
    spoof[2]=memory[mask][2]
    spoil(memory,mask,spoof,'overlapping allocation')
    draw=next(x[4] for x in reversed(rows[:i]) if x[3]=='Draw' and mask in attachments(x[4]))
    spoil(draw['dynamic'],'color',[1],'mask channel')
    lit=[x[4] for x in rows[i-100:i] if x[3]=='Draw' and mask in attachments(x[4])]
    first,second=([z for z in x['descriptors'] if z[0]=='SAMPLED_IMAGE'][1] for x in lit)
    spoil(second,1,first[1],'shadow or depth')
    overlay=next(x[4] for x in reversed(rows[:i]) if x[3]=='Draw' and target in attachments(x[4]))
    spoil(overlay['dynamic'],'color',[0,0,0],'scene colour import')
    with output.open('w') as stream:
        for record in sorted(leases):
            print(*record,file=stream)
    print('PASS seven deliberate command and allocation faults rejected')
    print('PASS scoped Vulkan boundaries',verdict)
    print('OPEN bindless indices, host writes, resource lifetime, shader access within storage buffers and unobserved frames')


if __name__=='__main__':
    check(*map(Path,sys.argv[1:]))
