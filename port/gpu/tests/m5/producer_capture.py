# SPDX-License-Identifier: GPL-2.0-or-later
"""Identify the vertex-cluster upload in an archived base memory sweep.
Reads the active bytes only, checking coverage before comparing the two copies.
No title addresses besides the manager global are assumed across recordings.
"""
import argparse
from bisect import bisect_right
import json
from pathlib import Path
import struct
from history import pieces, require


def inspect(path):
    meta = json.loads((path/'dataset.json').read_text())
    def read(names):
        return pieces(path/'pieces', set(names))

    name = meta['base']['runs']
    runs = {addr: '%016x%016x' % (a,b)
            for addr,a,b in struct.iter_unpack('<QQQ',read([name])[name])}
    starts = sorted(runs)
    cache = {}

    def block(p, n):
        lo = bisect_right(starts,p)-1
        hi = bisect_right(starts,p+n-1)
        require(lo>=0, 'address precedes sweep')
        need = {runs[a] for a in starts[lo:hi]}-cache.keys()
        if need:
            cache.update(read(need))
        result = bytearray()
        for a in starts[lo:hi]:
            x = cache[runs[a]]
            l,r = max(p,a),min(p+n,a+len(x))
            require(l==p+len(result) and l<r, 'missing, overlapping or short base piece')
            result.extend(x[l-a:r-a])
        require(len(result)==n,'incomplete sweep for requested range')
        return result

    def pointer(p):
        return int.from_bytes(block(p,8),'little')

    manager = pointer(meta['image_base'] + 0x069ae4b0 - 0x1000000)
    engine = pointer(manager+0x80)
    holder = pointer(engine+0x38)
    resource = pointer(holder+0x20)
    stride,count = struct.unpack('<II',block(engine+0x44,8))
    src,dst = pointer(engine+0x50),pointer(resource+0x30)
    width,usage,bind,access,_,step = struct.unpack('<6I',block(resource+0x180,24))
    require((width,usage,bind,access,step)==(7168000,2,8,65536,112),'unexpected resource')
    n = stride*count
    require(stride==step and 0<n<=width and abs(src-dst)>=n,'invalid source or size')
    source = block(src,n)
    require(any(source) and source==block(dst,n),'active prefix empty or differs')
    return dict(name=path.name, records=count, active=n, pages=(n+4095)//4096, total=width//4096)


if __name__=='__main__':
    args=argparse.ArgumentParser(description=__doc__)
    args.add_argument('paths',nargs='+',type=Path)
    for path in args.parse_args().paths:
        print(json.dumps(inspect(path)),flush=True)
