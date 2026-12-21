# SPDX-License-Identifier: GPL-2.0-or-later
"""Offline negative controls for the frame microscope."""
from collections import Counter
import random
import unittest

from critical_jobs import access, conflicts, repeats, validate_stamps
from frame_path import holes, split, Tasks
from frame_export import html


class Critical(unittest.TestCase):
    def test_entire_range(self):
        self.assertEqual(access(2,2**62,2**64-1),(2,1,0,2**64-1,0))
        self.assertEqual(access(3,2**63+4,2**63+6),(3,0,4,6,1))

    def test_frontier(self):
        # A partial overwrite must leave both fragments of the old write
        # visible. Adjacent ranges, different handles and read/read are safe.
        uses = {1:[(3,0,1,10,1)],2:[(3,0,2,7,1)],3:[(3,0,7,10,0)],
                4:[(3,0,6,8,0)],5:[(3,1,1,10,1)],6:[(4,0,1,10,1)]}
        self.assertEqual(dict(conflicts(uses,uses)),{
            1:[],2:[(1,'WW')],3:[(1,'WR')],4:[(1,'WR'),(2,'WR')],5:[],6:[]})

    def test_byte_oracle(self):
        rng = random.Random(217)
        uses, truth, seen = {}, {}, {}
        for j in range(1,151):
            l = rng.randrange(16)
            r = rng.randrange(l+1,19)
            w = rng.randrange(2)
            uses[j] = [(1,0,l,r,w)]
            edges = set()
            for b in range(l,r):
                for i,write in seen.get(b,[]):
                    if write or w:
                        edges.add((i,'RW'[write]+'RW'[w]))
                if w:
                    seen[b] = []
                seen.setdefault(b,[]).append((j,w))
            truth[j] = sorted(edges)
        self.assertEqual(dict(conflicts(uses,uses)),truth)

    def test_holes_and_cuts(self):
        seq = [dict(run=l,done=r) for l,r in [(1,6),(2,3),(6,7),(9,11)]]
        self.assertEqual(list(holes(seq)),[(7,9,seq[-1])])
        bins = Counter()
        for l,r,k in split(0,10,9,2,4,8,3):
            bins[k] += r-l
        self.assertEqual(sum(bins.values()),10)
        self.assertEqual(bins['record next batch'],4)
        self.assertEqual(bins['after ioctl'],1)
        self.assertEqual(list(split(5,9,1,2,3,6,2)),[(5,9,'after ioctl')])
        self.assertEqual(list(split(2,3,6,5,7,8,6)),[(2,3,'before flip')])

    def test_join(self):
        rows = [(2,0,4000),(2,4000,8000)]
        validate_stamps(rows,(0,.008))
        with self.assertRaises(ValueError):
            validate_stamps(rows,(0,.009))
        with self.assertRaises(ValueError):
            validate_stamps([(2,0,4100),rows[1]],(0,.008))

    def test_repeat_is_not_identity(self):
        uses = {j:[(1,0,0,8,0)] for j in (1,2,3,4)}
        inputs = {1:[(1,5,8)],2:[(1,0,8)],3:[(1,7,8)],4:[(1,5,8)]}
        rows = [(j,8,7,10) for j in range(1,6)] + [(6,8,0,10)]
        x = repeats(rows,uses,inputs)['00000008']
        self.assertEqual((x['sameGrid'],x['sameRanges'],x['sameSamples']),(4,3,1))

    def test_late_worker_is_not_a_producer(self):
        model = Tasks.__new__(Tasks)
        model.roots = [0]
        model.updates = [{1:dict(name='ComputeFrame',t=3,deps=[2,3,4],jobs=[]),
                          2:dict(name='Earlier',t=0,deps=[],jobs=[(0,1,8)]),
                          3:dict(name='Latest',t=0,deps=[],jobs=[(1,2,9)]),
                          4:dict(name='Unfinished',t=0,deps=[],jobs=[(0,4,7)])}]
        trace = model.at({'ComputeFrame':3},0)
        self.assertEqual(trace[1]['latest'],3)
        self.assertNotIn('latest',trace[4])

    def test_html(self):
        one = dict(summary=dict(library='a',name='</script><img>'))
        self.assertNotIn('</script><img>',html([one]))
        with self.assertRaises(ValueError):
            html([one,dict(summary=dict(library='b'))])


if __name__ == '__main__':
    unittest.main()
