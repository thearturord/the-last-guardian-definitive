# SPDX-License-Identifier: GPL-2.0-or-later
import unittest
from producer_groups import groups, footprint
from versions import Source


class Closure(unittest.TestCase):
    def setUp(self):
        self.s = Source(order=[1,2,3,4], draws={4:1}, uploads={1})
        k = ('mapped',11)
        self.s.uses[1].add((k,0,10,1))
        self.s.uses[2].update([(k,0,11,0),(k,24,32,1)])
        self.s.uses[3].update([(k,24,32,0),(k,40,44,1)])
        self.s.uses[4].add((k,40,44,0))
        self.at = dict.fromkeys(self.s.order,10)

    def test_external_ranges(self):
        def read(frozen=False):
            return footprint(self.s,self.at,{2,3},only_uploads=frozen)
        self.assertEqual(read()['mapped_bytes'],[1,1])
        self.assertEqual(read(True)['mapped_bytes'],[9,9])
        self.s.uses[3].add((('mapped',11),6,30,0))
        self.assertEqual(read(True)['mapped_bytes'],[22,22])
        self.assertEqual(read()['mapped_bytes'],[14,14])
        self.s.unknown.add(1)
        self.assertEqual(read()['mapped_bytes'],[24,24])
        self.at[3]=self.at[4]=11
        self.assertEqual(read()['mapped_bytes'],[11,26])
        self.s.uses[2].add((('image',42),0,1,0))
        self.assertEqual(read()['image_keys'],[0,1])

    def test_partial_upload(self):
        (_,_,pred,missing,direct), = groups(self.s,self.at)
        self.assertEqual((pred,missing,direct),({2,3},{2:{'mapped':1}},{}))
        self.s.uses[1].add((('mapped',11),10,11,1))
        self.assertFalse(next(groups(self.s,self.at))[3])

    def test_count_overwrite(self):
        self.s.uses[3] = {(('mapped',11),27,44,1)}
        self.assertEqual(next(groups(self.s,self.at))[2],{3})
        self.assertEqual(next(groups(self.s,self.at,preserve=True))[2],{2,3})

    def test_new_flip(self):
        self.at[3] = self.at[4] = 11
        self.assertEqual(next(groups(self.s,self.at))[2:],({3},{3:{'mapped':1}},{}))
        self.at[4] = 9
        with self.assertRaises(ValueError):
            list(groups(self.s,self.at))

    def test_opaque_job(self):
        self.s.unknown.add(3)
        self.assertEqual(next(groups(self.s,self.at))[2:],(set(),{},{'mapped':1}))
