# SPDX-License-Identifier: GPL-2.0-or-later
import unittest

import release_audit as r


def trace(*rows):
    return r.audit((t, a, 0, 0, j, k, 1, 0) for t,(k,j,a) in enumerate(rows,1))


def hold(i,q,mark=0):
    return [(r.ENQ,i,(q<<8)|(mark<<16)),(r.HOLD,i,0)]


def cut(q):
    return r.REACH,0,q


def finish(i,v):
    return [(r.RELEASE,i,0),(r.ADD,i,v),(r.BEGIN,i,v),(r.END,i,0),(r.SUBMIT,0,v)]


class ReleaseAudit(unittest.TestCase):
    def setUp(self):
        self.wait = [cut(2), *hold(1,0,r.SIGNAL), *hold(2,3,r.WAIT), *hold(3,3), cut(3)]

    def test_wait_for_graphics(self):
        v = trace(*self.wait, cut(0), *finish(3,9))
        self.assertTrue(v['reproduced'])
        self.assertEqual(v['delayed_routes'], {'3->0':1})
        self.assertEqual(v['totals']['no_gpu_interval'],1)

    def test_bad_release_passes_queue_only(self):
        v = trace(*self.wait, *finish(3,9), cut(0))
        self.assertEqual(v['totals']['first_cut'],1)
        self.assertEqual(v['totals']['prefix_late'],1)
        self.assertFalse(v['reproduced'])

    def test_propagate_wait_through_signal(self):
        v = trace(*self.wait,*hold(4,3,r.SIGNAL),*hold(5,4,r.WAIT),*hold(6,4),
                  cut(3),cut(4),cut(0),*finish(3,9),*finish(6,10))
        self.assertTrue(v['reproduced'])
        self.assertEqual(v['totals']['later_cut'],2)

    def test_missing_label_identity_can_delay_prediction(self):
        # q3 waits only for q0 in this example. The dump lacks the
        # identity, so the model waits for q4 as well. This isn't proof
        # that the actual q3 release violated an ordering rule.
        v = trace(cut(2),*hold(1,0,r.SIGNAL),*hold(2,4,r.SIGNAL),*hold(3,3,r.WAIT),
                  *hold(4,3),cut(3),cut(0),*finish(4,9),cut(4))
        self.assertFalse(v['reproduced'])
        self.assertFalse(v['violations'])

    def test_own_submit_and_escape(self):
        for later, key in [([], 'before_authorization'), ([cut(0)],'two_graphics_exception')]:
            v = trace(cut(2),*hold(1,3),cut(0),*later,*finish(1,10))
            self.assertFalse(v['reproduced'])
            self.assertEqual(v['violations'][key]+v['totals'][key],1)

    def test_prerecorded(self):
        v = trace(cut(2),*hold(1,0),(r.BEGIN,1,0),(r.END,1,0),cut(0),
                  (r.RELEASE,1,0),(r.ADD,1,11),(r.SUBMIT,0,11))
        self.assertTrue(v['reproduced'])
        self.assertEqual(v['totals']['recorded_before_release_cut'],1)

    def test_lost_and_early(self):
        for changes in [[(r.CHUNK,0,9)],[(r.SUBMIT,0,9)],[(r.BEGIN,3,9)],[(r.END,3,0)]]:
            v = trace(*self.wait, *changes, cut(0), *finish(3,9))
            self.assertTrue(v['violations'])
            self.assertFalse(v['reproduced'])
        for removed in (r.RELEASE,r.ADD,r.END,r.SUBMIT):
            tail = [e for e in finish(3,9) if e[0]!=removed]
            self.assertFalse(trace(*self.wait,cut(0),*tail,cut(1))['reproduced'])

    def test_capture_edges(self):
        self.assertFalse(trace(*hold(1,0),cut(0),*finish(1,1))['reproduced'])
        v = trace(cut(1),*hold(2,0),cut(0),*finish(2,1),*hold(3,1))
        self.assertTrue(v['reproduced'])
        self.assertEqual(v['totals']['pending_at_end'],1)
        self.assertFalse(trace(cut(1),*hold(2,0),cut(0),*finish(2,1),*hold(3,1),
                               cut(1),cut(2))['reproduced'])


if __name__ == '__main__':
    unittest.main()
