# SPDX-License-Identifier: GPL-2.0-or-later
"""Check submission order and the actual Vulkan global barrier for tile arguments.
No inference about host writes or allocation aliases. A descriptor match is
evidence of the binding, not a reconstruction of the argument contents.
"""
from collections import Counter
import json
import sys
from fog_barriers import ALL, COMPUTE, READ, WRITE, submitted
from rows import require

DRAW_INDIRECT, INDIRECT_READ = 2, 1
SHADER_WRITE, STORAGE_WRITE = 0x40, 0x400000000


def sources(b):
    src, dst, write, read = (int(str(b[k]), 0) for k in
                             ('srcStageMask', 'dstStageMask', 'srcAccessMask', 'dstAccessMask'))
    return bool(src & (ALL | COMPUTE) and dst & (ALL | DRAW_INDIRECT) and
                write & (WRITE | SHADER_WRITE | STORAGE_WRITE) and read & (READ | INDIRECT_READ))


def dispatch(bindings, args):
    shape = tuple(args['groupCount'+axis] for axis in 'XYZ')
    if shape != (10, 6, 1):
        return
    stores = [d for d in bindings if d[0] == 'STORAGE_BUFFER']
    indices = [d for d in stores if d[3] == 24]
    if len(indices) == 1 and any(d[3] == 7680 for d in stores):
        return 'cull', tuple(indices[0][1:])


def inspect(events):
    queues = set()
    current = None
    seen = Counter()
    coverage = Counter()
    for queue, sub, op, args in events:
        if op == 'depth':
            continue
        queues.add(queue)
        require(len(queues) == 1, 'cross-queue wait unsupported')
        if op == 'cull':
            if current is not None:
                # The launch starts with culls before indirect lighting.
                # Never skip a partial pair or a gap after it has started.
                require(not coverage and not sequence, 'incomplete argument pair')
                seen['before_first_consumer'] += 1
            current, start, ready, sequence = args, sub, False, []
            seen['cull'] += 1
        elif op == 'barrier' and current:
            ready = True
        elif op == 'indirect':
            require(current is not None, f'unpaired indirect dispatch in submission {sub}')
            handle, offset = args
            require(handle == current[0] and offset-current[1] in (0,12), 'foreign arguments')
            require(ready, f'missing indirect read barrier in submission {sub}')
            sequence.append(offset-current[1])
            seen['cross_submit' if sub != start else 'same_submit'] += 1
            if len(sequence) == 2:
                require(set(sequence) == {0,12}, 'duplicate argument offset')
                coverage[str(sequence)] += 1
                current = None
    require(current is None and coverage, 'incomplete trace')
    return dict(pairs=coverage, events=seen)


if __name__ == '__main__':
    import argparse
    from pathlib import Path
    args=argparse.ArgumentParser(description=__doc__)
    args.add_argument('--export',type=Path)
    opt=args.parse_args()
    events = [e for e in submitted(sys.stdin.buffer, tile_rules=sys.modules[__name__]) if e[2]!='depth']
    if opt.export:
        opt.export.write_text(json.dumps(events))
    print(json.dumps(inspect(events)))
