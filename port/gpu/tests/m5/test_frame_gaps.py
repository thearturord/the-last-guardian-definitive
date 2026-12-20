# SPDX-License-Identifier: GPL-2.0-or-later
import random
from tempfile import TemporaryDirectory
from pathlib import Path
import unittest

import frame_gaps as fg


class FrameGaps(unittest.TestCase):
    def test_pulses(self):
        rng = random.Random(123)
        pulses = [20*i+rng.uniform(-3,3) for i in range(165)]
        switches = [t+4532.10+rng.uniform(-.009,.009) for t in pulses[10:-10]]
        switches[27] += .75
        result = fg.align(pulses, switches)
        self.assertAlmostEqual(result['offset_ms'],4532.1,delta=.003)
        self.assertEqual(result['matches'],144)
        with self.assertRaises(ValueError):
            fg.align(pulses,[t+rng.uniform(-3,3) for t in switches])
        with self.assertRaises(ValueError):
            fg.align(pulses,[t+(.07 if i>70 else 0) for i,t in enumerate(switches)])

    def test_periodic_is_ambiguous(self):
        with self.assertRaisesRegex(ValueError,'ambiguous'):
            fg.align(range(150), range(30,140))

    def test_intersections(self):
        first = [(1,3),(4,6),(8,10)]
        second = [(1,5),(2,7),(9,12)]
        spans = fg.concurrent(first,second)
        self.assertEqual(fg.overlap(0,12,spans),5)
        self.assertEqual(fg.overlap(2,5,spans),2)

    def test_holes(self):
        intervals = [(0,4,{'cs':3},'post1'), (6,10,{'cs':4},'head')]
        row = fg.partition(1,8,intervals,[(0,2),(1,3),(5,7)])
        self.assertEqual(row['empty'],5)
        self.assertEqual(row['other_ring_or_client'],3)
        self.assertEqual(row['wait_post1'],2)
        self.assertEqual(row['wait_head'],0)
        self.assertEqual(row['after_ioctl'],3)
        with self.assertRaisesRegex(ValueError,'overlapping'):
            fg.partition(0,20,intervals*2,[])

    def test_incomplete(self):
        with TemporaryDirectory() as root:
            path = Path(root)/'sample'
            path.write_text('CPU: 2 [LOST 3 EVENTS]\n')
            with self.assertRaisesRegex(ValueError,'events lost'):
                fg.kernel(path,{'threads':{}})
        jobs = {('a',str(i)):dict(thread='vkb:Record1',tid=42,cs=i,done=i+1)
                for i in [3,5]}
        with self.assertRaisesRegex(ValueError,'missing fence'):
            fg.link(jobs,{'threads':{'42':'vkb:Record1'}},{},{})
