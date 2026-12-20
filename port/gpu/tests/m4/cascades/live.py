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

def compare(report, reference, exercise=False):
    """Match only identical input fingerprints. Report the rest as uncovered."""
    checks = judge(report)
    errors = checks['invalid']
    counts = report['native_clear']
    if (not counts['accepted'] or counts['refused'] or
            bool(counts['discarded']) != exercise or len(counts['layers']) != 4):
        errors.append("clear coverage")
    submitted = 0
    for layer in counts['layers']:
        if not (layer['recorded'] == layer['submitted'] > 0 and
                0 < layer['last'] <= counts['completed']):
            errors.append(layer)
        submitted += layer['submitted']
    if submitted != counts['accepted']:
        errors.append("clear retirement")
    def key(s):
        return s["layer"], s["initial"], s["count"], tuple(s["matrix"])
    refs = {}
    if judge(reference)['invalid']:
        errors.append('bad reference')
    for s in reference['depth_samples']:
        if s['z'] and not s.get('native_clear'):
            refs.setdefault(key(s),set()).add(s["depth"]["after"])
    tested, native = set(),set()
    unequal = 0
    for s in report["depth_samples"]:
        if s["native_clear"] and s["initial"] not in CLEAR:
            errors.append("cleared preserved layer")
        if not s['z'] or not s['native_clear']:
            continue
        native.add(s['layer'])
        if len(refs.get(key(s),())) == 1:
            if s['depth']['after'] in refs[key(s)]:
                tested.add(s["layer"])
            else:
                unequal += 1
    # A matrix and count alone do not identify a pose. These cross-run
    # comparisons are supporting evidence only, never a same-frame oracle.
    checks.update(native=sorted(native), matching_hash=sorted(tested), unmatched_hashes=unequal)
    if not exercise and len(native)!=4:
        errors.append('no native clear sample on every layer')
    return checks

def casters(lines):
    layers=[0]*4
    ties=0
    for line in lines:
        if 'S1-plan ' not in line:
            continue
        row=dict(item.split('=',1) for item in line.split('S1-plan ')[1].split() if '=' in item)
        if ('refused' in row or not all(row.get(k)=='1' for k in ('ordered','own','set')) or
                row.get('raw') not in ('0','1') or row['original']!=row['selected'] or
                int(row['layer']) not in range(4)):
            raise ValueError(f'not a complete takeover {row}')
        layers[int(row['layer'])]+=1
        ties+=row['raw']=='0'
    if not all(layers):
        raise ValueError('incomplete directional coverage')
    return dict(selected=layers, imported_ties=ties)


if __name__=='__main__':
    a=argparse.ArgumentParser(description=__doc__)
    a.add_argument('zpassgen',type=Path)
    a.add_argument('--reference',type=Path)
    a.add_argument('--caster-log',type=Path)
    a.add_argument('--exercise',action='store_true')
    args=a.parse_args()
    def read(path):
        return json.loads(path.read_text())['render_scene']['m4_cascade_requests']
    data=read(args.zpassgen)
    result=compare(data, read(args.reference),args.exercise) if args.reference else judge(data)
    if args.caster_log:
        with args.caster_log.open(errors='replace') as f:
            result.update(casters(f))
    print(json.dumps(result))
    raise SystemExit(int(bool(result['invalid'] or not result['pairs'] or len(result['visible'])!=4)))
