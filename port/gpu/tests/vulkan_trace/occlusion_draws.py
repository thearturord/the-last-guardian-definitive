#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""What each of the occlusion's three draws covers in a submitted Vulkan stream.

Input: the dynamic-state extract of a trace (one JSON line per vkCmdSet*, vkCmdBeginRendering,
vkCmdBindPipeline and vkCmdDraw, as gfxrecon-convert prints them) and the three pipeline numbers
(half depth, screen occlusion, composite). For every draw of one of them it takes the state in
force in its command buffer and counts the distinct combinations. A draw covers its whole target
when viewport and scissor both hold the render area and nothing can reject a fragment.
"""
import json, re, sys
from collections import Counter, defaultdict

def main():
    path, names = sys.argv[1], {int(a.split('=')[1]): a.split('=')[0] for a in sys.argv[2:]}
    state = defaultdict(dict)   # command buffer -> state name -> args
    bound = {}                  # command buffer -> graphics pipeline
    seen = defaultdict(Counter)
    index = re.compile(rb'^\{"index":(\d+)')
    with open(path, 'rb') as f:
        for raw in f:
            head = raw[:160]
            if b'vkCmdDraw"' in head:
                r = json.loads(raw)['function']['args']
                cb = r['commandBuffer']
                p = bound.get(cb)
                if p in names:
                    s = state[cb]
                    key = {k: s.get(k) for k in sorted(s)}
                    key['draw'] = [r['vertexCount'], r['instanceCount'], r['firstVertex'], r['firstInstance']]
                    seen[p][json.dumps(key, sort_keys=True)] += 1
                continue
            r = json.loads(raw)['function']
            a = r['args']
            cb = a.pop('commandBuffer')
            n = r['name']
            if n == 'vkCmdBindPipeline':
                if a['pipelineBindPoint'].endswith('GRAPHICS'):
                    bound[cb] = a['pipeline']
            elif n == 'vkCmdBeginRendering':
                i = a['pRenderingInfo']
                e = i['renderArea']
                state[cb]['area'] = [e['offset']['x'], e['offset']['y'], e['extent']['width'], e['extent']['height']]
                state[cb]['loads'] = [(c or {}).get('loadOp', '-')[-4:] for c in (i.get('pColorAttachments') or [])] + \
                                     [(i.get(k) or {}).get('loadOp', '-')[-4:] for k in ('pDepthAttachment', 'pStencilAttachment')]
            else:
                short = n[len('vkCmdSet'):]
                if 'faceMask' in a:
                    short += a.pop('faceMask')[-1]
                state[cb][short] = a
    bad = 0
    for p, name in names.items():
        print(f'{name} (pipeline {p}): {sum(seen[p].values())} draws, {len(seen[p])} distinct states')
        for text, count in seen[p].most_common():
            s = json.loads(text)
            vp = (s.get('ViewportWithCount') or s.get('Viewport') or {}).get('pViewports') or [None]
            sc = (s.get('ScissorWithCount') or s.get('Scissor') or {}).get('pScissors') or [None]
            v, c, area = vp[0], sc[0], s.get('area')
            whole = bool(v and c and area) and \
                [v['x'], min(v['y'], v['y'] + v['height']), v['width'], abs(v['height'])] == [0, 0, area[2], area[3]] and \
                [c['offset']['x'], c['offset']['y'], c['extent']['width'], c['extent']['height']] == area
            depth = [(s.get('DepthTestEnable') or {}).get('depthTestEnable'), (s.get('DepthCompareOp') or {}).get('depthCompareOp', '')[len('VK_COMPARE_OP_'):],
                     (s.get('DepthWriteEnable') or {}).get('depthWriteEnable'), (s.get('DepthBoundsTestEnable') or {}).get('depthBoundsTestEnable')]
            stencil = (s.get('StencilTestEnable') or {}).get('stencilTestEnable')
            other = {k: v for k, v in s.items() if k in ('CullMode', 'FrontFace', 'PrimitiveTopology', 'RasterizerDiscardEnable', 'DepthBiasEnable', 'PrimitiveRestartEnable', 'DepthClampEnableEXT', 'DepthClipEnableEXT')}
            # nothing may reject a fragment: no depth test that can fail, no stencil test, no bounds test, no discard of the rasterizer
            rejects = (depth[0] and depth[1] != 'ALWAYS') or stencil or depth[3] or (s.get('RasterizerDiscardEnable') or {}).get('rasterizerDiscardEnable')
            bad += 0 if whole and not rejects else count
            print(f'  x{count}: area {area} viewport {v} scissor {c} whole {whole}')
            print(f'       depth test/compare/write/bounds {depth} stencil test {stencil} loads {s.get("loads")} draw {s["draw"]}')
            print(f'       {json.dumps(other)[:400]}')
    print('PASS: every draw covers its whole target and nothing rejects a fragment' if not bad else f'OPEN: {bad} draws do not cover their target or can reject fragments')
    return 1 if bad else 0

if __name__ == '__main__':
    sys.exit(main())
