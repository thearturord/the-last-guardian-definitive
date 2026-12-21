# SPDX-License-Identifier: GPL-2.0-or-later
"""Diagnostic driver for the existing M5 timepace launch. No change to release.

Use with TLG_M5_RENDER_SAMPLER set, not in an FPS benchmark. Level 0
collects only the base timing streams. Level 1 adds job and pass detail.
Level 2 also timestamps draws and can run out of space.
"""
import json
import os
import time
import pace
import gap_capture
from common import get


class Detailed(gap_capture.Capture):
    def receipt(self, key):
        first = time.monotonic_ns()
        layer = get('m4_s21')
        last = time.monotonic_ns()
        self.snapshots[key] = dict(start=first, end=last, particles=layer,
                                   lane=get('query_lane')['lane'])

    def begin(self, proc):
        self.depth = int(os.getenv('TLG_FRAME_DETAIL', '0'))
        if self.depth not in (0, 1, 2):
            raise ValueError('bad detail level')
        if not os.getenv('TLG_M5_RENDER_SAMPLER'):
            raise RuntimeError('frame analysis requires render samples')
        self.pair = os.getenv('TLG_PARTICLE_CROSSOVER')
        if self.pair and (self.depth or self.pair not in ('01','10')):
            raise ValueError('timing-only crossover must be 01 or 10')
        if self.depth:
            if get('coord_trace')['armed'] or get('gpu_costs')['level']:
                raise RuntimeError('another capture is active')
            if get(f'gpu_costs?level={self.depth}')['level'] != self.depth:
                raise RuntimeError('no timestamps')
            # Bound memory and end tracing before the dump. First/last jobs
            # can cross the arming boundaries, so only use full interior frames.
            if not get('coord_trace?frames=46&events=3000000')['armed']:
                raise RuntimeError('no dependencies')
        if self.pair:
            import particle_windows
            particle_windows.select(get, int(self.pair[0]))
            self.snapshots = {}
            self.receipt('a0')
        super().begin(proc)

    def middle(self):
        super().middle()
        if self.pair:
            import particle_windows
            self.receipt('a1')
            particle_windows.select(get, int(self.pair[1]))
            self.receipt('b0')

    def finish(self):
        super().finish()
        if self.pair:
            import particle_windows
            self.receipt('b1')
            record = dict(pair=self.pair, snapshots=self.snapshots)
            (pace.folder/'crossover.json').write_text(json.dumps(record))
            for letter,arm in zip('ab',self.pair):
                particle_windows.check(self.snapshots[letter+'0'],self.snapshots[letter+'1'],int(arm))
        if not self.depth:
            return
        get('gpu_costs?level=0')
        time.sleep(.15)
        status = get('coord_trace')
        if status['armed'] or status['dropped'] or not status['events']:
            raise RuntimeError('incomplete coordination trace')
        jobs = get('coord_trace?dump=1&name=frame_jobs')
        gpu = get('gpu_costs?dump=1&name=frame_gpu')
        if (jobs['dropped'] or jobs['events'] != status['events'] or not gpu['complete']
                or not gpu['rows'] or gpu['lost'] or gpu['no_room']):
            raise RuntimeError('truncated job or GPU trace')
        (pace.folder / 'detail.json').write_text(json.dumps(dict(
            run=pace.folder.name, depth=self.depth, jobs=jobs, gpu=gpu)))


if __name__ == '__main__':
    pace.main(Detailed())
