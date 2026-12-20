# SPDX-License-Identifier: GPL-2.0-or-later
"""Reduce a GFXReconstruct JSONL stream to submitted commands around cave lighting.
Input must include command buffer begins, all vkCmd*, queue submissions,
image view creation, memory requirements and binds. One queue only.
Storage descriptors describe possible writes. Shader intent and descriptor sets
outside pushed bindings must be checked independently.
"""
import json
import heapq
import sys
from collections import Counter, deque


def descriptors(writes, views):
    out = []
    for w in writes:
        kind = w['descriptorType'].removeprefix('VK_DESCRIPTOR_TYPE_')
        for d in w.get('pBufferInfo') or []:
            out.append([kind, d['buffer'], d['offset'], d['range']])
        for d in w.get('pImageInfo') or []:
            if d.get('imageView'):
                out.append([kind, views[d['imageView']]])
    return out


def lines(source, dynamic=False):
    with open(source,'rb') as f:
        for line in f:
            if (b'"name":"vkCmdSet' in line) == dynamic:
                doc=json.loads(line)
                yield doc['index'],doc


def extract(source, output, dynamic, mode='lighting', observe=None):
    if mode not in ('lighting','shadow'):
        raise ValueError('unknown trace mode')
    views, sizes, memory, jobs, states = {}, {}, {}, {}, {}
    # First loaded sample can include many transfers before the shadow draws.
    recent = deque(maxlen=6400 if mode=="lighting" else 1400)
    counts = Counter()
    queues = set()
    remaining = sequence = last = 0
    with open(output, 'w') as dest:
        for _,doc in heapq.merge(lines(source),lines(dynamic, True),key=lambda x:x[0]):
            if 'function' not in doc:
                continue
            f = doc['function']
            name, a = f['name'][2:], f['args']
            if name == 'CreateImageView':
                views[a['pView']] = a['pCreateInfo']['image']
            elif name.startswith(('GetImageMemoryRequirements','GetBufferMemoryRequirements')):
                info = a.get('pInfo', a)
                req = a['pMemoryRequirements']
                sizes[info.get('image',info.get('buffer'))] = req.get('memoryRequirements',req)['size']
            elif name.startswith(('BindImageMemory','BindBufferMemory')):
                for b in a.get('pBindInfos',[a]):
                    key = b.get('image',b.get('buffer'))
                    memory[key] = (b['memory'], b['memoryOffset'], sizes[key])
            elif name == 'BeginCommandBuffer':
                c = a['commandBuffer']
                jobs[c], states[c] = [], {}
            elif name.startswith('Cmd'):
                c = a.pop('commandBuffer')
                state = states[c]
                op = name[3:]
                if op.startswith('Set'):
                    if op == 'SetVertexInputEXT':
                        state['vertex_layout'] = a
                    elif op == 'SetColorWriteMaskEXT':
                        if a['firstAttachment']:
                            raise ValueError('partial attachment update')
                        state['color'] = a['pColorWriteMasks']
                    elif op == 'SetDepthTestEnable':
                        state['depthTest'] = a['depthTestEnable']
                    elif op == 'SetDepthCompareOp':
                        state['depthCompare'] = a['depthCompareOp']
                    elif op == 'SetDepthBoundsTestEnable':
                        state['depthBounds'] = a['depthBoundsTestEnable']
                    elif op == 'SetDepthWriteEnable':
                        state['depth'] = a['depthWriteEnable']
                    elif op == 'SetStencilTestEnable':
                        state['stencil'] = a['stencilTestEnable']
                    elif op == 'SetStencilWriteMask':
                        state['stencilMask'+a['faceMask']] = a['writeMask']
                    elif op == 'SetStencilReference':
                        state['stencilRef'+a['faceMask']] = a['reference']
                    elif op == 'SetStencilCompareMask':
                        state['stencilCompareMask'+a['faceMask']] = a['compareMask']
                    elif op == 'SetStencilOp':
                        state['stencilCompare'+a['faceMask']] = a['compareOp']
                        state['stencilOp'+a['faceMask']] = [a[k][14:] for k in ('failOp','passOp','depthFailOp')]
                    continue
                if op == 'PushDescriptorSetKHR':
                    if a['set'] != 0:
                        raise ValueError('unexpected pushed set')
                    state.pop('sets'+a['pipelineBindPoint'],None)
                    state[a['pipelineBindPoint']] = descriptors(a['pDescriptorWrites'], views)
                    if observe and a['pipelineBindPoint']=='VK_PIPELINE_BIND_POINT_COMPUTE':
                        state['push']=a['pDescriptorWrites']
                    continue
                if op == 'BindDescriptorSets':
                    # The indexed table replaces the previous pushed set at
                    # zero. Never attribute old overlay descriptors to it.
                    if a['firstSet'] == 0:
                        state.pop(a['pipelineBindPoint'],None)
                        state['sets'+a['pipelineBindPoint']] = a['pDescriptorSets']
                    continue
                if op == 'BindPipeline':
                    state['pipeline'+a['pipelineBindPoint']] = a['pipeline']
                    continue
                if op in ('BindVertexBuffers','BindIndexBuffer'):
                    state[op] = a
                    continue
                if op == 'BeginRendering':
                    info = a['pRenderingInfo']
                    attachments = (info.get('pColorAttachments') or []) + [
                        info.get('pDepthAttachment'), info.get('pStencilAttachment')]
                    a = [[views.get(x['imageView'], x['imageView']), x['loadOp'].split('_OP_')[-1], x['storeOp'].split('_OP_')[-1]]
                         if x and x.get('imageView') else None for x in attachments]
                    state['targets'] = a
                elif op == 'EndRendering':
                    state.pop('targets',None)
                elif op.startswith(('Dispatch','Draw')):
                    graphics = op.startswith('Draw')
                    point = 'VK_PIPELINE_BIND_POINT_' + ('GRAPHICS' if graphics else 'COMPUTE')
                    a['descriptors'] = state.get(point, [])
                    a['pipeline'] = state.get('pipeline'+point)
                    a['sets'] = state.get('sets'+point, [])
                    if observe and not graphics and not a['sets']:
                        a['push']=state.get('push',[])
                    if graphics:
                        a['targets'] = state.get('targets')
                        a['dynamic'] = {k:v for k,v in state.items() if k == 'color' or k.startswith(('depth', 'stencil'))}
                        a['vertex'] = state.get('BindVertexBuffers')
                        a['vertex_layout'] = state.get('vertex_layout')
                        if 'Indexed' in op:
                            a['index'] = state.get('BindIndexBuffer')
                elif op.startswith('Execute'):
                    raise ValueError('secondary command buffers require expansion')
                elif not op.startswith(('Copy','Clear','Fill','Update','Blit','Resolve')):
                    counts[op] += 1
                    continue
                jobs[c].append((doc['index'],op,a))
            elif name in ('QueueSubmit','QueueSubmit2'):
                if f['return'] != 'VK_SUCCESS':
                    raise ValueError('submission failed')
                queues.add(a['queue'])
                for sub in a.get('pSubmits') or []:
                    buffers = sub.get('pCommandBuffers') or [
                        x['commandBuffer'] for x in sub.get('pCommandBufferInfos') or []]
                    for c in buffers:
                        for index, op, args in jobs[c]:
                            sequence += 1
                            item = [sequence, f['sub_index'], index, op, args]
                            if observe is not None:
                                observe(item)
                            recent.append(item)
                            if mode=='shadow' and op=='CopyImageToBuffer' and any(
                                    r['imageExtent']['width']==2048 and r['imageExtent']['height']==2048
                                    for r in args['pRegions']):
                                counts['sampled']+=1
                                for row in recent:
                                    if row[0]>last:
                                        print(json.dumps(row,separators=(',',':')),file=dest)
                                last=sequence
                            if mode=='lighting' and op == 'DispatchIndirect' and args['offset'] == 12:
                                counts['candidates'] += 1
                                if sum(x[3] == 'CopyImageToBuffer' for x in list(recent)[-50:]) >= 3:
                                    counts['sampled'] += 1
                                    for row in recent:
                                        if row[0] > last:
                                            print(json.dumps(row,separators=(',',':')),file=dest)
                                    last = sequence
                                    remaining = 500
                            if remaining and sequence > last:
                                print(json.dumps(item,separators=(',',':')),file=dest)
                                last = sequence
                                remaining -= 1
        print(json.dumps({'queues':sorted(queues),'memory':memory}),file=dest)
    print(sequence, queues, counts)
    if mode=='shadow':
        if len(queues)!=1 or counts['sampled']<2:
            raise ValueError('missing shadow readbacks')
        return
    if len(queues) != 1 or counts['sampled'] != 12:
        raise ValueError('expected one queue and 12 sampled lighting frames')


if __name__ == '__main__':
    extract(*sys.argv[1:])
