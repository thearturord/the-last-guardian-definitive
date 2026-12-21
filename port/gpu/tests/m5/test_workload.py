# SPDX-License-Identifier: GPL-2.0-or-later
import unittest
from workload import pair


class PairedTiming(unittest.TestCase):
    def test_comparability(self):
        a=dict(draws=125,clock=1400,fps=32,other=32)
        self.assertTrue(pair(a,a)['comparable'])
        for key,value in [('draws',100),('clock',1230),('other',49)]:
            b=dict(a)
            b[key]=value
            self.assertFalse(pair(a,b)['comparable'])
            self.assertFalse(pair(b,a)['comparable'])
        self.assertFalse(pair(dict(a,other=66),dict(a,other=66))['comparable'])


if __name__=='__main__':
    unittest.main()
