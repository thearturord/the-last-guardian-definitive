# SPDX-License-Identifier: GPL-2.0-or-later
import unittest
from shadow_resize import check


class Resize(unittest.TestCase):
    def setUp(self):
        def row(at, value):
            a = dict(taken=value, lost_views=0, recovery=dict(slots_cleared=0),
                     times=dict(gpu_ours_whole=value, gpu_game_slot0=value,
                                gpu_game_second=0, gpu_game=value))
            return dict(more=dict(log_at=at, one=a, two=a))
        self.rows = [row(0, 1), row(800, 2), row(1200, 3)]
        self.log = (b'm4-resize previous=2048 requested=4096 applied=2048 shortened=1 step=1\n'
                    b'm4-resize previous=2048 requested=4096 applied=4096 shortened=0 step=2\n'
                    b'm4-resize-pass size=4096 slot=0 shortened=0 batches=8\n'
                    b'm4-resize-pass size=4096 slot=1 shortened=0 batches=9\n'
                    b'm4-resize previous=4096 requested=2048 applied=2048 shortened=0 step=24\n'
                    b'm4-resize-pass size=2048 slot=0 shortened=1 batches=1\n'
                    b'm4-resize-pass size=2048 slot=1 shortened=1 batches=1\n')

    def test_round_trip(self):
        self.assertEqual(check(self.log.splitlines(True), self.rows)['deferred'], 1)

    def test_refusals(self):
        for old, new in [(b'batches=8', b'batches=0'), (b'shortened=0 batches=9', b'shortened=1 batches=9'),
                         (b'step=24', b'step=23'), (b'slot=1', b'slot=2')]:
            with self.assertRaises(ValueError):
                check(self.log.replace(old, new).splitlines(True), self.rows)
        with self.assertRaises(ValueError):
            check(self.log.splitlines(True), self.rows[:-1])
        self.rows[-1]['more']['two']['times']['gpu_game'] = 1
        with self.assertRaises(ValueError):
            check(self.log.splitlines(True), self.rows)


if __name__ == '__main__':
    unittest.main()
