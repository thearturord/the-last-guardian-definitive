# SPDX-License-Identifier: GPL-2.0-or-later
"""Check descriptor sets of the actual graphics modules in each mask-to-lighting interval.
Run with spirv-dis on PATH, after gfxrecon-extract --dir MODULES MATCHING.gfxr.
"""
import json
from pathlib import Path
import re
import subprocess
import sys


def inspect(trace, states, modules):
    rows = list(map(json.loads, trace.open()))
    rows.pop()
    draws, mask = set(), set()
    observed = []
    windows = 0
    for i,(_,_,_,op,b) in enumerate(rows):
        if op != 'DispatchIndirect' or b['offset'] != 12:
            continue
        if sum(x[3]=='CopyImageToBuffer' for x in rows[i-49:i]) < 3:
            continue
        start = next(j for j in range(i-1,i-100,-1) if rows[j][3]=='ClearColorImage')
        seq = [x[4]['pipeline'] for x in rows[start:i] if x[3].startswith('Draw')]
        if len(seq)<4:
            raise ValueError('incomplete mask')
        mask.update(seq[:4])
        early = next(j for j in range(start-1,i-600,-1) if rows[j][3]=='CopyImage')
        observed.extend(x[4] for x in rows[early+1:i] if x[3].startswith('Draw'))
        draws.update(d['pipeline'] for d in observed)
        windows+=1
    owners = {}
    shaders = {}
    seen=set()
    for line in states.open():
        if '"name":"vkCreateGraphicsPipelines"' not in line:
            continue
        a=json.loads(line)['function']['args']
        for pipeline,p in zip(a['pPipelines'],a['pCreateInfos'],strict=True):
            if pipeline not in draws:
                continue
            seen.add(pipeline)
            for s in p['pStages']:
                shader=s['module']
                owners.setdefault(shader,set()).add(pipeline)
                shaders[shader]=shaders.get(shader,False) or pipeline in mask
    if seen!=draws or windows!=12 or not shaders:
        raise ValueError('unknown pipeline or missing sample')
    clips=0
    indexed=[]
    for shader,is_mask in shaders.items():
        text=subprocess.check_output(['spirv-dis',modules/f'sh{shader}'],text=True)
        # Set zero itself may be the global descriptor array. It is not proof
        # of direct bindings. Row contents are absent in assisted captures.
        if '"indexed_rows"' in text:
            if is_mask:
                raise ValueError((shader,'mask needs indexed resource decoding'))
            indexed.append(shader)
        for line in text.splitlines():
            if ' DescriptorSet ' in line and not re.fullmatch(r'\s*OpDecorate %\S+ DescriptorSet 0',line):
                raise ValueError((shader,'non-local or unsupported set decoration',line))
        if is_mask and re.search(r'OpEntryPoint Vertex ',text):
            # The original recompiler adds a clip buffer to the layout.
            # Accept a declaration only when no instruction consumes it.
            names = re.findall(r'OpName (%\S+) "clip_planes"',text)
            if len(names)!=1:
                raise ValueError((shader,'unknown clip declaration'))
            for line in text.splitlines():
                if names[0] not in line.split():
                    continue
                op=line.split()[0]
                if op not in ('OpName','OpDecorate','OpEntryPoint') and not line.strip().startswith(names[0]+' = OpVariable '):
                    raise ValueError((shader,'clip buffer may be read',line))
            clips+=1
    print('PASS',windows,'windows,',len(draws),'pipelines,',len(shaders),
          'graphics modules restricted to set 0,',clips,'unused mask clip declarations')
    selected = [d for d in observed if 'selected' in d]
    expected = set().union(*(owners[k] for k in indexed))
    if selected:
        for d in observed:
            if ('selected' in d)!=(d['pipeline'] in expected) or d['sets']:
                raise ValueError(('row coverage',d['pipeline']))
        print('PASS selected rows for',len(selected),'indexed draws,',len(indexed),'indexed modules')
    elif indexed:
        print('OPEN indirect table selections in set 0 of intervening modules',sorted(indexed))


if __name__=='__main__':
    inspect(*map(Path,sys.argv[1:]))
