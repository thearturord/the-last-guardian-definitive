# SPDX-License-Identifier: GPL-2.0-or-later
"""Bounded skinning lifetime survey from GFXReconstruct, L2.5 / M4.

Run in tlg-dev with the lighting trace index and extracted SPIR-V modules.
This follows potential uses in stream order, including different handles for
one range. A reflected write is a possible clobber, never proof that every
byte was initialized. Sets, mapped inputs and trace edges stay explicit.
"""
from collections import Counter, defaultdict
import json
from pathlib import Path
import re
import sys
import tempfile

from camera_compute import physical
from host_access import allocations
from occlusion_lifetime import accesses, rights, set_references
from row_memory import spans
from rows import require

# work.h counts buffers only, independently checked against the shader below.
WRITES = {'b5a91460':0x30, 'bdcd8c92':0xcc0, '46e97de8':0x30,
          '54e22353':0x30, 'dca25e50':0x60, '06b8f121':0x60, 'a2f5a6cc':0x700}
NORMAL = ('48ff2aab', '9a6cbac7', 'f9a5a832')


def names(root, modules):
    result = {}
    for line in (root/'compute.jsonl').open():
        a = json.loads(line)['function']['args']
        for key, info in zip(a['pPipelines'], a['pCreateInfos'], strict=True):
            path = modules / ('sh%d' % info['stage']['module'])
            if path.is_file():
                ids = {f'{int(s,16):08x}' for s in re.findall(rb'0x([0-9a-fA-F]{1,16})\x00', path.read_bytes())}
                if len(ids)==1:
                    result[key] = ids.pop()
    return result


def overlap(a,b):
    return a[0]==b[0] and a[1]<b[2] and b[1]<a[2]


class Ranges:
    def __init__(self):
        self.by_page = defaultdict(set)

    @staticmethod
    def pages(span):
        m,lo,hi=span
        require(m and 0<=lo<hi,'invalid bounds')
        return ((m,k) for k in range(lo>>16, ((hi-1)>>16)+1))

    def add(self,span):
        for page in self.pages(span):
            self.by_page[page].add(span)

    def hits(self,span):
        return {s for page in self.pages(span) for s in self.by_page.get(page,()) if overlap(span,s)}


def implicit(row,memory):
    op,d=row[3:]
    if not op.startswith(('Draw','Dispatch')):
        return
    def tail(handle,off):
        return physical(memory, ('STORAGE_BUFFER',handle,off,2**64-1))
    selected=d.get('selected',{})
    if 'table' in selected:
        yield physical(memory, ('STORAGE_BUFFER',*selected['table']))
    v=d.get('vertex')
    if v:
        for buf,off in zip(v['pBuffers'],v['pOffsets'],strict=True):
            if buf:
                yield tail(buf,off)
    idx=d.get('index')
    if idx:
        yield tail(idx['buffer'],idx['offset'])
    if op.endswith('Indirect'):
        yield tail(d['buffer'],d['offset'])


def writes(ds,bits):
    require(len(ds)==len(bits),'incomplete reflection')
    buffers=[]
    for d,w in zip(ds,bits,strict=True):
        if d[0].endswith('_BUFFER'):
            buffers.append((d,w))
        else:
            require(not w,'unplanned image write')
    return buffers,sum(1<<n for n,(_,w) in enumerate(buffers) if w)


def follow(rows, events, start):
    """Return possible consumers up to and including the first potential
    overwrite. Do not follow a value across a missing command interval."""
    readers=set()
    for i,(write,reader,partial) in events.items():
        if i<=start:
            continue
        if rows[i][0]-rows[start][0]!=i-start:
            return readers, None, 'gap'
        if reader:
            op=rows[i][3]
            readers.add('draw' if op.startswith('Draw') else
                        'compute' if op.startswith('Dispatch') else 'transfer')
        if write:
            return readers, i, 'overlap' if partial else 'exact'
    return readers, None, 'end'


def normal_triplet(rows, i, programs, may_write, memory):
    """Verify the two versions of the mesh and the shared scratch dependency.
    The middle dispatch reads the mesh's index count, not the size of the
    shared index allocation. Its X count needs the published node separately.
    """
    require(i>=2 and rows[i][0]-rows[i-2][0]==2,'normal chain gap')
    buffers=[]
    for j,key,length,bits in zip(range(i-2,i+1),NORMAL,(1,4,3),(1,8,2),strict=True):
        _,_,_,op,d=rows[j]
        require(op=='Dispatch' and programs.get(d['pipeline'])==key,'normal order')
        require(not d['sets'] and j in may_write,'unknown normal binding')
        ds,mask=writes(d['descriptors'],may_write[j])
        require(len(ds)==length==len(d['descriptors']) and mask==bits,'normal write mask')
        buffers.append([physical(memory,b) for b,_ in ds])
        require(d['groupCountX'] and d['groupCountY']==d['groupCountZ']==1,'normal dispatch')
    clear,calc,norm=buffers
    require(clear[0]==calc[3]==norm[0],'normal scratch changes')
    require(calc[2]==norm[1] and not overlap(norm[0],norm[1]),'normal mesh or alias')
    size=norm[1][2]-norm[1][1]
    require(size%32==0 and rows[i-2][4]['groupCountX']==rows[i][4]['groupCountX']==
            (size//32+63)//64,'normal vertex grid')
    return norm[1],clear[0]


def survey(root,modules,tmp):
    rows=list(map(json.loads,(root/'resolved.jsonl').open()))
    meta=rows.pop()
    memory=meta['memory']
    require(len(meta['queues'])==1,'need queue dependencies')
    programs=names(root,modules)
    may_write=rights(root,modules,rows,tmp/'rights.json')
    sizes,host,_=allocations(root/'mappings.jsonl')
    targets=Ranges()
    by_output=defaultdict(list)
    counts=Counter()
    unknown=Counter()
    mapped=Counter()
    aliases=Counter()
    unnamed=Counter()
    normal_rows={}
    normal_counts=Counter()
    for i,(_,_,_,op,d) in enumerate(rows):
        if op!='Dispatch':
            continue
        name=programs.get(d['pipeline'])
        if not name:
            unnamed[d['pipeline']]+=1
        if name in NORMAL:
            normal_counts[name]+=1
        if name==NORMAL[2]:
            normal_rows[i]=normal_triplet(rows,i,programs,may_write,memory)
        if name=='2222f99c':
            unknown[name]+=1
        if name not in WRITES:
            continue
        require(i in may_write,'missing shader rights')
        ds,mask=writes(d['descriptors'],may_write[i])
        require(mask==WRITES[name],('unexpected write mask',name,hex(mask)))
        counts[name]+=1
        inputs=[physical(memory,b) for b,w in ds if not w]
        for j,(b,w) in enumerate(ds):
            span=physical(memory,b)
            require(span[0] in sizes and span[2]<=sizes[span[0]],'outside memory')
            if span[0] in host:
                mapped[f'{name}/{j}']+=1
            if not w:
                continue
            if any(overlap(s,span) for s in inputs):
                aliases[f'{name}/{j}']+=1
            by_output[span].append((i,name,j,b[1]))
            targets.add(span)
    require(counts.keys()==WRITES.keys(),('program coverage',counts))
    require(normal_rows and all(normal_counts[k]==len(normal_rows) for k in NORMAL),
            ('incomplete normal chain',normal_counts))
    # A separate list per physical range. Track all readers even when they
    # are part of another dispatch, including a read/write at the boundary.
    events=defaultdict(dict)
    for i,row in enumerate(rows):
        def touch(span,w,read):
            for hit in targets.hits(span):
                a=events[hit].setdefault(i,[False,False,False])
                a[0] |= w
                a[1] |= read
                a[2] |= w and span!=hit
        for m,a,b,w,r in accesses(memory,row,may_write.get(i)):
            touch((m,a,b),w,r)
        for span in implicit(row,memory):
            touch(span,False,True)
    result=Counter()
    gaps=Counter()
    linked=Counter()
    linked_normals=set()
    next_uses=Counter()
    cases=[]
    for span,producers in by_output.items():
        events_here=events[span]
        require(all(events_here[i][0] for i,*_ in producers),'unseen producer')
        if span[0] in host:
            result['host_exposed_ranges']+=1
        if len({v[-1] for v in producers})>1:
            result['several_output_handles']+=1
        at={v[0] for v in producers}
        for start,name,slot,handle in producers:
            read,stop,bound=follow(rows,events_here,start)
            if stop is None:
                result['unbounded_end']+=1
                if bound=='gap':
                    result['gap_before_overwrite']+=1
            elif bound=='overlap':
                result['overlapping_writer']+=1
            elif stop in at:
                result['same_output']+=1
                gaps[rows[stop][1]-rows[start][1]]+=1
            else:
                result['other_writer']+=1
                seq,sub,_,op,d=rows[stop]
                writer=op
                if op.startswith('Dispatch') and stop in may_write:
                    ds=d['descriptors']
                    slots=[str(j) for j,(b,w) in enumerate(zip(ds,may_write[stop],strict=True))
                           if w and physical(memory,b)==span]
                    writer=programs.get(d['pipeline'],'unknown')+'/'+','.join(slots)
                linked[f'{name}/{slot} -> {writer}']+=1
                if stop in normal_rows:
                    require(normal_rows[stop][0]==span and start<stop-2 and stop not in linked_normals,
                            'wrong or duplicate skin to normal handoff')
                    linked_normals.add(stop)
                if sub==rows[start][1]:
                    next_uses['same_submit']+=1
                consumers,_,boundary=follow(rows,events_here,stop)
                next_uses[boundary]+=1
                next_uses.update(consumers)
                if len(cases)<8:
                    cases.append([name,slot,rows[start][0],seq,writer])
            for k in read:
                result[k+'_binding']+=1
    refs,updates=set_references(root,memory,[('out',s) for s in spans(by_output)],tmp/'views.json')
    uses=Counter(r[3] for r in rows if isinstance(r[4],dict) and any(k in refs for k in r[4].get('sets',[])))
    return dict(rows=len(rows),dispatches=counts,other_variant=unknown,
                unidentified_dispatches=unnamed,followup_writers=linked,after_followup=next_uses,
                normal_triplets=len(normal_rows),normal_scratch_ranges=len({s for _,s in normal_rows.values()}),
                normal_handoffs=len(linked_normals),
                output_ranges=len(by_output),output_bindings=sum(map(len,by_output.values())),
                mapped=mapped,in_place=aliases,uses=result,submission_distances=gaps,
                set_updates=updates,possible_set_users=uses,examples=cases)


def controls():
    index=Ranges()
    mem={'1':(5,65524,32),'2':(5,65553,64),'3':(6,65553,64)}
    a=physical(mem,('STORAGE_BUFFER',1,0,32))
    index.add(a)
    for handle,n,hit in [(2,0,True),(2,2,True),(2,3,False),(3,0,False)]:
        check=physical(mem,('STORAGE_BUFFER',handle,n,1))
        require((a in index.hits(check))==hit,'overlap control')
    ds=[('STORAGE_BUFFER',1,0,32),('SAMPLED_IMAGE',4),('STORAGE_BUFFER',2,0,32)]
    require(writes(ds,[0,0,1])[1]==2 and writes(ds,[1,0,1])[1]==3,'mask control')
    for bad in ([0,1,1],[0,0]):
        try:
            writes(ds,bad)
        except ValueError:
            continue
        raise ValueError('bad reflection accepted')
    rows=[(10,0,0,'Dispatch'),(11,0,0,'Draw'),(12,1,0,'Dispatch'),(15,1,0,'Draw')]
    events={1:(False,True,False),2:(True,True,True),3:(True,True,False)}
    require(follow(rows,events,0)==({'draw','compute'},2,'overlap'),'partial at boundary')
    require(follow(rows,events,2)==(set(),None,'gap'),'crossed missing commands')
    require(follow(rows,events,3)==(set(),None,'end'),'end of capture')
    events[2]=(True,False,False)
    require(follow(rows,events,0)==({'draw'},2,'exact'),'write-only consumer')
    require(list(implicit((0,0,0,'Draw',dict(selected={'table':[1,1,3]})),mem))==
            [(5,65525,65528)],'missing row table')
    memory={str(k):(k,0,4096) for k in range(1,7)}
    batch=[(j,0,0,'Dispatch',dict(pipeline=j,sets=[],groupCountX=(2,7,2)[j],groupCountY=1,
                                groupCountZ=1,descriptors=[('STORAGE_BUFFER',k,0,4096) for k in ds]))
           for j,ds in enumerate(((1,),(2,3,4,1),(1,4,5)))]
    flags={0:[1],1:[0,0,0,1],2:[0,1,0]}
    def check():
        return normal_triplet(batch,2,dict(enumerate(NORMAL)),flags,memory)
    require(check()==((4,0,4096),(1,0,4096)),'normal control')
    for key,bad in [('4',(1,0,4096)),('1',(1,0,1024))]:
        old=memory[key]
        memory[key]=bad
        try:
            check()
        except ValueError:
            pass
        else:
            raise ValueError('bad normal range accepted')
        memory[key]=old


if __name__=='__main__':
    controls()
    if sys.argv[1:]!=['--controls']:
        with tempfile.TemporaryDirectory() as tmp:
            print(json.dumps(survey(Path(sys.argv[1]),Path(sys.argv[2]),Path(tmp)),indent=2))
