# SPDX-License-Identifier: GPL-2.0-or-later
"""Check memory barriers between submitted fog commands on one Vulkan queue.

Feed gfxrecon-convert --format jsonl --output stdout --log-level fatal TRACE.
Identify the cave variants by descriptor shapes, as in fog_followers.py. This
checks the ordering of image handles, not shader contents, memory aliases,
ownership or whether the depth attachment actually changed. Use the same
launch's takeover counters separately. No capture of mapped bytes needed.
"""
import json
import re
import sys
from collections import Counter, defaultdict
from rows import require
from submitted import descriptors


GRAPHICS, COMPUTE, ALL = 0x8000, 0x800, 0x10000
READ, WRITE = 0x8000, 0x10000


def sources(barrier):
    # FullBarrierLocked and Hazard both use memory write -> read/write.
    # Hazard may wait only on the producers it tracked. All consumers here
    # are compute reads. Count the two source stages independently.
    src, dst, write, read = (int(str(barrier[k]), 0) for k in
                             ('srcStageMask', 'dstStageMask', 'srcAccessMask', 'dstAccessMask'))
    if not (dst & (ALL | COMPUTE) and write & WRITE and read & READ):
        return 0
    return GRAPHICS | COMPUTE if src & ALL else src & (GRAPHICS | COMPUTE)


def dispatch(bindings, args):
    groups = tuple(args['groupCount' + axis] for axis in 'XYZ')
    sizes = tuple(d[3] for d in bindings if len(d) == 4)
    images = tuple(d[1] for d in bindings if len(d) == 2)
    if groups == (16, 9, 1) and sizes == (688, 608, 16, 192, 1472, 94208) and len(images) == 10:
        return 'volume', images[-2:]
    if groups == (20, 12, 1):
        if sizes == (16, 688, 608) and len(images) == 3:
            return 'raster', images
        if sizes == (608,) and len(images) == 2:
            return 'aberration', images


def submitted(lines, *, tile_rules=None):
    # No assumption that host recording and submit order agree.
    views, buffers, pushes, depths = {}, {}, {}, {}
    wanted = re.compile(rb'"name":"vk(CreateImageView|QueueSubmit|BeginCommandBuffer|Cmd(BeginRendering|EndRendering|PushDescriptorSet|Dispatch|ExecuteCommands|PipelineBarrier))')
    for line in lines:
        if not wanted.search(line):
            continue
        f = json.loads(line)['function']
        name, args = f['name'][2:], f['args']
        cb = args.get('commandBuffer')
        if name == 'CreateImageView':
            views[args['pView']] = args['pCreateInfo']['image']
        elif name == 'BeginCommandBuffer':
            buffers[cb], pushes[cb], depths[cb] = [], [], None
        elif name.startswith('CmdBeginRendering'):
            depth = args['pRenderingInfo'].get('pDepthAttachment')
            depths[cb] = views[depth['imageView']] if depth and depth.get('imageView') else None
        elif name.startswith('CmdEndRendering') and depths[cb] is not None:
            buffers[cb].append(('depth', (depths[cb],)))
            depths[cb] = None
        elif name.startswith('CmdPipelineBarrier2'):
            info = args['pDependencyInfo']
            for b in info.get('pMemoryBarriers') or ():
                mask = tile_rules.sources(b) if tile_rules else sources(b)
                if mask:
                    buffers[cb].append(('barrier', (mask,)))
        elif name.startswith('CmdPushDescriptorSet') and 'COMPUTE' in args.get('pipelineBindPoint', ''):
            pushes[cb] = descriptors(args['pDescriptorWrites'], views)
        elif name == 'CmdDispatchIndirect' and tile_rules:
            buffers[cb].append(('indirect', (args['buffer'], args['offset'])))
        elif name == 'CmdDispatch':
            event = (tile_rules.dispatch if tile_rules else dispatch)(pushes[cb], args)
            if event:
                buffers[cb].append(event)
        elif name == 'CmdExecuteCommands':
            raise ValueError('secondary command buffers require expansion')
        elif name.startswith('QueueSubmit'):
            require(name in ('QueueSubmit', 'QueueSubmit2', 'QueueSubmit2KHR') and f['return'] == 'VK_SUCCESS',
                    'unsupported or failed submit')
            for sub in args['pSubmits'] or ():
                if name == 'QueueSubmit':
                    commands = sub['pCommandBuffers'] or ()
                else:
                    commands = [info['commandBuffer'] for info in sub['pCommandBufferInfos'] or ()]
                for cmd in commands:
                    for kind, images in buffers[cmd]:
                        yield args['queue'], f['sub_index'], kind, images


def inspect(events):
    generation = {GRAPHICS: 0, COMPUTE: 0}
    counts, gaps = Counter(), defaultdict(Counter)
    depths, queues = {}, set()
    volume = raster = None
    awaiting = 'volume'
    for queue, sub, kind, images in events:
        queues.add(queue)
        require(len(queues) == 1, 'separate queues require semaphore analysis')
        here = (generation[GRAPHICS if kind == 'depth' else COMPUTE], sub)

        def edge(label, producer):
            source = GRAPHICS if label == 'depth' else COMPUTE
            require(producer[0] < generation[source], f'{label} lacks barrier at submit {sub}')
            gaps[label][sub - producer[1]] += 1

        counts[kind] += 1
        if kind == 'barrier':
            for stage in generation:
                if images[0] & stage:
                    generation[stage] += 1
        elif kind == 'depth':
            depths[images[0]] = here
        elif kind == 'volume':
            require(awaiting == 'volume', f'missing {awaiting} before volume at submit {sub}')
            history, target = images
            require(history != target, 'in-place volume')
            if volume:
                require(volume[0] == history, f'unmatched history at submit {sub}')
                edge('history', volume[1])
            volume = target, here
            awaiting = 'raster'
        elif kind == 'raster':
            target, depth, source = images
            if not volume:
                counts['before_first_volume'] += 1
                continue
            require(awaiting == 'raster', f'unexpected raster at submit {sub}')
            require(volume[0] == source, f'wrong volume at submit {sub}')
            require(depth in depths, f'no preceding depth attachment at submit {sub}')
            edge('depth', depths[depth])
            edge('volume', volume[1])
            raster = target, here
            awaiting = 'aberration'
        elif kind == 'aberration' and volume:
            require(raster and raster[0] == images[1], f'wrong raster image at submit {sub}')
            edge('raster', raster[1])
            raster = None
            awaiting = 'volume'
    require(all(gaps[k] for k in ('history', 'depth', 'volume', 'raster')), f'incomplete trace {counts}')
    require(awaiting == 'volume', f'trace ends before {awaiting}')
    return dict(queue=next(iter(queues)), events=counts, submission_gaps=gaps)


if __name__ == '__main__':
    print(json.dumps(inspect(submitted(sys.stdin.buffer))))
