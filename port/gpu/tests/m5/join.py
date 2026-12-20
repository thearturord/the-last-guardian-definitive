# SPDX-License-Identifier: GPL-2.0-or-later
"""Join two completed offline test logs by content. Never grant a live release."""
import argparse
import json
from pathlib import Path
import re
from coverage_m5 import inventory


def identity(lines):
    manifest = {}
    for line in lines:
        match = re.fullmatch(r'([0-9a-f]{64})  (/.+)', line)
        if not match:
            continue
        sha, path = match.groups()
        name = Path(path).name
        if name in manifest:
            raise ValueError('repeated manifest entry')
        manifest[name] = sha
    if set(manifest) != {'dataset.json','frames.jsonl','dispatches.jsonl','pieces','libtlggpu.so'}:
        raise ValueError('incomplete run identity')
    return manifest


def linked(meta, upstream, display):
    n, pairs, counts = meta['intervals'],meta['pairs'],meta['counts']
    if (n != 12 or not 0 < pairs < n or meta['missing_upstream'] or
            any(counts.get(k) != n*m for k,m in (
                ('same_camera',1),('lighting_to_forward',1),('forward_attachments',7),
                ('late_shadow_links',2),('fog_boundaries',1),('changed_by_transparency',1)))):
        raise ValueError('incomplete boundary coverage')
    files = identity(upstream)
    if files != identity(display):
        raise ValueError('mixed datasets or libraries')
    # Both scripts run with errexit and re-hash all inputs before their final receipt.
    if upstream[-1:] != ['PASS through both forward lists. The subsequent combined scene remains imported.']:
        raise ValueError('incomplete upstream replay')
    if display[-1:] != [f'PASS {pairs} matched display outputs through HDR. Upstream imports, active UI and scanout excluded.']:
        raise ValueError('incomplete display replay')
    if f'published masks equal {n}/{n}' not in upstream:
        raise ValueError('no published mask proof')
    changes = [s for s in upstream if s.startswith('Recorded commands with native geometry (')]
    if len(changes)!=1 or not re.fullmatch(
            r'Recorded commands with native geometry \(\d+ and \d+ frames\): reference vs raw \d+, \d+, \d+ pixels',changes[0]):
        raise ValueError('missing deferred comparison')
    # Require the additional matched replay for every interval even
    # if some or all published inputs happen to equal the recording.
    def series(log,pattern):
        rows=[tuple(map(int,m.groups())) for s in log if (m:=re.fullmatch(pattern,s))]
        if [r[0] for r in rows]!=list(range(n)):
            raise ValueError('missing or duplicate colour carry')
        return rows
    series(upstream,r'Matched S16 leading (\d+) raw colour pixels (\d+)')
    out=series(upstream,r'Matched S16 sorted (\d+) raw colour pixels (\d+)')
    carry=series(display,r'Carry (\d+) raw (\d+) fog (\d+) secondary (\d+) temporal input (\d+)')
    if out!=[row[:2] for row in carry]:
        raise ValueError('different forward output in downstream test')
    layers=series(display,r'Matched layers (\d+) temporal (\d+) particles (\d+)')
    if n%(n-pairs):
        raise ValueError('unequal burst lengths')
    width=n//(n-pairs)
    expected=[i for i in range(n) if (i+1)%width]
    raw=[(int(m[1]),int(m[2])) for s in display
         if (m:=re.fullmatch(r'Matched HDR reference (\d+) raw (\d+)',s))]
    native=[int(m[1]) for s in display if (m:=re.fullmatch(r'Published display input (\d+)',s))]
    if ([k for k,_ in raw]!=expected or native!=expected or
        any(x>57600 for _,x in raw) or any(row[-1]>57600 for row in carry) or
        display.count(f'M5 HDR: {pairs} reference, {pairs} repeat, {pairs} separate submissions, 57600 texels each')!=2 or
        display.count('PASS one-bit matched HDR control')!=1):
        raise ValueError('missing matched display comparison or control')
    if ([int(m[1]) for s in display if (m:=re.fullmatch(
            r'fog (\d+) exact, erased source changed [1-9]\d* pixels, decal changes \d+',s))]!=list(range(n)) or
            sum(s.startswith('late mask and ') and s.endswith(' indexed draws exact, omission caught')
                for s in display)!=n or f'Temporal {n} exact, history links {pairs}' not in display or
            any(f'control {k} sensitive {n} / {n}' not in display for k in (1,2,3))):
        raise ValueError('missing downstream checks')
    return dict(manifest=files, intervals=n, display_pairs=pairs,
                deferred=changes[0],forward_raw=sum(row[1] for row in out),
                before_temporal_raw=sum(row[-1] for row in carry),
                after_particles_raw=sum(row[-1] for row in layers),hdr_raw=sum(x for _,x in raw),
                hdr_published_differences=0,
                evidence='offline matching on published inputs, no active UI, scanout or live release proof')


if __name__ == '__main__':
    args=argparse.ArgumentParser(description=__doc__)
    args.add_argument('folder',type=Path)
    args.add_argument('library',type=Path)
    args.add_argument('upstream',type=Path)
    args.add_argument('display',type=Path)
    a=args.parse_args()
    verdict=linked(inventory(a.folder,12),a.upstream.read_text().splitlines(),a.display.read_text().splitlines())
    import hashlib
    for name,digest in verdict['manifest'].items():
        with (a.library if name=='libtlggpu.so' else a.folder/name).open('rb') as f:
            if hashlib.file_digest(f,'sha256').hexdigest()!=digest:
                raise ValueError('content changed '+name)
    print(json.dumps(verdict,indent=2))
