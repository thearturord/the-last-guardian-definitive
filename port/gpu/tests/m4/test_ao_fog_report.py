# SPDX-License-Identifier: GPL-2.0-or-later
import copy
import unittest
from ao_fog_report import SITES, GPU, delta


class Recovery(unittest.TestCase):
    def test_exact_suffix(self):
        for key, sites in SITES.items():
            a = dict(mode='own', live=True, ours_whole=2, refused={}, gpu={})
            for name in ('ours', 'game', 'dropped'):
                a[name] = dict.fromkeys(sites, 0)
            for name in GPU[key]:
                a['gpu'][name] = dict(ours_n=0, game_n=0)
            b = copy.deepcopy(a)
            b['ours_whole'] += 40
            for i, site in enumerate(sites):
                b['refused'][site + ':exercise_discard'] = 2
                b['game'][site] = 2 * (1 + i)
                b['ours'][site] = 40 + 2 * len(sites) - b['game'][site]
                if site in GPU[key]:
                    b['gpu'][site] = dict(ours_n=40, game_n=2)
            self.assertEqual(delta(a, b, key, True, True), [2] * len(sites))
            for site in sites:
                for change in (-1, 1):
                    bad = copy.deepcopy(b)
                    bad['game'][site] += change
                    with self.assertRaisesRegex(ValueError, 'handback'):
                        delta(a, bad, key, True, True)
                if site in GPU[key]:
                    bad = copy.deepcopy(b)
                    bad['gpu'][site]['game_n'] = 0
                    with self.assertRaisesRegex(ValueError, 'fallback timestamp'):
                        delta(a, bad, key, True, True)


if __name__ == '__main__':
    unittest.main()
