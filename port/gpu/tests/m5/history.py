# SPDX-License-Identifier: GPL-2.0-or-later
"""Read the independent light11 reference, never bridge a burst gap."""
import argparse
from collections import Counter
import json
from pathlib import Path
import struct

STAGES = ('c7bc26c4', 'f3d1253d', '775d0654')
POSE_OUTPUT = {'b5a91460': 5, 'bdcd8c92': 6}


def require(ok, why):
    if not ok:
        raise ValueError(why)


def pieces(path, names):
    from compression import zstd
    out = {}
    with path.open('rb') as src:
        require(src.read(8) == b'TLGPCS1\n', 'wrong container')
        while len(out) < len(names):
            head = src.read(24)
            require(len(head) == 24, 'missing piece')
            a, b, size, packed = struct.unpack('<QQII', head)
            key = '%016x%016x' % (a, b)
            if key not in names:
                src.seek(packed or size, 1)
                continue
            # PieceWriter::Run stores incompressible data with packed == size.
            data = zstd.decompress(src.read(packed)) if packed and packed != size else src.read(size)
            require(len(data) == size, 'short piece')
            out[key] = data
    return out


def overlaps(a, b):
    return a[0] < b[0]+b[1] and b[0] < a[0]+a[1]


def surviving(images):
    require(len(images) == 4 and len({len(x) for x in images}) == 1
            and len(images[0]) % 4 == 0, 'incomplete colours')
    # Unchanged bits alone cannot prove a shader didn't rewrite a pixel.
    return sum(len(set(row)) == 1 for row in zip(*(memoryview(x).cast('I') for x in images)))


def links(colours):
    require(len(colours) == 3 and len({x['texture'] for x in colours}) == 1, 'target changed')
    for prev, cur in zip(colours, colours[1:]):
        require(prev['after'] and prev['after'] == cur['before'], 'broken colour version')
    return [colours[0]['before']] + [x['after'] for x in colours]


def audit(path):
    meta = json.loads((path/'dataset.json').read_text())['whole_frames']
    with (path/'frames.jsonl').open() as f:
        frames = sorted((x for x in map(json.loads,f) if x.get('pass')=='gbuffer'),key=lambda x:x['n'])
    with (path/'dispatches.jsonl').open() as f:
        calls = list(map(json.loads, f))
    require([x['n'] for x in frames] == list(range(12)) and len(meta)==12, 'expected light11')
    require([d['order'] for d in calls] == list(range(1,1+len(calls))), 'dispatch gaps')
    refs, report, prior, burst = [], Counter(), {}, None
    outputs = []
    for frame, camera in enumerate(frames):
        require(meta[frame]['n']==frame, 'capture mismatch')
        end = camera['device']['dispatches_before']
        light = [d for d in calls if d.get('whole',{}).get('frame')==frame and d['program'][-8:] in STAGES]
        require(tuple(d['program'][-8:] for d in light)==STAGES and light[0]['order']>end,'stage order')
        mask, = meta[frame]['s11']['snapshots']['mask']
        colours = []
        for i,d in enumerate(light):
            images = d['whole']['images']
            if i<2:
                m = images[6-i]
                require(not m['written'] and m['before']==mask['piece'], 'mask version')
                report['mask_links'] += 1
            colour, = [a for a in images if a['written']]
            require(colour['format']==122 and colour['size']==[320,180,1,1], 'scene colour shape')
            colours.append(colour)
        refs.append(links(colours))
        poses = {}
        for d in calls[end-47:end]:
            program = d['program'][-8:]
            require(program in POSE_OUTPUT, 'unexpected pose producer')
            addr,size,write,key = d['bindings'][POSE_OUTPUT[program]]
            require(addr and size and write and key and (addr,size) not in poses, 'ambiguous pose')
            poses[addr,size] = key
        require(len(poses)==47,'incomplete pose dispatches')
        outputs.append(poses)
    want = {x['texts']['colour_draws'] for x in frames} | {k for links_ in refs for k in links_}
    data = pieces(path/'pieces', want)
    pixels = []
    for i, camera in enumerate(frames):
        raw = [data[k] for k in refs[i]]
        require(len(raw[0])==320*180*4,'missing pixels')
        pixels.append(surviving(raw))
        draws = json.loads(data[camera['texts']['colour_draws']])['draws']
        device = {(a,n):name for a,n,name,*_ in camera['device']['buffers']}
        reads = {(a,n) for d in draws if d['submitted']
                 for kind,_,a,n,*_ in d['vs']['buffers'] if kind=='view'}
        if camera['burst'] != burst:
            burst, prior = camera['burst'], {}
            report['open_start'] += 1
        else:
            report['pairs'] += 1
            history = reads & prior.keys()
            require(history, 'no earlier vertex inputs')
            for binding in history:
                require(not any(overlaps(binding,x) for x in outputs[i]),'overwritten pose')
                require(device.get(binding)==prior[binding],'wrong pose bytes')
                report['earlier_pose_reads'] += 1
                if i+1<len(frames) and frames[i+1]['burst']==burst:
                    require(binding in outputs[i+1], 'unexpected ring reuse')
                    report['next_overwrite'] += 1
                    report['next_bytes_different'] += outputs[i+1][binding]!=prior[binding]
                else:
                    report['open_end'] += 1
        prior = outputs[i]
    return dict(counts=report, unchanged_all_three=pixels, scope='light11, sampled device contents')

if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('recording', type=Path)
    print(json.dumps(audit(parser.parse_args().recording), indent=2))
