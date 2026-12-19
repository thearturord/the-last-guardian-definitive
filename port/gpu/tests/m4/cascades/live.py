# SPDX-License-Identifier: GPL-2.0-or-later
"""Validate S1 input/depth pairings. A clear followed by no depth changes
does not establish any coverage of caster geometry. A restored layer
requires a separate comparison against the cache texture."""
import argparse
import json
from pathlib import Path

# native_vkb_stream.cpp Hash64 on 2048**2 D32 floats, in 64-bit words.
CLEAR = {2:1600641834485089155, 3:2599222487558194051}

def judge(report):
    failures=[]
    active=set()
    changed=set()
    retained=set()
    restored=set()
    seen=set()
    if not report.get('on') or not report.get('sequence_equal') or report.get('sequence_different',1) or report.get('unsupported',1):
        failures.append('missing or inconsistent sequence')
    slots=report['slots']
    if len(slots)!=4:
        failures.append('missing layer')
    for index,s in enumerate(slots):
        if any(s[k] for k in ('differ','cache_view_missing','cache_lookup_missing')):
            failures.append('layer '+str(index))
    for sample in report['depth_samples']:
        layer,kind=sample['layer'],sample['initial']
        key=(sample['frame'],layer)
        if layer not in range(4) or key in seen or not sample['target'] or 'failure' in sample or kind not in (1,2,3,4):
            failures.append(sample)
            continue
        seen.add(key)
        d=sample['depth']
        if d['texels'] != 2048**2 or not 0<=d['changed']<=d['texels'] or (d['before']==d['after'])!= (d['changed']==0):
            failures.append(sample)
        if kind in CLEAR and d['before']!=CLEAR[kind]:
            failures.append(dict(frame=key[0],layer=layer,wrong_clear=d['before']))
            continue
        if sample['z']:
            if not sample.get('count') or len(sample.get('matrix',[]))!=16 or not any(sample['matrix']) or kind not in (2,3):
                failures.append(sample)
                continue
            active.add(layer)
            if not d['changed']:
                continue
            changed.add(layer)
        elif kind==1:
            if d['changed']:
                failures.append(sample)
            retained.add(layer)
        elif kind==4:
            restored.add(layer)
        elif d['changed']:
            failures.append(sample)
    return dict(pairs=len(seen), active=sorted(active), visible=sorted(changed),
                retained=sorted(retained), restored=sorted(restored), invalid=failures)

if __name__=='__main__':
    a=argparse.ArgumentParser(description=__doc__)
    a.add_argument('zpassgen',type=Path)
    result=judge(json.loads(a.parse_args().zpassgen.read_text())['render_scene']['m4_cascade_requests'])
    print(json.dumps(result))
    raise SystemExit(int(bool(result['invalid'] or not result['pairs'] or len(result['visible'])!=4)))
