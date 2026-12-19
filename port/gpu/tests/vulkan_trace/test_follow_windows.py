# SPDX-License-Identifier: GPL-2.0-or-later
import unittest

from occlusion_lifetime import contiguous_bounds, follow


class FollowWindows(unittest.TestCase):
    def setUp(self):
        self.bounds = contiguous_bounds([[n] for n in (3, 4, 6, 7, 8, 20)])
        self.span = (11, 64, 128)
        self.touched = [[(*self.span, write, True)] for write in (True, False, False, False, True, True)]

    def at(self, first, last=None):
        return follow(self.touched, first, first if last is None else last, self.span, bounds=self.bounds)

    def test_reads_and_writes_stop_at_gap(self):
        self.assertEqual(self.at(0)['readers'], [1])
        self.assertIsNone(self.at(0)['next_writer'])
        self.assertIsNone(self.at(2)['producer'])
        self.assertEqual(self.at(2)['readers'], [3])
        self.assertEqual(self.at(2)['next_writer'], 4)
        self.assertIsNone(self.at(4)['next_writer'])
        self.assertIsNone(self.at(5)['producer'])

    def test_no_chain_across_gap(self):
        with self.assertRaisesRegex(ValueError, 'gap'):
            self.at(1, 2)

    def test_duplicate(self):
        with self.assertRaisesRegex(ValueError, 'repeated'):
            contiguous_bounds([[1], [1]])


if __name__ == '__main__':
    unittest.main()
