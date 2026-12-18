# SPDX-License-Identifier: GPL-2.0-or-later
"""Reject an image sharing table bytes even when no buffer handle matches.
Image storage is conservative, including padding. Unknown storage is fatal.
"""
from rows import require


def images(op, args):
    if op in ('ClearDepthStencilImage', 'ClearColorImage'):
        yield args['image']
    elif op in ('CopyImage', 'CopyBufferToImage', 'BlitImage'):
        yield args['dstImage']
    elif op == 'BeginRendering':
        for t in args:
            if t:
                yield t[0]
    elif op.startswith(('Draw', 'Dispatch')):
        for d in args['descriptors']:
            if 'IMAGE' in d[0]:
                yield d[1]
        # The interval may start after render scope entry.
        if op.startswith('Draw'):
            for t in args['targets']:
                if t:
                    yield t[0]


def exclude_images(op, args, memory, target):
    alloc, lo, hi = target
    for image in images(op, args):
        other, start, size = memory[str(image)]
        require(other and size > 0, 'unbound image')
        require(other != alloc or start+size <= lo or hi <= start,
                'image overlaps table')
