# SPDX-License-Identifier: GPL-2.0-or-later
import unittest
from indirect_screen import count, shadow


class Consecutive(unittest.TestCase):
    def test_requires_state(self):
        data=['constants a','draw x arguments R1 at 0','draw y arguments R1 at 24',
              'constants b','draw z arguments R1 at 48','draw u arguments R2 at 72',
              'draw v count 10','draw w arguments R2 at 96','draw v arguments R2 at 144']
        result=count(shadow(data))
        self.assertEqual([result[k] for k in ('draws','indirect','adjacent','same_buffer','contiguous','same_state')],
                         [7,6,4,3,2,1])
