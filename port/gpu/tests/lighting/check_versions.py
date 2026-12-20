# SPDX-License-Identifier: GPL-2.0-or-later
"""Focused offline check in tlg-dev. Does not read or issue launch stamps."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import time


def digest(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('dataset', type=Path)
    parser.add_argument('library', type=Path)
    parser.add_argument('output', type=Path, help='new directory for log and result.json')
    args = parser.parse_args()
    here = Path(__file__).resolve().parent
    data, lib = args.dataset.resolve(), args.library.resolve()
    result = dict(scope='offline registry only', dataset=data.name,
                  frames_sha256=digest(data/'frames.jsonl'), library_sha256=digest(lib),
                  status='FAIL', launch_stamp=False)
    args.output.mkdir()
    env = dict(os.environ, TLG_LIGHT_PUBLISH='1', TLG_VKB_CHANGED_MIN='4096')
    for key in ('BUILT', 'CORRUPT', 'TLG_REPLAY_CHAIN'):
        env.pop(key, None)
    start = time.monotonic()
    log = args.output/'registry.log'
    with log.open('wb') as stream:
        run = subprocess.run(['bash', here/'registry.sh', data, lib], env=env,
                             stdout=stream, stderr=subprocess.STDOUT)
    raw = log.read_text(errors='replace')
    checks = re.findall(r'^PASS registry (\d+) checks, 0 failed$', raw, re.M)
    result.update(seconds=round(time.monotonic()-start, 2), exit_code=run.returncode,
                  log_sha256=digest(log), checks=int(checks[0]) if len(checks)==1 else None)
    if (run.returncode == 0 and (result['checks'] or 0) >= 109 and
            not re.search('^FAIL', raw, re.M) and digest(lib)==result['library_sha256']):
        result['status']='PASS'
    report = json.dumps(result, indent=2)
    (args.output/'result.json').write_text(report+'\n')
    print(report)
    return int(result['status']!='PASS')


if __name__ == '__main__':
    raise SystemExit(main())
