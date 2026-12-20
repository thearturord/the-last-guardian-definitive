# SPDX-License-Identifier: GPL-2.0-or-later
import unittest

from handoff import report


class Handoff(unittest.TestCase):
    def setUp(self):
        self.rows = []
        for i in range(2):
            self.rows.extend([
                dict(layer=i, event='fallback', why='injected', draw_count=5, n=i*2),
                dict(layer=i, event='record', ticket=1+i, draw_count=5, n=i*2+1, missing=0),
                dict(layer=i, event='gpu', ns=1200)
            ])

    def test_receipt_and_recovery(self):
        self.assertTrue(report(self.rows, True)['near_active'])
        for index in (0, 2, 3, 5):
            self.assertFalse(report(self.rows[:index]+self.rows[index+1:], True)['near_active'])
        self.rows[0], self.rows[1] = self.rows[1], self.rows[0]
        self.assertFalse(report(self.rows, True)['near_active'])

    def test_bad_evidence(self):
        for i, patch in [(1, dict(missing=1)), (2, dict(ns=0)), (4, dict(ticket=1)),
                         (1, dict(draw_count=0)), (4, dict(n=1)), (1,dict(event='unmeasured'))]:
            rows = self.rows.copy()
            rows[i] = dict(rows[i], **patch)
            with self.assertRaises(ValueError):
                report(rows, True)
        with self.assertRaises(ValueError):
            report(self.rows+[self.rows[-1]], True)


if __name__ == '__main__':
    unittest.main()
