# SPDX-License-Identifier: GPL-2.0-or-later
"""Exercise a freshly built lighting_live binary against damaged capture metadata."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile


def mutate(lines, fault):
    records = [json.loads(s) for s in lines]
    w = next(d['whole'] for d in records if d['program'].endswith('f3d1253d'))
    batch = w['device_borrow']
    spot = next(r for r in batch['rows'] if r[:2] == ['buffer', 6])
    if fault == 'release':
        batch['release'] += 1
    elif fault == 'owner':
        spot[2] += 1
    elif fault == 'stamp':
        spot[3] += 1
    elif fault == 'mapped':
        spot[4] = False
    elif fault == 'type':
        # The mask is sampled by both direct passes and absent from ambient.
        w['images'][5]['as'] = 2
    else:
        raise ValueError(fault)
    return ''.join(json.dumps(r)+'\n' for r in records)


def run(data, lib, binary):
    lines = (data/'dispatches.jsonl').read_text().splitlines()
    for fault in ['release', 'owner', 'stamp', 'mapped', 'type']:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            for name in ['dataset.json', 'frames.jsonl', 'pieces']:
                (root/name).symlink_to(data/name)
            (root/'dispatches.jsonl').write_text(mutate(lines, fault))
            env = dict(os.environ, TLG_USER_DIR=tmp, VK_LOADER_LAYERS_DISABLE='~implicit~',
                       GLIBC_TUNABLES='glibc.rtld.optional_static_tls=4000000')
            result = subprocess.run([binary, root, lib], cwd=binary.parent, env=env, timeout=100,
                                    stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
            if result.returncode != 1 or 'FAIL library packet: unsealed captured device tickets' not in result.stdout:
                raise RuntimeError(f'{fault} did not fail at source validation\n{result.stdout[-800:]}')
            print('caught', fault, flush=True)


if __name__ == '__main__':
    run(*(Path(x).resolve() for x in sys.argv[1:]))
