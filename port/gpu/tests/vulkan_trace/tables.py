# SPDX-License-Identifier: GPL-2.0-or-later
"""Locate copies into the actual cave table bindings. Run after boundaries.py.
These are Vulkan transfer edges only. A copy need not be the final writer.
"""
from pathlib import Path
import sys
import json
from image_alias import exclude_images
from rows import require


def latest(writes,read,at):
    m,lo,hi=read
    for when,(mem,start,end),source in reversed(writes):
        if when>=at or m!=mem or lo>=end or start>=hi:
            continue
        if source is None:
            # One producer emits consecutive vkCmdUpdateBuffer chunks in
            # ascending byte order. Reject a gap, overlap or mixed producer.
            expected=hi
            last=when+1
            for j,(alias,a,b),src in reversed(writes):
                if j>when:
                    continue
                require(j==last-1 and src is None and alias==m and b==expected
                        and a>=lo and b-a==min(65536,hi-a) and (a-lo)%65536==0,
                        'incomplete private upload')
                if a==lo:
                    return when,None
                expected,last=a,j
            raise ValueError('missing private upload prefix')
        require((start,end)==(lo,hi),'partial table copy')
        return when,source
    raise ValueError('missing table copy')


def run(root):
    data=list(map(json.loads,(root/'resolved.jsonl').open()))
    memory=data.pop()['memory']
    def span(k,off,size):
        m,start,n=memory[str(k)]
        require(m and 0<=off<off+size<=n,'out of allocation')
        return m,start+off,start+off+size
    def region(k,off,size):
        # VK_WHOLE_SIZE ends at the buffer boundary, even in a pooled allocation.
        if size==(1<<64)-1:
            size=memory[str(k)][2]-off
        return span(k,off,size)
    def overlaps(a,b):
        return a[0]==b[0] and a[1]<b[2] and b[1]<a[2]
    indexed={j for j,x in enumerate(data) if 'selected' in x[4] and x[4]['selected'].get('intervening')}
    checked=set()
    def check_interval(first,last,target):
        unknown=set()
        for z in range(first+1,last):
            op,args=data[z][3:]
            exclude_images(op,args,memory,target)
            if op=='FillBuffer':
                require(not overlaps(target,region(args['dstBuffer'],args['dstOffset'],args['size'])),'intervening fill')
            elif op=='CopyImageToBuffer':
                require(not overlaps(target,region(args['dstBuffer'],0,(1<<64)-1)),'possible image copy')
            elif op.startswith(('Draw','Dispatch')):
                if args['sets']:
                    unknown.add(z)
                if z in indexed:
                    require(not args['sets'] and args['descriptors'],'incomplete indexed expansion')
                    checked.add(z)
                    if 'table' in args['selected']:
                        require(not overlaps(target,region(*args['selected']['table'])),'row overlaps table')
                for desc in args['descriptors']:
                    if 'BUFFER' in desc[0]:
                        require(desc[0]=='STORAGE_BUFFER' and not overlaps(target,region(*desc[1:])),
                                'intervening shader binding')
            elif op not in ('UpdateBuffer','CopyBuffer','BeginRendering','EndRendering','ClearDepthStencilImage',
                             'ClearColorImage','CopyImage','CopyBufferToImage','BlitImage'):
                raise ValueError('unclassified operation '+op)
        return unknown
    unresolved=set()
    links=[]
    transfers=[]
    payloads=[]
    external=set()
    with (root/'commands.jsonl').open('rb') as stream:
        for line in stream:
            if b'"vkAllocateMemory"' in line and b'"VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO"' in line:
                external.add(json.loads(line)['function']['args']['pMemory'])
    imported=private=0
    frames=0
    for i,(_,_,_,kind,b) in enumerate(data):
        if kind!='DispatchIndirect' or b['offset']!=12 or sum(
                x[3]=='CopyImageToBuffer' for x in data[i-49:i])<3:
            continue
        commands=[j for j in range(max(0,i-120),min(len(data),i+160)) if data[j][3].startswith('Dispatch')]
        dispatch=commands[commands.index(i)-3:commands.index(i)+4]
        require(len(dispatch)==7 and dispatch[3]==i,'dispatch order')
        def buffers(step):
            return [x[1:] for x in data[dispatch[step]][4]['descriptors'] if x[0]=='STORAGE_BUFFER']
        view=buffers(3)[1]
        require(view[2]==688,'view input')
        writes=[]
        for j in range(max(0,i-6399),dispatch[-1]):
            if data[i][0]-data[j][0]!=i-j:
                continue
            if data[j][3]=='UpdateBuffer':
                a=data[j][4]
                writes.append((j,span(a['dstBuffer'],a['dstOffset'],a['dataSize']),None))
            if data[j][3]!='CopyBuffer':
                continue
            args=data[j][4]
            for r in args['pRegions']:
                dest=span(args['dstBuffer'],r['dstOffset'],r['size'])
                writes.append((j,dest,(args['srcBuffer'],r['srcOffset'],r['size'])))
        for step,slot,n in [(2,2,94208),(2,5,16384),(2,7,16384),(4,2,16384),
                            (6,4,1472),(6,5,94208)]:
            k,off,size=buffers(step)[slot]
            require(size==n,'table size')
            when,src=latest(writes,span(k,off,n),dispatch[step])
            if step<6:
                unresolved.update(check_interval(when,dispatch[step],span(k,off,n)))
            if src is None:
                require(step<6,'unexpected fog staging')
                private+=1
                first=when-(n-1)//65536
                chunks=[]
                for j in range(first,when+1):
                    op,a=data[j][3:]
                    require(op=='UpdateBuffer' and a['dstBuffer']==k and
                            a['dstOffset']==off+65536*(j-first) and
                            len(a['pData'])==a['dataSize'],'invalid inline payload')
                    chunks.append(bytes(a['pData']))
                require(sum(map(len,chunks))==n,'inline byte coverage')
                payloads.append(b''.join(chunks))
            elif step==6:
                require(src[0]==view[0],'expected view ring source')
            else:
                require(span(*src)[0] in external and src[0]!=view[0],'expected external allocation')
                imported+=1
            transfers.append((frames,step,slot,k,off,size))
            if src is not None:
                links.append((frames,*span(*src)))
        frames+=1
    with (root/'table_draws.txt').open('w') as stream:
        require(not indexed or (indexed==checked and not unresolved),'unresolved intervening draws')
        for j in sorted(unresolved|checked):
            require(data[j][3].startswith('Draw'),'unresolved compute binding')
            print(j,data[j][4]['pipeline'],file=stream)
    print('Resolved intervening draws:',len(checked))
    print('Unresolved descriptor sets between table copies and consumers:',len(unresolved))
    require(frames==12,'incomplete sample')
    with (root/'inline.bin').open('wb') as stream:
        for chunk in payloads:
            stream.write(chunk)
    with (root/'transfers.txt').open('w') as stream:
        for record in transfers:
            print(*record,file=stream)
    with (root/'sources.txt').open('w') as stream:
        for record in links:
            print(*record,file=stream)
    require(private in (0,48) and imported+private==48,'mixed upload paths')
    print('PASS',private,'private tables,',len(links),'table copies in',frames,'samples,',imported,'from external memory,',len(links)-imported,'from the view ring')


if __name__=='__main__':
    run(Path(sys.argv[1]))
