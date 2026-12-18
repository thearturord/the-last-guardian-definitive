# SPDX-License-Identifier: GPL-2.0-or-later
"""Join the final mapped descriptor rows to an assisted Vulkan capture.
TLG_SCENE_INDEXED_ALL adds shadow and camera draws after the private uploads.
Rows are keyed by actual timeline signal and draw order. Do not mix launches.
"""
import json
import sys
from bisect import bisect_right
from collections import Counter, defaultdict
from pathlib import Path


def require(ok, why):
    if not ok:
        raise ValueError(why)


def parse(line):
    tokens=line.split()
    w,h,colors,indirect,first,count,base,ring,epoch,words=map(int,tokens[1:11])
    fields=[tuple(map(int,x.split(':'))) for x in tokens[11:]]
    require(words>0 and fields and indirect in (0,1), 'unrecognised row')
    all_words=[]
    for field in fields:
        pos,binding,slot=field[:3]
        require(len(field)==3 or (len(field)==5 and binding==1 and field[-1]>0),'invalid field')
        require(binding>=1 and slot>=0 and pos>=0,'invalid slot')
        all_words.extend(range(pos,pos+len(field)-2))
    require(sorted(all_words)==list(range(words)), 'incomplete or overlapping row')
    return int(tokens[0]),(w,h,colors,indirect,first,count),base,ring,epoch,words,fields


def events(root):
    submits,views,sizes={},{},{}
    with (root/'commands.jsonl').open('rb') as stream:
        for line in stream:
            if not any(k in line for k in (b'"vkQueueSubmit',b'"vkCreateImageView"',b'"vkCreateBuffer"')):
                continue
            doc=json.loads(line)
            f=doc['function']
            a=f['args']
            if f['name']=='vkCreateImageView':
                views[a['pView']]=a['pCreateInfo']['image']
            elif f['name']=='vkCreateBuffer':
                sizes[a['pBuffer']]=a['pCreateInfo']['size']
            elif f['name']=='vkQueueSubmit2':
                signals=[(t['semaphore'],t['value']) for s in a.get('pSubmits') or []
                         for t in s.get('pSignalSemaphoreInfos') or [] if t['value']]
                if len(signals)==1:
                    submits[f['sub_index']]=(doc['index'],*signals[0])
    slots=defaultdict(list)
    with (root/'states.jsonl').open('rb') as stream:
        for line in stream:
            if b'"vkUpdateDescriptorSets"' not in line:
                continue
            doc=json.loads(line)
            a=doc['function']['args']
            require(not a['descriptorCopyCount'],'untracked descriptor copy')
            for d in a['pDescriptorWrites']:
                for k,entry in enumerate(d.get('pBufferInfo') or d.get('pImageInfo') or []):
                    key=(d['dstSet'],d['dstBinding'],d['dstArrayElement']+k)
                    slots[key].append((doc['index'],entry))
    return submits,views,sizes,slots


def resolve(history, recording, submit):
    # A rewritten descriptor between recording and release is ambiguous.
    at=bisect_right(history,recording,key=lambda x:x[0])
    require(at>0,'slot not written before recording')
    require(at==len(history) or history[at][0]>submit,'slot changed before submission')
    return history[at-1]


def bind(record, draw, trace):
    submits,views,sizes,slots=trace
    _,sub,when,op,b=draw
    value,sig,base,ring,epoch,words,fields=record
    signal,sem,tick=submits[sub]
    require(value==tick and when<signal,'wrong timeline')
    indirect=op=='DrawIndexedIndirect'
    expected=(int(indirect),b['offset'] if indirect else b['firstIndex'],0 if indirect else b['indexCount'])
    require(sig[3:]==expected and sig[2]==len(b['targets'])-2,'draw signature')
    require(len(b['sets'])==1 and not b['descriptors'],'unexpected descriptor set')
    table=b['sets'][0]
    def lookup(binding,slot):
        return resolve(slots.get((table,binding,slot),[]),when,signal)
    _,host=lookup(0,0)
    require((base+words)*4<=sizes[host['buffer']] and base>=0,'row exceeds host buffer')
    uses=[]
    for field in fields:
        pos,binding,slot=field[:3]
        update,entry=lookup(binding,slot)
        if binding==1:
            key=entry['buffer']
            length=sizes[key]
            if len(field)==5:
                off,size=field[3:]
            else:
                off,size=0,length
            require(entry['offset']==0 and min(length,entry['range'])>=off+size and off>=0 and size>0,
                    ('buffer outside descriptor',key,off,size,length))
            resource=['STORAGE_BUFFER',key,off,size]
        elif binding==2:
            resource=['SAMPLER',entry['sampler']]
        else:
            resource=['IMAGE',views[entry['imageView']]]
        uses.append((binding,slot,update,resource))
    return dict(signal=tick,semaphore=sem,base=base,epoch=epoch,ring=ring,uses=uses,
                table=[host['buffer'],base*4,words*4])


def intervening(draws,i,depth):
    # First frame can include extra uploads. Use the actual leading chunk
    # rather than assuming a fixed number of shadow and camera commands.
    start=next((j for j in range(i-1,max(-1,i-6401),-1)
                if draws[j][3]=='UpdateBuffer' and draws[j][4]['dataSize']==65536),None)
    require(start is not None and draws[i][0]-draws[start][0]==i-start,'incomplete upload interval')
    for d in draws[start:i]:
        _,_,_,kind,b=d
        if kind!='DrawIndexed' or not b['sets']:
            continue
        if len(b['targets'])==2 and b['targets'][0] and b['targets'][0][0]==depth:
            continue
        yield d


def ordinary(draw,trace, *, bindings=32):
    # Separate bindings (32 in the camera, 39 on some forward draws). Indexed::Set packs arrays
    # at a few bindings and is never inferred from this layout.
    submits,views,sizes,slots=trace
    _,sub,when,_,d=draw
    require(len(d['sets'])==1 and not d['descriptors'],'unknown set count')
    table=d['sets'][0]
    if (table,bindings-1,0) not in slots:
        return None
    require({(binding,slot) for key,binding,slot in slots if key==table}
            =={(b,0) for b in range(bindings)},'ordinary descriptor shape')
    signal,sem,tick=submits[sub]
    require(signal>when,'ordinary set not submitted')
    uses=[]
    for b in range(bindings):
        update,x=resolve(slots.get((table,b,0),[]),when,signal)
        if 'buffer' in x:
            k=x['buffer']
            n=x['range'] if x['range']!=2**64-1 else sizes[k]-x['offset']
            require(0<=x['offset']<x['offset']+n<=sizes[k],'ordinary buffer range')
            use=['STORAGE_BUFFER',k,x['offset'],n]
        elif x.get('imageView'):
            require(not x.get('sampler'),'combined descriptor')
            use=['IMAGE',views[x['imageView']]]
        else:
            require(x.get('sampler'),'unsupported descriptor')
            use=['SAMPLER',x['sampler']]
        uses.append((b,0,update,use))
    require(len({u[2] for u in uses})==1,'partial descriptor set rewrite')
    return dict(signal=tick,semaphore=sem,uses=uses,intervening=True,ordinary=True)


def run(root,sidecar,out):
    draws=list(map(json.loads,(root/'active.jsonl').open()))
    meta=draws.pop()
    require(len(meta['queues'])==1,'multiple queues')
    trace=events(root)
    rows=defaultdict(list)
    extra=defaultdict(list)
    for line in sidecar.open():
        if line.startswith('+'):
            extra[int(line.split(None,1)[0])].append(line)
            continue
        rec=parse(line)
        rows[rec[0]].append(rec)
    matched={}
    counts=Counter()
    semaphores=set()
    selected=defaultdict(list)
    additions=defaultdict(list)
    for i,(_,_,_,op,args) in enumerate(draws):
        if op!='DispatchIndirect' or args['offset']!=12:
            continue
        if sum(x[3]=='CopyImageToBuffer' for x in draws[i-49:i])<3:
            continue
        counts['frames']+=1
        depth=next(x[4]['srcImage'] for x in reversed(draws[i-600:i]) if x[3]=='CopyImage')
        if extra:
            for d in intervening(draws,i,depth):
                plain=ordinary(d,trace)
                if plain:
                    require(d[0] not in matched,'duplicate ordinary draw')
                    matched[d[0]]=plain
                    counts['ordinary']+=1
                    semaphores.add(plain['semaphore'])
                else:
                    additions[d[1]].append(d)
        for d in draws[i-3750:i]:
            seq,sub,_,kind,b=d
            if kind not in ('DrawIndexed','DrawIndexedIndirect') or not b['sets']:
                continue
            if kind=='DrawIndexed' and not (len(b['targets'])==2 and b['targets'][0] and b['targets'][0][0]==depth):
                continue
            selected[sub].append(d)
    require(counts['frames']==12,'missing samples')
    for sub,batch in additions.items():
        _,sem,tick=trace[0][sub]
        semaphores.add(sem)
        recs=extra[tick]
        require(len(recs)==len(batch),('extra row count',sub,tick,len(recs),len(batch)))
        for line,d in zip(recs,batch,strict=True):
            require(d[0] not in matched,'duplicated extra command')
            bound=bind(parse(line),d,trace)
            bound['intervening']=True
            matched[d[0]]=bound
            counts['intervening']+=1
            counts.update(x[3][0] for x in bound['uses'])
    for sub,batch in selected.items():
        _,sem,tick=trace[0][sub]
        semaphores.add(sem)
        recs=rows[tick]
        require(len(recs)==len(batch),('row count',sub,tick,len(recs),len(batch)))
        for rec,d in zip(recs,batch,strict=True):
            require(d[0] not in matched,'duplicated command')
            bound=bind(rec,d,trace)
            matched[d[0]]=bound
            counts[d[3]]+=1
            counts.update(x[3][0] for x in bound['uses'])
    require(len(semaphores)==1 and counts['DrawIndexed'] and counts['DrawIndexedIndirect'],'coverage')
    with out.open('w') as stream:
        for d in draws:
            if d[0] in matched:
                b=d[4]
                b['selected']=matched[d[0]]
                b['descriptors']=[x[3] for x in b['selected']['uses']]
                b['sets']=[]
            print(json.dumps(d,separators=(',',':')),file=stream)
        print(json.dumps(meta),file=stream)
    print('PASS selected rows at submit',dict(counts))
    print('OPEN CPU rewrites and reuse before GPU completion')


if __name__=='__main__':
    run(*map(Path,sys.argv[1:]))
