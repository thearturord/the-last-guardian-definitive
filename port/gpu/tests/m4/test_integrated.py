# SPDX-License-Identifier: GPL-2.0-or-later
"""Negative controls using the same five unmodified log directories as integrated.py."""
from copy import deepcopy
from pathlib import Path
import sys
import unittest

import integrated as m


class Test(unittest.TestCase):
    folders = []

    def setUp(self):
        if not self.folders:
            self.skipTest("requires five saved cave runs")

    def test_incomplete(self):
        _, log, samples = m.read(self.folders[2])
        self.assertGreater(m.integrated(log,samples)['intervals'], 0)
        for group, key, value in [('second','ours_gpu',0),('geometry','game_gpu',1),
                                  ('shadow','ours',0)]:
            altered = deepcopy(samples)
            for r in altered:
                arm = r['more'].get('verdict',{}).get(group)
                if arm:
                    arm[key] = value
            with self.assertRaisesRegex(ValueError, 'joint camera'):
                m.integrated(log,altered)
        for path, replacement in [
                ('more/gbuffer_own/leading_colour/native_gpu/n',0),
                ('more/m4_skin/split',1),('more/late/changed_units',1),
                ('more/conversion/wrong_buffer',1),('more/light_own/raced',1),
                ('others/m4_particles/disagreed',1),('others/m4_fog/ours_whole',0)]:
            altered = deepcopy(samples[-1])
            *prefix, last = path.split('/')
            d = altered
            for key in prefix:
                d = d[key]
            self.assertNotEqual(d[last], replacement)
            d[last] = replacement
            with self.assertRaises(ValueError):
                m.integrated(log,samples[:-1]+[altered])

    def test_restart(self):
        _, log, samples = m.read(self.folders[3])
        self.assertTrue(m.after_restart(log, samples)['supported'])
        with self.assertRaisesRegex(ValueError, 'verified restart'):
            m.after_restart(log.replace(b'blocking overlay ended', b'no confirmation'), samples)

    def test_blind(self):
        _, log, _ = m.read(self.folders[0])
        self.assertTrue(m.paired(log)['supported'])
        with self.assertRaises(ValueError):
            m.paired(log.replace(b'pattern=1', b'pattern=0'))


if __name__ == '__main__':
    Test.folders = list(map(Path,sys.argv[1:]))
    if len(Test.folders)!=5:
        raise SystemExit('expected check fault own reload extent')
    unittest.main(argv=sys.argv[:1])
