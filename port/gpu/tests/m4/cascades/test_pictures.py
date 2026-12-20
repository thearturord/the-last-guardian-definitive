# SPDX-License-Identifier: GPL-2.0-or-later
import unittest

from pictures import report


def sample(layer):
    return dict(n=layer + 1, layer=layer, result='equal', draw_count=2,
                drawn_sections=dict(texels=2048**2, differing=0, drawn_ours=3, drawn_theirs=3),
                control=dict(texels=2048**2, differing=3, drawn_ours=0, drawn_theirs=3))


class Pictures(unittest.TestCase):
    def test_require_visible_result_per_layer(self):
        rows = [sample(i) for i in range(4)]
        self.assertTrue(all(x['supported'] for x in report(rows)))
        self.assertFalse(report(rows[1:])[0]['supported'])
        for key in ('control', 'drawn_sections'):
            rows[0][key].update(differing=0, drawn_theirs=0, drawn_ours=0)
        self.assertFalse(report(rows)[0]['supported'])
        self.assertTrue(report(rows)[1]['supported'])

    def test_wrong_depth_and_refusals(self):
        row = sample(3)
        row.update(n=10, result='different')
        row['drawn_sections']['differing'] = 1
        for bad in (row, dict(layer=3, refused='no input'),
                    dict(layer=3, result='not compared', why='missing depth')):
            self.assertFalse(report([sample(3), bad])[3]['supported'])

    def test_malformed(self):
        with self.assertRaises(ValueError):
            report([sample(0), sample(0)])
        for k, v in [('drawn_ours', 1), ('differing', 0), ('texels', 1), ('drawn_theirs', 4)]:
            row = sample(2)
            row['control'][k] = v
            with self.assertRaises(ValueError):
                report([row])


if __name__ == '__main__':
    unittest.main()
