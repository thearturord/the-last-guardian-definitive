# SPDX-License-Identifier: GPL-2.0-or-later
import unittest
from private_lighting import review


class LightingTest(unittest.TestCase):
    def setUp(self):
        self.rows=[
            'light-check refused=1 reason=pipeline warmup',
            'light-check serial=2 control=0 stages=0,0,0 first=57600,57600,57600 timeline=11,11,11',
            'light-check serial=3 control=1 stages=0,0,105 first=57600,57600,1 timeline=12,12,12']

    def test_complete(self):
        self.assertEqual(review(self.rows)['status'],'PASS')
        self.assertEqual(review(self.rows[:2])['status'],'OPEN')
        self.assertEqual(review(self.rows[2:])['status'],'OPEN')

    def test_refuse(self):
        for changed in [self.rows[1], self.rows[1].replace('11,11,11','0,0,0'),
                        self.rows[1].replace('57600','0'), 'VUID-error']:
            with self.assertRaises(ValueError):
                review(self.rows+[changed.replace('serial=2','serial=4') if changed!=self.rows[1] else changed])

    def test_damage(self):
        changed=self.rows[1].replace('0,0,0','1,0,0').replace('57600','3',1)
        self.assertEqual(review([changed,self.rows[2]])['status'],'FAIL')
        self.assertEqual(review([self.rows[1].replace('control=0','control=1')])['status'],'FAIL')
