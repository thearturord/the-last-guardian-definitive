# SPDX-License-Identifier: GPL-2.0-or-later
import unittest
import receipts as x
import release_audit as r


def event(kind,i=0,a=0,b=0,c=0):
    return (0,a,b,c,i,kind,3,0)


def publication(q,seq):
    return [event(r.REACH,0,q), event(x.DECISION,0,q,seq,2)]


def hold(i,q,mark=0):
    return [event(r.ENQ,i,q<<8|mark<<16),event(r.HOLD,i)]


class Receipts(unittest.TestCase):
    def setUp(self):
        self.events = [
            *publication(4,1), *hold(1,0,1), *hold(2,3,2), event(x.NEEDS,2,1),
            *hold(3,3), *publication(3,1), event(x.GRANT,2,3,1), event(x.GRANT,3,3,1),
            *publication(0,1), event(x.GRANT,1,0,1), event(r.RELEASE,3),
            event(r.ADD,3,42), event(r.NATIVE,3,1), event(x.PACKET,3,42,1), event(x.CALLBACK,0,3,1,42),
            event(x.CALLBACK,0,0,1,42), *publication(0,2),
            event(x.TABLE,4,50,1,20), event(x.UNIT,4,55), event(x.COMPLETE,4,42),
            event(x.READ_UNIT,0,55,50), event(x.READ_TABLE,4,50,1,20),
            event(x.RETURN_TABLE,4,50,1), event(x.DROP_TABLE,4,50,1),
            *[event(x.DISPLAY,0,77,2,k) for k in (1,3,4,2,5)],
        ]

    def test_valid(self):
        v=x.audit(self.events,2)
        self.assertFalse(v['errors'])
        self.assertEqual(v['counts']['delayed_callbacks'],1)
        self.assertEqual(v['counts']['complete_displays'],1)
        self.assertEqual(v['counts']['retired_after_read'],1)

    def test_corruption(self):
        for kind,alter,why in [
            (x.NEEDS,None,'no_signal'),
            (r.ADD,None,'missing_submission'),
            (x.PACKET,event(x.PACKET,3,42,2),'not_native'),
            (x.NEEDS,event(x.NEEDS,2,300),'missing_producer'),
            (x.GRANT,event(x.GRANT,2,3,1,1),'emergency'),
            (x.CALLBACK,event(x.CALLBACK,0,3,1,40),'wrong_callback'),
            (x.COMPLETE,None,'reader_before_gpu'),
            (x.READ_UNIT,event(x.READ_UNIT,0,55,51),'stale_table'),
            (x.RETURN_TABLE,event(x.RETURN_TABLE,4,50,1,1),'bad_index'),
            (x.PACKET,event(x.PACKET,3,43,1),'packet_end')]:
            events=list(self.events)
            i=next(n for n,v in enumerate(events) if v[5]==kind)
            events[i:i+1]=[alter] if alter else []
            self.assertIn(why,x.audit(events,2)['errors'])

    def test_unrelated_fence(self):
        events=self.events[:-1]+[event(x.DISPLAY,0,78,2,1)]
        self.assertIn('reuse_before_fence',x.audit(events,2)['errors'])
        events=self.events[:-1]+[event(x.DISPLAY,0,77,4,5)]
        self.assertIn('changed_frame',x.audit(events,2)['errors'])

    def test_early_drop(self):
        events=list(self.events)
        events.insert(19,event(x.DROP_TABLE,4,50,1))
        self.assertIn('retired_table_read',x.audit(events,2)['errors'])


if __name__=='__main__':
    unittest.main()
