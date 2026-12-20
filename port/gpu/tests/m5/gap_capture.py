# SPDX-License-Identifier: GPL-2.0-or-later
"""Diagnostic driver for pace.py. Requires the laptop's fixed 3s capture helper."""
import json
import os
from pathlib import Path
import random
import subprocess
import threading
import time

import pace
from common import get, text


def pass_counts():
    zpass = get('zpassgen') or {}
    return {'s21': get('m4_s21'), 'wet': {k:v for k,v in zpass.items() if 'wet' in k}}


class Capture:
    def begin(self, proc):
        self.data = {'pid': int(proc.name), 'threads': {}}
        for path in (proc / 'task').glob('*/comm'):
            try:
                self.data['threads'][path.parent.name] = path.read_text().strip()
            except FileNotFoundError:
                pass
        self.profilers = {}
        if os.getenv('TLG_M5_RENDER_SAMPLER'):
            self.data['pass_start'] = pass_counts()
            helper = Path(os.environ['TLG_M5_RENDER_SAMPLER']).resolve(strict=True)
            period = int(os.getenv('TLG_M5_SAMPLE_US', '191'))
            self.data['period_us'] = period
            # The process can have two threads called ps4render. Only the
            # submitter (identified offline by SubmitFlip) counts in the result.
            executable = [line for line in (proc/'maps').read_text().splitlines()
                          if 'x' in line.split()[1]]
            (pace.folder/'cpu.maps').write_text('\n'.join(executable))
            for tid,name in self.data['threads'].items():
                if name == 'ps4render':
                    with (pace.folder/f'cpu-{tid}.bin').open('xb') as f:
                        self.profilers[tid] = subprocess.Popen(
                            [str(helper), tid, str(period)], stdout=f)
            if not self.profilers:
                raise RuntimeError('no render threads')
        get('query_trace?reset=1')
        self.data['arm'] = text('timeline_capture?seconds=5&tag=' + pace.folder.name)
        self.thread = threading.Thread(target=self.sample)
        self.thread.start()

    def sample(self):
        time.sleep(.25)
        helper = pace.folder.parents[2] / 'bazzite-tools/bin/tlg-capture'
        rng = random.Random(4809)
        self.data.update(tid=threading.get_native_id(), pulses=[])
        with subprocess.Popen([str(helper)], stdout=subprocess.PIPE,
                              stderr=subprocess.PIPE, text=True) as child:
            for _ in range(190):
                if child.poll() is not None:
                    break
                delay = rng.uniform(.010, .032)
                start = time.monotonic_ns()
                time.sleep(delay)
                self.data['pulses'].append((start, time.monotonic_ns()))
            out, err = child.communicate(timeout=10)
            self.data.update(kernel=out.strip(), error=err, rc=child.returncode)

    def middle(self):
        self.data['head'] = pace.meters()['head']

    def finish(self):
        self.thread.join()
        if self.profilers:
            self.data['pass_end'] = pass_counts()
        self.data['cpu_rc'] = {tid:child.wait(timeout=5)
                               for tid,child in self.profilers.items()}
        self.data['query'] = get('query_trace')
        (pace.folder / 'gap.json').write_text(json.dumps(self.data))
        if any(self.data['cpu_rc'].values()):
            raise RuntimeError('render sampling failed')
        if self.data.get('rc') != 0:
            raise RuntimeError('kernel capture failed')


if __name__ == '__main__':
    pace.main(Capture())
