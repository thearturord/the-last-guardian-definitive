# SPDX-License-Identifier: GPL-2.0-or-later
"""Independent cave contract for dynamic camera attachments before deferred.
Use only with full indexed capture. Conservative writes, no visibility inference.
"""
import json
import sys
from pathlib import Path
from handoffs import history
from rows import require

# Rendering scope order, from the pass roles. LOAD/STORE preservation and
# concrete target identity are checked by history. Values below specify
# individual writes within a scope, including stencil bits and colour lanes.
# Depth write, stencil test, permissible stencil masks, colour masks,
# blended targets, camera images sampled by the draw.
DEPTH, SKY = 7, 9
geometry = (True, True, (255,), (15,)*5, (False,)*5, ())
volume = (False, True, (7,), (), (), ())
roles = [
    (True, True, (32,255), (), (), ()),
    geometry, geometry,
    (True, True, (32,), (), (), ()),
    volume, (False, True, (7,), (1,), (False,), (DEPTH,)),
    volume, (False, True, (7,), (2,), (False,), (DEPTH,)),
    (False, False, (0,), (15,), (True,), ()),
    (False, False, (0,), (15,)*3, (False,)*3, (SKY,)),
    (True, True, (255,), (), (), ()),
    (False, True, (0,), (15,1), (True,True), ()),
]


def pipelines(path, wanted, *, check_blend=None, tests=False):
    result = {}
    with path.open() as stream:
        for line in stream:
            if '"name":"vkCreateGraphicsPipelines"' not in line:
                continue
            args = json.loads(line)['function']['args']
            for key, info in zip(args['pPipelines'], args['pCreateInfos'], strict=True):
                if key not in wanted:
                    continue
                require(key not in result, 'ambiguous pipeline')
                blend = info['pColorBlendState']
                require(not blend['logicOpEnable'], 'unmodelled logic op')
                dynamic = set(info['pDynamicState']['pDynamicStates'])
                for field in ('DEPTH_WRITE_ENABLE','STENCIL_TEST_ENABLE','STENCIL_WRITE_MASK',
                              'STENCIL_OP','COLOR_WRITE_MASK_EXT'):
                    require('VK_DYNAMIC_STATE_'+field in dynamic, 'unexpected static state')
                if tests:
                    for field in ('DEPTH_TEST_ENABLE','DEPTH_COMPARE_OP','DEPTH_BOUNDS_TEST_ENABLE',
                                  'STENCIL_COMPARE_MASK','STENCIL_REFERENCE'):
                        require('VK_DYNAMIC_STATE_'+field in dynamic, 'static forward comparison')
                if check_blend is not None:
                    check_blend(blend['pAttachments'],dynamic)
                result[key] = tuple(x['blendEnable'] for x in blend['pAttachments'] or [])
    require(result.keys() == wanted, 'missing camera pipeline')
    return result


def check(n, b, images, blend):
    depth, stencil, masks, lanes, reads, sampled = roles[n]
    dyn = b['dynamic']
    require(not b['sets'], 'unresolved camera draw')
    require(dyn['depth'] == depth and dyn['stencil'] == stencil, 'depth or stencil role')
    require(dyn['stencilMask0x00000001']==dyn['stencilMask0x00000002'], 'stencil write mask')
    for face in ('0x00000001','0x00000002'):
        front = face == '0x00000001'
        require(dyn['stencilMask'+face] in masks, 'stencil write mask')
        ops = ['KEEP']*3
        if n in (4,6):
            ops[2] = 'INCREMENT_AND_WRAP' if front else 'DECREMENT_AND_WRAP'
        elif n in (5,7):
            if front:
                ops[1] = 'DECREMENT_AND_CLAMP'
        elif depth:
            ops[1] = 'REPLACE'
        require(dyn['stencilOp'+face] == ops, 'stencil operation')
    require(len(b['targets']) == len(lanes)+2, 'attachment count')
    require(tuple(dyn.get('color',[])[:len(lanes)]) == lanes, 'colour write mask')
    require(blend == reads, 'blend destination read')
    observed = tuple(sorted(images.index(x[1]) for x in b['descriptors']
                            if 'IMAGE' in x[0] and x[1] in images))
    require(observed == sampled, 'camera image read')


def run(root):
    with (root/'resolved.jsonl').open() as stream:
        data = list(map(json.loads,stream))
    meta = data.pop()
    require(len(meta['queues']) == 1, 'unexpected queue topology')
    work, windows = [], 0
    for i,(_,_,_,kind,a) in enumerate(data):
        if kind != 'DispatchIndirect' or a['offset'] != 12 or sum(
                x[3]=='CopyImageToBuffer' for x in data[i-49:i]) < 3:
            continue
        images, _, _ = history(data,i)
        start = next(j for j in range(i-1,i-3000,-1)
                     if data[j][3]=='ClearDepthStencilImage' and data[j][4]['image']==images[DEPTH])
        scope, seen = None, set()
        number = 0
        for _,_,_,op,b in data[start:i]:
            if op == 'BeginRendering':
                scope = number
                number += 1
            if op.startswith('Draw'):
                require(scope is not None and b['targets'], 'draw outside camera rendering')
                seen.add(scope)
                work.append((scope,b,images))
        require(seen == set(range(12)), 'missing camera scope')
        windows += 1
    require(windows == 12, 'incomplete camera capture')
    configs = pipelines(root/'states.jsonl',{b['pipeline'] for _,b,_ in work})
    memory = meta['memory']
    for n,b,images in work:
        # A second image or buffer name cannot bypass the check by
        # overlapping any of the ten camera attachments in device memory.
        for typ,key,*_ in b['descriptors']:
            if typ == 'SAMPLER' or ('IMAGE' in typ and key in images):
                continue
            base, lo, size = memory[str(key)]
            require(base and size>0, 'unbound descriptor')
            for image in images:
                other, start, length = memory[str(image)]
                require(base != other or lo+size <= start or start+length <= lo,
                        'unexpected camera storage alias')
        check(n,b,images,configs[b['pipeline']])
    faults = 0
    for n,b,images in work:
        if n != 5:
            continue
        for field,value,reason in [('depth',True,'depth or stencil role'),
                                   ('stencilMask0x00000002',255,'stencil write mask'),
                                   ('color',[2],'colour write mask'),
                                   ('stencilOp0x00000001',['KEEP']*3,'stencil operation'),
                                   (None,None,'camera image read')]:
            bad = dict(b, dynamic=b['dynamic'].copy())
            if field:
                bad['dynamic'][field] = value
            else:
                bad['descriptors'] = []
            try:
                check(n,bad,images,configs[b['pipeline']])
            except ValueError as ex:
                require(str(ex)==reason, 'wrong rejection')
                faults += 1
            else:
                raise ValueError('missed camera fault')
    require(faults==60, 'incomplete controls')
    print('PASS',len(work),'camera draws,',windows*12,'scopes,',faults,'rejected faults')


if __name__ == '__main__':
    run(Path(sys.argv[1]))
