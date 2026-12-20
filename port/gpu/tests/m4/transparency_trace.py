# SPDX-License-Identifier: GPL-2.0-or-later
"""S21 on light11, using the camera anchors of camera_roles and camera_compute.

Join each recorded camera to the *following* temporal draw and SMAA, never
the exposure dispatch in front of that camera. The two bursts have a gap.
The generated plan is the candidate. Only this test opens submitted commands.
"""
from pathlib import Path
import json
import re
import sys
from late_trace import reads, require, stages, target


def blend_states(root, wanted):
    states = {}
    with (root/'states.jsonl').open('rb') as stream:
        for line in stream:
            if b'"vkCreateGraphicsPipelines"' not in line:
                continue
            a = json.loads(line)['function']['args']
            for key, info in zip(a['pPipelines'], a['pCreateInfos'], strict=True):
                if key not in wanted:
                    continue
                blend = info['pColorBlendState']
                attachment, = blend['pAttachments']
                dynamic = info['pDynamicState']['pDynamicStates']
                require(key not in states and attachment['blendEnable'] and not blend['logicOpEnable']
                        and all('COLOR_BLEND' not in state for state in dynamic)
                        and attachment['colorBlendOp'] == attachment['alphaBlendOp'] == 'VK_BLEND_OP_ADD',
                        'unmodelled blend')
                states[key] = [attachment[field+'BlendFactor'].removeprefix('VK_BLEND_FACTOR_')
                               for field in ('srcColor', 'dstColor', 'srcAlpha', 'dstAlpha')]
    require(states.keys() == wanted, 'missing blend')
    return states


def check(plan, actual, states):
    for name in ('full', 'reduced'):
        # firstParticle is a shader constant, not vkCmdDraw's firstInstance.
        expected = [(p[0], p[1], 0, 0, p[3]) for p in plan[name]]
        observed = [(a['vertexCount'], a['instanceCount'], a['firstVertex'], a['firstInstance'], states[a['pipeline']])
                    for a in actual[name]]
        require(expected == observed, f"{name} particle arguments")


def phases_match(plan, phases):
    expanded = [stage for stage in plan['phases']
                for _ in range(len(plan[stage]) if stage in ('full', 'reduced') else 1)]
    return expanded == phases


def inspect(root, modules, plans):
    rows = list(map(json.loads, (root / 'active.jsonl').open()))
    meta = rows.pop()
    require(len(meta['queues']) == 1, 'queue ordering')
    anchors = [i for i, (_, _, _, op, a) in enumerate(rows)
               if op == 'DispatchIndirect' and a['offset'] == 12 and
               sum(x[3] == 'CopyImageToBuffer' for x in rows[max(0, i-49):i]) >= 3]
    refs = [(int(f), int(v)) for f, v in re.findall(
        r'^frame (\d+) camera (\d+) ', (root/'reference.log').read_text(), re.M)]
    require(len(anchors) == len(refs) == len(plans) == 12, 'camera count')
    pipeline_ids = set()
    windows = []
    for frame, i in enumerate(anchors):
        require((plans[frame]['frame'], plans[frame]['camera']) == refs[frame] and
                refs[frame][0] == frame, 'wrong camera')
        limit = anchors[frame+1] if frame+1 < len(anchors) else len(rows)
        draws = []
        for j in range(i+1, limit):
            seq, _, _, op, a = rows[j]
            require(seq == rows[i][0]+j-i, 'gap after lighting')
            if op.startswith('Draw'):
                draws.append((j, a))
            if len(draws) >= 3 and op == 'Dispatch' and all(
                    d.get('vertexCount') == 3 for _, d in draws[-3:]):
                edge, weights, blend = (v[1] for v in draws[-3:])
                if target(edge) in reads(weights) and reads(blend) == [target(weights), *reads(edge)]:
                    break
        else:
            raise ValueError('missing SMAA')
        composite = draws[-4][1]
        scene = target(composite)
        require(scene and composite.get('vertexCount') == 3 and
                len(reads(composite)) == 3, 'missing composite')
        temporal, = [k for k, (_, d) in enumerate(draws[:-4])
                     if len(d['targets']) == 4 and d.get('vertexCount') == 3 and target(d) == scene]
        depth, small_depth, low = reads(composite)
        full_depth = composite['targets'][1][0]
        require(len({scene, depth, small_depth, low, full_depth}) == 5 and
                draws[temporal][1]['targets'][-1][0] == depth, 'composite roles')
        packets = {'full': [], 'reduced': []}
        phases = []
        clears = []
        for _, _, _, op, a in rows[draws[temporal][0]+1:draws[-4][0]+1]:
            if op in ('EndRendering', 'BeginRendering'):
                continue
            if op == 'ClearColorImage':
                require(a['pColor']['float32'] == [0, 0, 0, 1], 'clear colour')
                clears.append(a['image'])
                phases.append('clear-reduced' if a['image'] == low else 'clear-small')
                continue
            require(op == 'Draw', 'unexpected command')
            if a is composite:
                phases.append('composite')
                require(a['dynamic']['color'] == [7] and a['instanceCount'] == 1, 'composite state')
                continue
            if a['vertexCount'] == 3:
                phases.append('reduce')
                require(reads(a) == [depth] and target(a) == small_depth and
                        a['dynamic']['depth'] and a['instanceCount'] == 1, 'missing depth reduction')
                continue
            lane = 'full' if target(a) == scene else 'reduced'
            dest, z = (scene, full_depth) if lane == 'full' else (low, small_depth)
            require(a['targets'] == [[handle, 'LOAD', 'STORE'] for handle in (dest, z, z)]
                    and a['dynamic']['color'] == [15] and not a['dynamic']['depth']
                    and not a['dynamic']['stencil'], 'particle attachment state')
            packets[lane].append(a)
            pipeline_ids.add(a['pipeline'])
            phases.append(lane)
        require(phases_match(plans[frame], phases), 'phase order')
        require(len(clears) == 2 and clears[0] == low and clears[1] not in {scene, low, full_depth, depth, small_depth},
                'missing target clear')
        for name in ('reduce', 'clear-reduced', 'clear-small', 'composite'):
            spoiled = phases.copy()
            spoiled.remove(name)
            require(not phases_match(plans[frame], spoiled), f'missed omitted {name}')
        pipeline_ids.add(composite['pipeline'])
        windows.append((packets, composite))
    shaders = stages(root, modules, pipeline_ids)
    states = blend_states(root, pipeline_ids)
    particle_programs = {'74550d18', '6a26e324', '65f4cc27', '142b27b9', '6844257e',
                         'e21ee1c4', '93ea9f9b', 'c5bc7463', 'f177f3ce', '9ff45fe1',
                         '2e3a98ae', 'c9f0070d', '148697ae'}
    count = raw = 0
    controls = 4*len(windows)
    for p, (packets, composite) in zip(plans, windows, strict=True):
        require(shaders[composite['pipeline']] == ['1568d230', '94f7606f'], 'upscale program')
        require(states[composite['pipeline']] == p['composite'], 'composite blend')
        check(p['ties'], packets, states)
        try:
            check(p, packets, states)
            raw += 1
        except ValueError:
            pass  # Scene order varies within ties. No picture equivalence follows.
        for lane, draws in packets.items():
            require(draws, 'empty expected layer')
            require(all(shaders[a['pipeline']][0] in particle_programs for a in draws), 'foreign vertex program')
            count += len(draws)
            for corrupted in (draws[:-1], [dict(draws[0], pipeline=composite['pipeline']), *draws[1:]],
                              [dict(draws[0], instanceCount=draws[0]['instanceCount']+1), *draws[1:]],
                              [dict(draws[0], firstInstance=1), *draws[1:]]):
                try:
                    check(p['ties'], {**packets, lane: corrupted}, states)
                except ValueError:
                    controls += 1
                else:
                    raise ValueError('missed lost draw, wrong blend or instance arguments')
    print(f"Argument order exact {raw}/{len(windows)} raw, {len(windows)}/{len(windows)} with published ties."
          f" {count} strips, {controls} controls. No picture verdict.")


if __name__ == '__main__':
    inspect(Path(sys.argv[1]), Path(sys.argv[2]), list(map(json.loads, Path(sys.argv[3]).read_text().splitlines())))
