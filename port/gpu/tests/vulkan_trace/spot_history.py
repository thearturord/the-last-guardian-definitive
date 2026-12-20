# SPDX-License-Identifier: GPL-2.0-or-later
"""Find the device-side producer of the 32 KiB spot table. Check the full
submitted history, including loading and gaps between sampled windows.
Restricted to one queue and the ordinary buffer paths of this capture.
"""
from collections import Counter
import json
from pathlib import Path
import sys
import tempfile
from camera_compute import interface, check
from host_access import allocations
from rows import require
from submitted import extract
from table_shaders import main as graphics_check


def isolated(memory, key, exposed):
    m,lo,n=memory[str(key)]
    require(m and m not in exposed and n>=32768,'mapped spot table')
    for k,(a,x,y) in memory.items():
        require(int(k)==key or a!=m or x+y<=lo or x>=lo+n,'alias over spot table')


def ordered(upload,reads):
    require(len(upload)==1,'missing or extra upload')
    seq,_,_,op,a=upload[0]
    require(op=='CopyBuffer' and len(a['pRegions'])==1 and
            a['pRegions'][0]['dstOffset']==0 and a['pRegions'][0]['size']==32768,'partial upload')
    require(reads and min(reads)>seq,'late producer')


def main(root,modules):
    with (root/'resolved.jsonl').open() as f:
        rows=list(map(json.loads,f))
    meta=rows.pop()
    require(len(meta['queues'])==1,'multiple queues')
    # Both deferred indirect consumers must agree on one full storage binding.
    keys={k for _,_,_,op,b in rows if op=='DispatchIndirect'
          for kind,k,*rest in b['descriptors'] if kind=='STORAGE_BUFFER' and rest==[0,32768]}
    require(len(keys)==1,'ambiguous table')
    key=keys.pop()
    exposed=allocations(root/'mappings.jsonl')[1]
    memory=meta['memory']
    isolated(memory,key,exposed)
    shaders={}
    for line in (root/'compute.jsonl').open():
        a=json.loads(line)['function']['args']
        for k,ci in zip(a['pPipelines'],a['pCreateInfos'],strict=True):
            shaders[k]=ci['stage']['module']
    plans={}
    graphics={}
    reads={}
    upload=[]
    count=Counter()
    def observe(row):
        seq,sub,idx,op,b=row
        if not isinstance(b,dict):
            require(op=='BeginRendering','unclassified operation')
            return
        if b.get('dstBuffer')==key:
            upload.append(row)
        if op=='CopyBuffer' and b['srcBuffer']==key:
            reads[seq]=sub
            count['copy out']+=1
        if not op.startswith(('Dispatch','Draw')):
            return
        if op.startswith('Draw'):
            if b['sets'] or any(d[1]==key for d in b['descriptors']):
                graphics.setdefault(b['pipeline'],seq)
            return
        require(not b['sets'],'unresolved compute set')
        if not any(d[1]==key for d in b['descriptors']):
            return
        p=b['pipeline']
        if p not in plans:
            plans[p]=interface(modules/f'sh{shaders[p]}')
        layout={}
        for w in b['push']:
            slot=w['dstBinding']
            require(not w['dstArrayElement'] and w['descriptorCount']==1 and slot not in layout,
                    'unresolved push')
            layout[slot]=w['descriptorType'].removeprefix('VK_DESCRIPTOR_TYPE_')
            for d in w.get('pBufferInfo') or ():
                if d['buffer']==key:
                    require(plans[p][slot]==('STORAGE_BUFFER',False) and d['offset']==0 and
                            d['range']==32768,'writable or partial spot use')
                    count[p]+=1
                    reads[seq]=sub
        check(layout,plans[p])
        require(seq in reads,'missing shader read')
    with tempfile.TemporaryDirectory() as tmp:
        extract(root/'commands.jsonl',Path(tmp)/'sample',root/'states.jsonl',observe=observe)
        require(plans and graphics,'missing shader evidence')
        ordered(upload,reads)
        print('device import',key,'writer',upload[0],'last read',max(reads),dict(count),flush=True)
        inventory=Path(tmp)/'sets.txt'
        inventory.write_text(''.join(f'{seq} {pipe}\n' for pipe,seq in graphics.items()))
        graphics_check(root,modules,inventory)
    for reason,test in [
            ('missing or extra upload',lambda:ordered(upload*2,reads)),
            ('late producer',lambda:ordered(upload,{upload[0][0]-1:0})),
            ('alias over spot table',lambda:isolated({**memory,'-1':memory[str(key)]},key,exposed))]:
        try:
            test()
        except ValueError as exc:
            require(str(exc)==reason,'unrelated rejection')
        else:
            raise ValueError('bad producer escaped')
    print('PASS device import through all recorded uses, three controls caught. CPU origin and other runs outside scope.')


if __name__=='__main__':
    main(*map(Path,sys.argv[1:]))
