# SPDX-License-Identifier: GPL-2.0-or-later
"""Cave-only attachment history from original submissions. Requires boundaries.py.
Check the opaque producers, including preserved loads. Contents and shader reads
are checked separately by the connected replay, not inferred from attachment names.
"""
import json
from pathlib import Path
import sys
from rows import require


def history(data,i):
    a,early,b,c,d,scene,mask=[x[1] for x in data[i][4]['descriptors'] if 'IMAGE' in x[0]]
    dep=next(x[4]['srcImage'] for x in reversed(data[i-600:i]) if x[3]=='CopyImage' and x[4]['dstImage']==early)
    start=next(j for j in range(i-1,i-3000,-1) if data[j][3]=='ClearDepthStencilImage' and data[j][4]['image']==dep)
    require(data[i][0]-data[start][0]==i-start,'incomplete history')
    window=data[start:i]
    targets=[t for *_,op,t in window if op=='BeginRendering']
    require(len(targets)==12,'unrecognised rendering scope')
    velocity=targets[1][4][0]
    overlay=targets[8][0][0]
    roles=[a,early,b,c,d,scene,mask,dep,velocity,overlay]
    require(len(set(roles))==len(roles),'collapsed image identity')
    z=(dep,dep)
    geom=(a,b,c,d,velocity)+z
    # In order: camera, depth copy, additional depth, mask, overlay and later materials.
    expected=[dep,velocity,z,c,d,geom,geom,(dep,early),z,mask,z,(mask,)+z,z,(mask,)+z,
              (overlay,0,0),(scene,a,velocity)+z,z,(c,d)+z]
    seen=[]
    other=set()
    for _,_,_,op,v in window:
        if op=='BeginRendering':
            require(all(t is None or t[1:]==['LOAD','STORE'] for t in v),'lost attachment')
            seen.append(tuple(t[0] if t else 0 for t in v))
        elif op in ('ClearDepthStencilImage','ClearColorImage'):
            seen.append(v['image'])
        elif op=='CopyImage':
            seen.append((v['srcImage'],v['dstImage']))
        elif op.startswith(('Blit','Resolve','CopyBufferToImage')):
            raise ValueError('additional image transfer')
        elif op.startswith('Dispatch'):
            require(not v['sets'],'unknown dispatch bindings')
            other.update(x[1] for x in v['descriptors'] if x[0]=='STORAGE_IMAGE')
            require(not other.intersection(roles),'possible intervening image writer')
    require(seen==expected,'unexpected image producer order')
    return roles,targets,other


def writers(roles, targets):
    # Conservative last potential producer. LOAD/STORE is not proof of
    # a changed pixel. The early depth copy has a separate destination.
    last = {roles[1]: 'geometry'}
    scopes = ['geometry'] * 4 + ['mask'] * 4 + ['overlay'] * 2 + ['later'] * 2
    for name, attachments in zip(scopes, targets, strict=True):
        for attachment in attachments:
            if attachment:
                last[attachment[0]] = name
    return [last[t] for t in roles[:8]]


def check_writers(log, observed):
    def judge(lines):
        planned = {}
        for line in lines:
            _, frame, role, owner = line.split()
            key = int(frame), int(role)
            require(key not in planned, 'duplicate image writer')
            planned[key] = owner
        require(planned == observed, 'image producer mismatch: ' +
                str(sorted(set(observed.items()) ^ set(planned.items()))[:4]))

    with log.open() as f:
        lines = [line for line in f if line.startswith('image-writer ')]
    require(len(observed) == 96, 'missing image histories')
    judge(lines)
    # Force Surface0 back to the earlier G-buffer even when the overlay
    # stores identical bytes. That must never pass the ordering check.
    shifted = [line if line.split()[2] != '0' else line.replace('overlay', 'geometry')
               for line in lines]
    for broken, reason in [(lines[1:], 'image producer mismatch'),
                           (lines + lines[:1], 'duplicate image writer'),
                           (shifted, 'image producer mismatch')]:
        try:
            judge(broken)
        except ValueError as err:
            require(str(err).startswith(reason), 'unrelated image writer failure')
        else:
            raise ValueError('missed image producer fault')
    print('PASS 96 camera image writers against submitted attachment history')


def run(trace, log=None):
    observed = {}
    data=list(map(json.loads,trace.open()))
    mem=data.pop()['memory']
    n=0
    controls=0
    for i,(_,_,_,kind,args) in enumerate(data):
        if kind!='DispatchIndirect' or args['offset']!=12 or sum(
                x[3]=='CopyImageToBuffer' for x in data[i-49:i])<3:
            continue
        roles,targets,other=history(data,i)
        for role, owner in enumerate(writers(roles, targets)):
            observed[n, role] = owner
        spans=[]
        for image in roles:
            m,l,size=mem[str(image)]
            require(m and size>0 and all(m!=p or l>=hi or l+size<=lo for p,lo,hi in spans),'unexpected image alias')
            spans.append((m,l,l+size))
        for key in other:
            m,l,size=mem[str(key)]
            require(m and size>0 and all(m!=p or l>=hi or l+size<=lo for p,lo,hi in spans),'compute storage overlaps a target')
        for t,k,value,why in [(targets[9][0],1,'DONT_CARE','lost attachment'),
                             (targets[11][0],0,roles[0],'unexpected image producer order')]:
            old=t[k]
            t[k]=value
            try:
                history(data,i)
            except ValueError as err:
                require(str(err)==why,'unexpected rejection')
                controls+=1
            else:
                raise ValueError('missed producer fault')
            finally:
                t[k]=old
        n+=1
    require(n==12,'missing windows')
    if log is not None:
        check_writers(log, observed)
    print('PASS',n,'camera-to-lighting histories with 12 render scopes and five clears each,',controls,'faults caught')


if __name__=='__main__':
    run(Path(sys.argv[1]), Path(sys.argv[2]) if len(sys.argv) > 2 else None)
