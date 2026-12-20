# SPDX-License-Identifier: GPL-2.0-or-later
"""Diagnostic driver for pace.py. Requires the laptop's fixed 3s capture helper."""
import json
import random
import subprocess
import threading
import time

import pace
from common import get, text


class Capture:
    def begin(self, proc):
        self.data = {'pid': int(proc.name), 'threads': {}}
        for path in (proc / 'task').glob('*/comm'):
            try:
                self.data['threads'][path.parent.name] = path.read_text().strip()
            except FileNotFoundError:
                pass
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
        self.data['query'] = get('query_trace')
        (pace.folder / 'gap.json').write_text(json.dumps(self.data))
        if self.data.get('rc') != 0:
            raise RuntimeError('kernel capture failed')


if __name__ == '__main__':
    pace.main(Capture())
