# SPDX-License-Identifier: GPL-2.0-or-later
import unittest
from rope_region import judge


def fixture():
    checks = [{'seq': s, 'control': False, 'pieces': [{'object': 123, 'place': box}]}
              for s, box in [(1, [332, 502, 408, 571]), (2, [280, 475, 528, 723])]]
    lines = [
        'packed-reference seq=1 object=7b key=abc variant=0 visibility=0',
        'packed-reference seq=1 skipped=unlearned',
        'packed-reference seq=2 object=7b key=abc variant=11 visibility=0',
        'packed-reference seq=2 issued=1',
    ]
    for s, omit, inside, outside in [(1, 0, 29, 100), (1, 1, 0, 100), (2, 0, 0, 0), (2, 1, 43, 0)]:
        lines.append(f'packed-region seq={s} omitted={omit} available=1 inside={inside} '
                     f'outside={outside} exact={int(not (inside or outside))}')
    return {'checked': {'checks': checks}}, lines


class Region(unittest.TestCase):
    def test_scoped(self):
        report, lines = fixture()
        self.assertEqual(judge(report, reversed(lines)), (1, 2, (29, 100), (0, 100)))

    def test_incomplete(self):
        report, lines = fixture()
        for i in range(len(lines)):
            with self.assertRaises(ValueError):
                judge(report, lines[:i]+lines[i+1:])

    def test_wrong(self):
        for i, old, bad in [(0,'variant=0','variant=1'), (2,'abc','bad'),
                            (4,'available=1','available=0'), (5,'inside=0','inside=1'),
                            (6,'exact=1','exact=0'), (7,'inside=43','inside=0')]:
            report, lines = fixture()
            lines[i] = lines[i].replace(old, bad)
            with self.assertRaises(ValueError):
                judge(report, lines)
        report, lines = fixture()
        report['checked']['checks'][0]['pieces'][0]['place'][0] += 1
        with self.assertRaises(ValueError):
            judge(report, lines)


if __name__ == '__main__':
    unittest.main()
