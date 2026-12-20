# SPDX-License-Identifier: GPL-2.0-or-later
import unittest

from skin_windows import audit, compare_baseline, windows


class SkinWindows(unittest.TestCase):
    def setUp(self):
        self.memory = {str(k): (4, k * 64, 64) for k in range(1, 7)}
        self.memory['7'] = self.memory['5']  # Same storage, another object.
        self.programs = {11: 'b5a91460'}
        self.producer = [10, 1, 40, 'Dispatch', {
            'pipeline': 11, 'sets': [], 'descriptors': [
                ('STORAGE_BUFFER', k, 0, 64) for k in range(1, 7)]}]
        self.draw = [11, 2, 20, 'Draw', {
            'sets': [42], 'descriptors': [('STORAGE_BUFFER', 7, 0, 64)]}]
        self.next = [12, 3, 60, 'Dispatch', {
            **self.producer[4], 'descriptors': self.producer[4]['descriptors'][:4] + [
                ('STORAGE_BUFFER', 7, 0, 64), ('STORAGE_BUFFER', 6, 0, 64)]}]

    def run_window(self, host=()):
        return audit([self.producer], [self.producer, self.draw, self.next], self.memory,
                     self.programs, {0: [False]*4 + [True, True], 2: [False]*4 + [True, True]},
                     host, lambda outs: {42: [outs[-1]]})['skin']

    def test_read_and_alias(self):
        result = self.run_window()
        self.assertEqual(result['total'], 2)
        self.assertEqual(result['extended'], {'b5a91460 alias': 1, 'b5a91460 same handle': 1})
        self.assertEqual(result['before_next_write'], dict(resolved_read_range=1,
                         resolved_read_in_later_submit=1, unresolved_set_or_implicit_range=1))
        self.assertEqual(result['later_reads'], [[10, 1, 'b5a91460', 4, 11, 2, 'Draw', 12]])

    def test_partial(self):
        self.next[4]['descriptors'][4] = ('STORAGE_BUFFER', 7, 0, 63)
        self.assertEqual(self.run_window()['extended']['partial or ambiguous'], 1)

    def test_force_vertex_binding(self):
        self.programs[12] = '08d09057'
        desc = [('STORAGE_BUFFER', 7, 0, 64), ('STORAGE_BUFFER', 1, 0, 64)]
        force = [11, 2, 20, 'Dispatch', dict(pipeline=12, sets=[], descriptors=desc)]
        mask = [False]*4 + [True, True]

        def replay():
            return audit([self.producer], [self.producer, force, self.next], self.memory,
                         self.programs, {0: mask, 1: [False, False], 2: mask},
                         (), lambda outs: {})['skin']

        self.assertEqual(replay()['wet_force_first_buffer'], {'08d09057': 1})
        desc.reverse()
        with self.assertRaisesRegex(ValueError, 'unexpected wetness vertex binding'):
            replay()

    def test_gap(self):
        self.next[0] += 1
        self.assertEqual(self.run_window()['still_open'], 2)

    def test_host_or_unknown_rights(self):
        with self.assertRaisesRegex(ValueError, 'mapped output'):
            self.run_window([4])
        self.next[4]['sets'] = [10]
        with self.assertRaisesRegex(ValueError, 'unresolved compute'):
            self.run_window()

    def test_order(self):
        with self.assertRaisesRegex(ValueError, 'sample order'):
            windows([self.next, self.producer])

    def test_population(self):
        baseline = dict(output_bindings=2, uses=dict(unbounded_end=1), normal_handoffs=1,
                        after_followup=dict(gap=1, end=0))
        report = dict(skin=dict(total=2, original={'f9a5a832': 1}, extended={'writer': 1}, still_open=0),
                      normalized=dict(total=1, original={}, extended={}, still_open=1))
        compare_baseline(report, baseline)
        report['normalized']['still_open'] = 0
        with self.assertRaisesRegex(ValueError, 'dropped unresolved'):
            compare_baseline(report, baseline)


if __name__ == '__main__':
    unittest.main()
