# SPDX-License-Identifier: GPL-2.0-or-later
"""Compare shader interfaces with pushes from the original command buffers.
This checks layout, not semantic identity, nor dynamic execution of a store.
"""
from collections import Counter
import json
from pathlib import Path
import subprocess
import sys
from handoffs import history
from rows import require
from submitted import descriptors
from row_memory import spans


def interface(path):
    text=subprocess.check_output(['spirv-dis','--raw-id',path],text=True)
    bindings,sets,pointers,kinds,variables={},{},{},{},{}
    readonly=set()
    for line in text.splitlines():
        w=line.split()
        if not w:
            continue
        if w[0]=='OpDecorate':
            if w[2]=='Binding':
                bindings[w[1]]=int(w[3])
            if w[2]=='DescriptorSet':
                sets[w[1]]=int(w[3])
            if w[2]=='NonWritable':
                readonly.add(w[1])
        if len(w)<3 or w[1]!='=':
            continue
        name,op=w[0],w[2]
        if op=='OpTypePointer':
            pointers[name]=w[4]
        if op=='OpTypeSampler':
            kinds[name]='SAMPLER'
        if op=='OpTypeImage':
            kinds[name]={'1':'SAMPLED_IMAGE','2':'STORAGE_IMAGE'}[w[8]]
        if op=='OpVariable' and w[4] in ('StorageBuffer','UniformConstant','Uniform'):
            variables[name]=(w[3],w[4])
    result={}
    for var,(ptr,storage) in variables.items():
        require(sets[var]==0,'unknown set')
        b=bindings[var]
        kind=kinds[pointers[ptr]] if storage=='UniformConstant' else {
            'StorageBuffer':'STORAGE_BUFFER','Uniform':'UNIFORM_BUFFER'}[storage]
        # Multiple typed views can share one binding. Any writable view counts.
        old,write=result.get(b,(kind,False))
        require(kind==old,'mixed binding types')
        result[b]=(kind,write or (kind.startswith('STORAGE_') and var not in readonly))
    require(result and set(variables)==set(bindings),'unsupported shader interface')
    return result


def pushes(path,needed,indirect=False):
    views,state={},{}
    with path.open('rb') as f:
        for line in f:
            if not any(k in line for k in (b'vkCreateImageView',b'vkBeginCommandBuffer',
                    b'vkCmdDispatch',b'VK_PIPELINE_BIND_POINT_COMPUTE')):
                continue
            row=json.loads(line)
            name=row['function']['name']
            a=row['function']['args']
            cb=a.get('commandBuffer')
            if name=='vkCreateImageView':
                views[a['pView']]=a['pCreateInfo']['image']
            elif name in ('vkBeginCommandBuffer','vkCmdBindDescriptorSets'):
                state.pop(cb,None)
            elif name=='vkCmdPushDescriptorSetKHR':
                require(a['set']==0,'unknown push set')
                state[cb]=a['pDescriptorWrites']
            elif row['index'] in needed:
                require(name=='vkCmdDispatch' or (indirect and name=='vkCmdDispatchIndirect'),'unexpected operation')
                writes=state[cb]
                layout={}
                for w in writes:
                    key=w['dstBinding']
                    require(w['descriptorCount']==1 and w['dstArrayElement']==0 and key not in layout,
                            'array or repeated push')
                    layout[key]=w['descriptorType'].removeprefix('VK_DESCRIPTOR_TYPE_')
                yield row['index'],layout,descriptors(writes,views),[
                    w['dstBinding'] for w in writes if w['descriptorType']!='VK_DESCRIPTOR_TYPE_SAMPLER']


def physical(memory,d):
    kind,key,*args=d
    mem,start,n=memory[str(key)]
    off,size=args if kind.endswith('_BUFFER') else (0,n)
    if size==2**64-1:
        size=n-off
    require(mem and off>=0 and size>0 and off+size<=n,'outside backing')
    return mem,start+off,start+off+size


def check(layout,contract):
    require(layout=={k:v[0] for k,v in contract.items()},'binding mismatch')


def main(root,modules):
    with (root/'resolved.jsonl').open() as f:
        rows=list(map(json.loads,f))
    memory=rows.pop()['memory']
    facts={}
    frames=0
    for i,(_,_,_,kind,a) in enumerate(rows):
        if kind!='DispatchIndirect' or a['offset']!=12 or sum(
                x[3]=='CopyImageToBuffer' for x in rows[max(0,i-49):i])<3:
            continue
        roles,_,_=history(rows,i)
        start=next(j for j in range(i-1,max(-1,i-3000),-1)
                   if rows[j][3]=='ClearDepthStencilImage' and rows[j][4]['image']==roles[7])
        require(rows[i][0]-rows[start][0]==i-start,'camera gap')
        frames+=1
        for seq,_,idx,op,b in rows[start:i]:
            if op.startswith('Dispatch'):
                require(op=='Dispatch' and not b['sets'] and idx not in facts,'unexpected compute')
                facts[idx]=(frames-1,seq,b)
    require(frames==12 and facts,'incomplete sample')
    shaders={}
    for line in (root/'compute.jsonl').open():
        a=json.loads(line)['function']['args']
        for k,ci in zip(a['pPipelines'],a['pCreateInfos'],strict=True):
            shaders[k]=ci['stage']['module']
    plans={k:interface(modules/f'sh{shaders[k]}') for k in {v['pipeline'] for _,_,v in facts.values()}}
    count=Counter()
    accesses=[]
    tested=set()
    for idx,layout,actual,slots in pushes(root/'commands.jsonl',facts):
        frame,seq,b=facts.pop(idx)
        require(b['descriptors']==actual,'wrong push contents')
        contract=plans[b['pipeline']]
        check(layout,contract)
        if b['pipeline'] not in tested:
            for key in layout:
                spoiled=layout.copy()
                del spoiled[key]
                try:
                    check(spoiled,contract)
                except ValueError:
                    count['omissions caught']+=1
                else:
                    raise ValueError('missing binding escaped')
            tested.add(b['pipeline'])
        for key,d in zip(slots,actual,strict=True):
            require(contract[key][0]==d[0],'wrong descriptor order')
            accesses.append((frame,seq,key,int(contract[key][1]),*physical(memory,d)))
        count['dispatches']+=1
        count['bindings']+=len(layout)
        count['possible writes']+=sum(write for kind,write in contract.values())
    require(not facts,'missing pushes')
    # Keep the original command sequence. Separate possible writes from
    # conservative reads. No shader declaration establishes a complete write.
    with (root/'compute-uses.txt').open('w') as stream:
        for row in sorted(accesses):
            print(*row,file=stream)
    for name in ('inputs','writes'):
        with (root/f'compute-{name}.txt').open('w') as stream:
            for frame in range(frames):
                slices=list(spans((m,a,b) for f,_,_,write,m,a,b in accesses
                                  if f==frame and (write or name=='inputs')))
                require(slices,'empty compute footprint')
                for s in slices:
                    print(frame,*s,file=stream)
                count[name]+=len(slices)
    print('PASS camera compute interfaces',frames,'frames',len(plans),'pipelines',dict(count))


if __name__=='__main__':
    main(*map(Path,sys.argv[1:]))
