# SPDX-License-Identifier: GPL-2.0-or-later
import unittest
from shadow_lifetime import distinct, events, intervals
from occlusion_lifetime import contiguous_bounds


class Shadows(unittest.TestCase):
    def test_alias(self):
        memory = {'1': (8, 10, 4), '2': (8, 14, 4)}
        distinct(memory, [1])
        memory['2'] = (8, 13, 4)
        with self.assertRaises(ValueError):
            distinct(memory, [1])

    def test_layers(self):
        sub = dict(aspectMask='0x2', baseMipLevel=0, levelCount=1, baseArrayLayer=2, layerCount=1)
        row = [1, 2, 3, 'ClearDepthStencilImage', dict(image=1, pRanges=[sub], pDepthStencil=dict(depth=1))]
        self.assertEqual(list(events(row, {1:4})), [(1, 'one2')])
        sub['baseArrayLayer'] = 4
        with self.assertRaises(ValueError):
            list(events(row, {1:4}))

    def test_late_reader(self):
        ops = 'clear draw sample compute compute sample set clear'.split()
        stream = [(i, i//3, op) for i,op in enumerate(ops)]
        self.assertEqual(list(intervals(stream))[0][1][-1][2], 'set')
        del stream[5]
        with self.assertRaises(ValueError):
            list(intervals(stream))
        segments = contiguous_bounds(stream)
        self.assertNotEqual(segments[0], segments[-1])
        for a,b in set(segments):
            self.assertEqual(list(intervals(stream[a:b])), [])

    def test_untracked_writer(self):
        row = [1,2,3,'Dispatch',dict(descriptors=[['STORAGE_IMAGE', 7]])]
        with self.assertRaises(ValueError):
            list(events(row, {7:1}))


if __name__ == '__main__':
    unittest.main()
