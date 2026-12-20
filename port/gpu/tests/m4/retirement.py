# SPDX-License-Identifier: GPL-2.0-or-later
"""M4 evidence for the conversion, presenter and pending host imports.
A sample proves only the reported completed prefix. Never infer completion
from a queued flip, command count or the current frame number.
"""
import argparse
import json
from pathlib import Path


def require(value, message):
    if not value:
        raise ValueError(message)


def verify(rows):
    seen = [r for r in rows if r['more'].get('conversion', {}) and
            r['more']['conversion']['published'] and r['more'].get('presenter')]
    require(len(seen) >= 2, 'missing presenter evidence')
    last = {}
    for r in seen:
        c = r['more']['conversion']
        require(c['enabled'], 'switch off')
        for k in ('published', 'acquired', 'sample_completed', 'frame_submitted', 'fence_completed'):
            require(c[k] >= last.get(k, 0), 'counter reset '+k)
        for k in ('wrong_buffer', 'replaced', 'unavailable', 'skipped'):
            require(c[k] == 0, 'unpaired conversion '+k)
        last = c
    triangles = seen[-1]['post']['triangles']
    # /stats publishes registry, frame and draw reports on independent
    # intervals. Check the same completed prefix in each, never assume
    # that the most recent records have the same timestamp.
    for r in seen:
        t = r['post']['triangles']
        require(t['offered'][3] == t['issued'][3], 'non-native conversion')
    prefix = min(last['sample_completed'], last['fence_completed'], triangles['gpu'][3])
    require(prefix > seen[0]['more']['conversion']['published'], 'no confirmed interval')
    require(0 < triangles['gpu'][3] <= triangles['issued'][3], 'no conversion timing')
    require(last['published'] >= last['acquired'] > 0, 'missing conversion handoff')
    require(last['acquired'] >= last['sample_completed'] > 0, 'missing source completion')
    require(last['acquired'] >= last['frame_submitted'] >= last['fence_completed'] > 0, 'missing fence')
    require(seen[-1]['more']['presenter']['frames_shown'] >= last['fence_completed'], 'no matching flips')
    for key in ('published', 'sample_completed', 'fence_completed'):
        require(last[key] > seen[0]['more']['conversion'][key], 'no progress '+key)
    return dict(observed=len(seen), counters=last, native_gpu=triangles['gpu'][3],
                confirmed_prefix=prefix, unconfirmed=last['published']-prefix)


def audit(rows):
    samples = [r['more']['late'] for r in rows if r['more'].get('late')]
    require(len(samples) >= 2 and samples[-1]['on'], 'no late audit')
    a = samples[-1]
    require(a['checked'] > samples[0]['checked'] and a['ranges_hashed'] and a['bytes_hashed'], 'no pending imports sampled')
    require(not a['changed_units'] and not a['changed_ranges'], 'in-flight memory changed')
    return {k:a[k] for k in ('units','units_reading_in_place','checked','ranges_hashed','bytes_hashed',
                              'ranges_too_large','unreadable','dropped','changed_units')}


if __name__ == '__main__':
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument('folder', type=Path)
    cli.add_argument('--late-only', action='store_true')
    args = cli.parse_args()
    base = args.folder
    log = (base / (base.name+'.log')).read_text(errors='replace').lower()
    require(not any(tag in log for tag in ('fault: exception','assertion failed','device lost','devicelost',
                                            'gpu reset','vuid-')), 'fault in run')
    data = [json.loads(s) for s in (base / 'samples.jsonl').read_text().splitlines()]
    if not args.late_only:
        print(json.dumps(verify(data)))
    print(json.dumps(audit(data)))
