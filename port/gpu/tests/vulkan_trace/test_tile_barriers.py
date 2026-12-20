# SPDX-License-Identifier: GPL-2.0-or-later
import unittest
from tile_barriers import inspect, sources, dispatch, ALL, COMPUTE, WRITE, READ


class TileTest(unittest.TestCase):
    def test_dependency(self):
        def mask(src, dst, access, read):
            return sources(dict(srcStageMask=src, dstStageMask=dst, srcAccessMask=access, dstAccessMask=read))
        self.assertTrue(mask(ALL, ALL, WRITE, READ))
        self.assertTrue(mask(COMPUTE, 2, 64, 1))
        for bad in ((2, ALL, WRITE, READ), (ALL, COMPUTE, WRITE, READ),
                    (ALL, ALL, READ, READ), (ALL, ALL, WRITE, WRITE)):
            self.assertFalse(mask(*bad))

    def test_pairs(self):
        d = dispatch([('STORAGE_BUFFER',7,8,24),('STORAGE_BUFFER',8,0,7680)],
                     dict(groupCountX=10,groupCountY=6,groupCountZ=1))
        events=[(2,1,*d),(2,1,'barrier',(True,)),(2,1,'indirect',(7,20)),(2,2,'indirect',(7,8))]
        self.assertEqual(inspect(events)['events']['cross_submit'],1)
        self.assertEqual(inspect(events[:1]+events)['events']['before_first_consumer'],1)
        with self.assertRaises(ValueError):
            inspect(events+events[:1]+events)
        for i in range(len(events)):
            with self.assertRaises((ValueError,RuntimeError,AssertionError)):
                inspect(events[:i]+events[i+1:])
        for q,p in [(3,(7,8)),(2,(8,8)),(2,(7,20)),(2,(7,4))]:
            with self.assertRaises((ValueError,RuntimeError,AssertionError)):
                inspect(events[:3]+[(q,2,'indirect',p)])

if __name__ == '__main__':
    unittest.main()
