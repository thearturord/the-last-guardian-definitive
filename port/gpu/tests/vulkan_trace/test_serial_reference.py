# SPDX-License-Identifier: GPL-2.0-or-later
import unittest
from serial_reference import review


def pair(light, control):
    k = f'light={light} seq={1+control} control={control}'
    return [f'serial-engine entry=01c74a00 {k} frame=12 scanned=1 steps=2 missing={1-control} '
            f'unknown={1-control} ambiguous=0 incomplete=0 compared=1 reason=none',
            f'serial-depth {k} exact={1-control} pixels={control} active=10']


class SerialTest(unittest.TestCase):
    def setUp(self):
        self.rows = pair(0,0)+pair(0,1)+pair(1,0)+pair(1,1)

    def test_interleaving(self):
        self.assertEqual([r['status'] for r in review(self.rows[::-1])],['PASS','PASS'])

    def test_missing(self):
        self.assertEqual(review(self.rows[:-1])[1]['status'],'OPEN')
        self.assertEqual(review(self.rows[2:])[0]['status'],'OPEN')
        self.assertEqual(review(self.rows[4:])[0]['status'],'OPEN')

    def test_duplicate(self):
        with self.assertRaises(ValueError):
            review(self.rows*2)

    def test_depth(self):
        self.rows[1]=self.rows[1].replace('exact=1 pixels=0','exact=0 pixels=1')
        self.assertEqual(review(self.rows)[0]['status'],'FAIL')

    def test_unplanned(self):
        self.rows[0]=self.rows[0].replace('compared=1 reason=none',
            'fallback=1 observed=1 compared=0 reason=unplanned')
        r=review(self.rows)[0]
        self.assertEqual((r['status'],r['ordinary'],r['restored']),('OPEN',0,1))
        self.rows[1]=self.rows[1].replace('exact=1 pixels=0','exact=0 pixels=2')
        self.assertEqual(review(self.rows)[0]['status'],'FAIL')
        with self.assertRaises(ValueError):
            review([s.replace('observed=1','observed=0') for s in self.rows])

    def test_versions(self):
        self.rows[1]=self.rows[1].replace('exact=1 pixels=0','exact=0 pixels=1')
        self.rows.extend(['version-draw seq=1 object=a material=b section=1 from=10 to=20 light=0',
                          'version-test seq=1 examined=3 changed=1 ambiguous=0 light=0',
                          'serial-version light=0 seq=1 exact=1'])
        self.assertEqual(review(self.rows)[0]['material_reproduced'],[[1,12,1,1]])
        for i in (-1,-2,-3):
            broken=self.rows.copy()
            del broken[i]
            self.assertEqual(review(broken)[0]['status'],'FAIL')

    def test_control(self):
        self.rows[3]=self.rows[3].replace('exact=0 pixels=1','exact=1 pixels=0')
        self.assertEqual(review(self.rows)[0]['status'],'FAIL')

    def test_warm(self):
        self.rows[0]=self.rows[0].replace('unknown=1 ambiguous=0','unknown=0 ambiguous=1')
        self.assertEqual(review(self.rows)[0]['status'],'OPEN')

    def test_declined_reference(self):
        self.rows[0] = self.rows[0].replace('compared=1 reason=none','compared=0 reason=native-refused')
        del self.rows[1]
        r = review(self.rows)[0]
        self.assertEqual((r['status'],r['unknown_steps']['native-refused']),('OPEN',1))

    def test_unknown_scan(self):
        self.rows[2] = self.rows[2].replace('scanned=1','scanned=0')
        self.assertEqual(review(self.rows)[0]['status'],'OPEN')

    def test_wrong_entry(self):
        with self.assertRaises(ValueError):
            review([s.replace('01c74a00','worker') for s in self.rows])
