import contextlib
from copy import deepcopy
import io
import unittest

from post_report import PROGRAMS, SITES, compare, replacement


def snapshot(check):
    return dict(mode=2 if check else 1, refused={},
                commands=[dict(checked=0, equal=0, spoiled=0, different=0, issued=0, seen=0, discarded=0)
                          for _ in SITES],
                gpu={name: dict(ours_n=0, game_n=0) for name in PROGRAMS},
                pictures=dict(by_view={str(i+336): dict(equal_changed=0, different=0, control_caught=0)
                                       for i in range(len(SITES))}))


class Proof(unittest.TestCase):
    def test_check(self):
        begin = snapshot(True)
        end = deepcopy(begin)
        for row in end['commands']:
            row.update(checked=2, equal=2, spoiled=1, seen=64)
        for row in end['pictures']['by_view'].values():
            row.update(equal_changed=1, control_caught=1)
        with contextlib.redirect_stdout(io.StringIO()):
            compare(end, [dict(before=begin, after=end)])
            for key in ('control_caught', 'equal_changed', 'different'):
                damaged = deepcopy(end)
                damaged['pictures']['by_view']['351'][key] = 1 if key == 'different' else 0
                with self.assertRaisesRegex(ValueError, 'post2'):
                    compare(damaged, [dict(before=begin, after=damaged)])
            with self.assertRaises(ValueError):
                compare(end, [dict(before=end, after=end)])

    def test_replacement(self):
        begin = snapshot(False)
        end = deepcopy(begin)
        for row in end['commands']:
            row.update(seen=32, issued=32)
        for row in end['gpu'].values():
            row.update(ours_n=32)
        self.assertEqual(replacement(begin, end, False), [0]*16)
        for key, n in [('ours_n', 0), ('game_n', 1)]:
            broken = deepcopy(end)
            broken['gpu']['bright'][key] = n
            with self.assertRaisesRegex(ValueError, 'bright'):
                replacement(begin, broken, False)
        end['commands'][3]['issued'] -= 2
        with self.assertRaisesRegex(ValueError, 'handback'):
            replacement(begin, end, False)

    def test_exercise(self):
        begin = snapshot(False)
        end = deepcopy(begin)
        for row in end['commands']:
            row.update(seen=32, issued=31, discarded=1)
        for row in end['gpu'].values():
            row.update(ours_n=31, game_n=1)
        end['commands'][-1]['issued'] -= 15
        end['refused'] = {'exercise_discard': 16, '15_bloom_not_of_the_picture': 15}
        self.assertEqual(replacement(begin, end, True), [1]*16)
        end['refused']['invalid_stage'] = 1
        with self.assertRaisesRegex(ValueError, 'invalid_stage'):
            replacement(begin, end, True)


if __name__ == '__main__':
    unittest.main()
