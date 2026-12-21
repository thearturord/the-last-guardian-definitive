# SPDX-License-Identifier: GPL-2.0-or-later
"""Join the native stream to GPU timestamp charges. No scheduling decisions."""
from collections import Counter, defaultdict
import json
import struct

from frame_gaps import require

EVENT = struct.Struct('<QQQQIBBH')
STAMP = struct.Struct('<6Q4I2H4BQ')
PROGRAMS = {
    'Particles': '1171c360 a4f2ed2d 82c47ba4 7a83ef95',
    'Skinning': 'b5a91460 bdcd8c92',
    'Group cull': 'eb218825 a3c4525b 96d32d22 8da019a4',
    'Fur': 'ee29a0b1 e0a98145',
    'Grass': '1d99a308',
    'Physics queries': 'e15f3156 9369a7f3 950403da b664417a',
    'Normals': '48ff2aab 9a6cbac7 f9a5a832',
    'Water': '9878bcc6 91e828e6 703f6ea8 b83c7cee d73a8ecd 42ea4492 65e17b1c',
    'Lighting': '63375a84 9c667237 d3bcee20 270e7baa c7bc26c4 f3d1253d 368c02c1 775d0654 2c06b143 e9523c39',
    'Post': '144587bf c8ea8671',
    'Vertex clusters': '54b67dbe cda6fb39 c47e2cf0',
    'Wetness force': '08d09057 3cc5f11c',
    'Wetness decay': 'cdb2ad36',
    'Water contact': '07d8296d',
    'Fog volume': '572b61b9',
}
NAMES = {int(h, 16): name for name, hashes in PROGRAMS.items() for h in hashes.split()}


def label(r):
    a, kind = r[3], r[12]
    if kind == 4:
        part = a & 255
        if part in (2, 3, 4):
            return 'Spotlight %d' % ((a >> 8) + 1)
        return {6:'Geometry depth', 7:'Geometry colour'}.get(part, 'Pass boundaries')
    if kind == 1:
        return NAMES.get(a, 'Compute %08x' % a)
    if kind in (2, 3):
        return '%s %d×%d' % ('Colour' if r[14] else 'Depth', r[10], r[11])
    if kind == 5:
        return {0:'Draw jobs',1:'Dispatch tail',2:'Copies',3:'Clears',5:'Uploads',
                6:'Buffer copies',7:'GDS',8:'Fills',9:'Initial uploads',
                10:'CPU uploads'}.get(r[13],'Other jobs')
    return 'State & boundaries'


def access(a, b, c):
    # Use.b holds both tags. A whole range has all bits set in Use.c.
    end = c if c == 2**64-1 else c & (2**63-1)
    return (a, (b >> 62) & 1, b & (2**62-1), end, b >> 63)


def conflicts(order, uses):
    """Previous conflicting uses on the same recorded handle, within a frame.
    Range frontier retains uncovered fragments. Read/read never forms an edge.
    These are observations, not proof of alias freedom, barriers or lost time.
    """
    state = defaultdict(list)
    for job in order:
        edges = set()
        for handle, image, lo, hi, write in uses.get(job, ()):
            if not handle or hi <= lo:
                continue
            key = handle, image
            left = []
            for l, r, w, old in state[key]:
                if l >= hi or lo >= r:
                    left.append((l, r, w, old))
                    continue
                if old != job and (write or w):
                    edges.add((old, ('W' if w else 'R') + ('W' if write else 'R')))
                if not write:
                    left.append((l, r, w, old))
                else:
                    if l < lo:
                        left.append((l, lo, w, old))
                    if hi < r:
                        left.append((hi, r, w, old))
            left.append((lo, hi, write, job))
            state[key] = left
        yield job, sorted(edges)


def slot_zero(entries):
    # CoordTrace::Input records a hash only when this buffer was CPU-readable.
    # A missing hash is unknown. A matching one is not evidence of full equality.
    zero = [(size,h) for slot,h,size in entries if slot == 0]
    return zero[0] if len(zero)==1 and all(zero[0]) else None


def normal_cycles(dispatches, uses):
    # A scratch clear cannot be elided across the accumulation of another mesh.
    # Require the exact scratch range and the normalize read, in GPU order.
    seen, cycles = set(), set()
    for pos,(job,p,grid,_) in enumerate(dispatches):
        if p!=0x48ff2aab or len(uses.get(job,()))!=1:
            continue
        handle,image,l,r,w = uses[job][0]
        if not w or image or not handle or r<=l:
            continue
        key = (handle,image,l,r)
        if key in seen and pos>=3:
            clear, add, norm = dispatches[pos-3:pos]
            if (clear[1]==p and uses.get(clear[0])==uses[job] and
                    add[1]==0x9a6cbac7 and (*key,1) in uses.get(add[0],()) and
                    norm[1]==0xf9a5a832 and (*key,0) in uses.get(norm[0],())):
                cycles.add(job)
        seen.add(key)
    return cycles


def repeats(dispatches, uses, inputs):
    # Require exactly one dispatch per job for its access signature. Even a
    # matching signature may read new bytes, uniforms or a prior dispatch result.
    counts = Counter(j for j, _, _, _ in dispatches)
    shapes, signatures, hashes = set(), set(), set()
    cycles = normal_cycles(dispatches, uses)
    samples = defaultdict(set)
    rows = defaultdict(Counter)
    for j, program, grid, ns in dispatches:
        key = program, grid
        c = rows[program]
        c['calls'] += 1
        c['ns'] += ns
        if not grid:  # indirect, dimensions unknown
            continue
        if key in shapes:
            c['sameGrid'] += 1
        shapes.add(key)
        if not j or counts[j] != 1 or not uses.get(j):
            continue
        c['tested'] += 1
        sig = key, tuple(sorted(uses[j]))
        param = slot_zero(inputs.get(j,()))
        if sig in signatures:
            c['sameRanges'] += 1
            c['rangeNs'] += ns
            if j in cycles:
                c['scratchConsumed'] += 1
            if param is not None and None not in samples[sig]:
                c['slot0Seen'] += 1
                if param not in samples[sig]:
                    c['newSlot0'] += 1
        samples[sig].add(param)
        signatures.add(sig)
        sampled = inputs.get(j)
        if sampled and all(h and size for slot,h,size in sampled):
            c['sampled'] += 1
            stamp = sig, tuple(sorted(sampled))
            if stamp in hashes:
                c['sameSamples'] += 1
            hashes.add(stamp)
    return {f'{p:08x}':dict(c, name=NAMES.get(p,'Compute')) for p,c in rows.items()}


def validate_stamps(rows, command):
    require(rows and all(r[1] <= r[2] for r in rows), 'invalid GPU charge')
    require(all(x[2] == y[1] for x,y in zip(rows,rows[1:])), 'noncontiguous GPU stamps')
    require((rows[0][1]/1e6, rows[-1][2]/1e6) == command, 'GPU command clock mismatch')


class Jobs:
    def __init__(self, folder, log, commands):
        meta = json.loads((folder/'detail.json').read_text())
        job, gpu = meta['jobs'], meta['gpu']
        require(meta['run']==folder.name and not job['dropped'] and gpu['complete']
                and not gpu['lost'] and not gpu['no_room'], 'invalid detail counters')
        self.uses, self.inputs, self.needs = (defaultdict(list) for _ in range(3))
        self.rec, self.clocks, self.stamps = {}, {}, {}
        self.links = []
        data = (log/'frame_jobs.bin').read_bytes()
        require(len(data)==job['events']*EVENT.size, 'job length')
        for ns,a,b,c,i,k,h,_ in EVENT.iter_unpack(data):
            if k == 7:
                require(i not in self.rec, 'reused job ID')
                self.rec[i] = (a, ns, h)
            elif k == 9:
                self.uses[i].append(access(a,b,c))
            elif k == 16:
                require(a not in self.clocks, 'reused GPU value')
                self.clocks[a] = (b/1e6, c/1e6)
            elif k == 26:
                self.inputs[i].append((a,b,c))
            elif k == 27:
                self.needs[i].append(a)
                self.links.append((ns/1e6,i,a))
            if k in (1,4,5,7,8,13,14) and i:
                self.stamps.setdefault(i,{})[k] = ns/1e6
        data = (log/'frame_gpu.costs').read_bytes()
        require(len(data)==gpu['rows']*STAMP.size, 'cost length')
        self.rows = defaultdict(list)
        for r in STAMP.iter_unpack(data):
            if r[0] in self.clocks and r[0] in commands:
                self.rows[r[0]].append(r)
        require(len(self.rows)>2, 'no common GPU trace')
        for v,rows in self.rows.items():
            require(self.clocks[v] == commands[v], 'different captures')
            validate_stamps(rows, commands[v])

    def frame(self, values, start, stop):
        # Exclude partial edge frames and refuse gaps within the armed window.
        if values[0] <= min(self.rows) or values[-1] >= max(self.rows):
            return None
        order, charges, dispatches = {}, defaultdict(Counter), []
        summary, bars = Counter(), []
        for v in values:
            require(v in self.rows, 'missing interior submission')
            for r in self.rows[v]:
                i, kind, ns = r[6], r[12], r[2]-r[1]
                tag = label(r)
                summary[tag] += ns
                if i:
                    require(i in self.rec and self.rec[i][0]==v, 'job and submission disagree')
                    order[i] = v
                    charges[i][tag] += ns
                if kind == 1:
                    dispatches.append((i,r[3],r[4],ns))
                bars.append((r[1]/1e6-start, r[2]/1e6-start, tag, v, i))
        jobs = []
        for i,edges in conflicts(order,self.uses):
            ts = self.stamps[i]
            require(7 in ts and 8 in ts and ts[7]<=ts[8], 'missing recording')
            jobs.append(dict(id=i, value=order[i], tags=dict(charges[i]),
                             recording=[ts[7]-start,ts[8]-start], thread=self.rec[i][2],
                             stages={k:ts[k]-start for k in (1,4,5,13,14) if k in ts},
                             uses=len(self.uses.get(i,())), needs=self.needs.get(i,[]), edges=edges))
        # A held label may never become a GPU job. Locate Needs by its CPU
        # observation time, independently of the GPU charge list.
        held = [dict(time=t-start,wait=i,signal=s) for t,i,s in self.links if start<=t<stop]
        return dict(costs=dict(summary), jobs=jobs, bars=bars, held=held,
                    programs=repeats(dispatches,self.uses,self.inputs))
