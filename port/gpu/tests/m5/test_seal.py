# SPDX-License-Identifier: GPL-2.0-or-later
import unittest
from test_receipts import event as e, publication, hold
import receipts as x
import release_audit as r
import seal


class EndOfFrame(unittest.TestCase):
    def setUp(self):
        self.items=[*publication(0,1),*hold(1,0,1),*hold(2,3,2),e(x.NEEDS,2,1),
                    *hold(3,3),*hold(4,0),*hold(5,0),*hold(6,0),*hold(7,0),
                    *publication(3,1),e(x.GRANT,2,3,1),e(x.GRANT,3,3,1),
                    e(x.PUBLISH,0,10,12,263),e(x.VERDICT,0,10,0,4+(1<<32))]
        for i,tag in enumerate([0,1,1,2,0],3):
            self.items.extend([e(r.RELEASE,i),e(r.ADD,i,40+i)])
            if tag:
                self.items.extend([e(r.NATIVE,i,tag),e(x.PACKET,i,40+i,tag)])
            self.items.append(e(r.SUBMIT,0,40+i))
        self.items.extend([e(x.CLOSED,0,10,47,2),e(x.LEGACY,0,10),*publication(0,10),
                           e(x.ACK,0,10,47),e(x.CALLBACK,0,3,1,47),e(x.CALLBACK,0,0,10,47),
                           *publication(0,11),*[e(x.DISPLAY,0,25,11,c) for c in (1,3,4,2)],
                           e(x.PIXELS,0,25,100,(1<<62)+(85<<32)),e(x.DISPLAY,0,25,11,5)])
    def test_release(self):
        a=seal.analyze(self.items,'probe',True)
        self.assertEqual((a['graphics'],a['external'],a['submitted_before_guest'],a['pixels']),(4,1,1,100))
        b=x.audit(self.items,2)
        self.assertFalse(b['errors'])
        self.assertEqual((b['counts']['delayed_callbacks'],b['counts']['renderer_decisions']),(1,1))

    def test_faults(self):
        for kind,other in [(x.PUBLISH,None),(r.NATIVE,None),(x.ACK,e(x.ACK,0,10,47,1)),
                           (x.ACK,e(x.ACK,0,10,46)),(x.PIXELS,e(x.PIXELS,0,25,100,1<<62|1)),
                           (x.PIXELS,e(x.PIXELS,0,25,100,85<<32)),(x.PIXELS,None),
                           (x.CLOSED,None),(r.ADD,None),(x.LEGACY,None)]:
            with self.subTest(kind=kind):
                items=list(self.items)
                i=next(n for n,v in enumerate(items) if v[5]==kind)
                items[i:i+1]=[other] if other else []
                with self.assertRaises(ValueError):
                    seal.analyze(items,'probe',True)

    def test_legacy_dependency(self):
        items=list(self.items)
        v=e(x.LEGACY,0,10)
        items.remove(v)
        items.insert(items.index(e(r.RELEASE,3)),v)
        with self.assertRaises(ValueError):
            seal.analyze(items,'probe')
        items.insert(items.index(e(r.RELEASE,4)),e(x.GRANT,4,0,2))
        with self.assertRaises(ValueError):
            seal.analyze(items,'1')
        self.assertIn('grant',x.audit(items,2)['errors'])

    def test_oracle(self):
        for kind,why in [(x.NEEDS,'no_signal'),(x.VERDICT,'unpublished'),
                          (x.CALLBACK,'no_callback'),(x.GRANT,'unpublished')]:
            items=[v for v in self.items if v[5]!=kind]
            self.assertIn(why,x.audit(items,2)['errors'])
        items=list(self.items)
        v=e(x.CALLBACK,0,3,1,47)
        items.remove(v)
        items.insert(items.index(e(x.LEGACY,0,10)),v)
        self.assertIn('wrong_callback',x.audit(items,2)['errors'])

    def test_read_only(self):
        items=[e(x.PUBLISH,0,10,12,263),e(x.VERDICT,0,10,9,1),e(x.LEGACY,0,10),
               e(x.RING_COMPARE,0,10,85),*publication(0,10),e(x.GRANT,1,0,10),
               e(r.ADD,1,100),e(x.CALLBACK,0,0,10,100)]
        self.assertEqual(seal.analyze(items,'check')['rechecked_ranges'],85)
        with self.assertRaises(ValueError):
            seal.analyze(items[:3]+[e(x.RING_COMPARE,0,10,84,1)]+items[4:],'check')

    def test_requires_physical_submit(self):
        items=list(self.items)
        v=e(r.SUBMIT,0,47)
        items.remove(v)
        items.insert(items.index(e(x.ACK,0,10,47)),v)
        with self.assertRaisesRegex(ValueError,'no complete GPU submission'):
            seal.analyze(items,'probe')
        self.assertEqual(seal.analyze(items,'1')['submitted_before_guest'],0)

    def test_no_interior_gap(self):
        items=[e(x.PUBLISH,0,9,12,263),e(x.VERDICT,0,9,7),e(x.LEGACY,0,9),
               *publication(0,9),e(x.CALLBACK,0,0,9,42)]+self.items
        items.insert(items.index(e(r.RELEASE,3)),e(r.RELEASE,0))
        with self.assertRaisesRegex(ValueError,'interior'):
            seal.analyze(items,'probe')

    def test_missing_display_pair(self):
        items=self.items+[e(x.DISPLAY,0,26,12,c) for c in (1,3,4,2,5)]
        with self.assertRaisesRegex(ValueError,'no pair'):
            seal.analyze(items,'probe',True)

    def test_benchmark(self):
        row={'count':40,'ok':True,'ms':[25.0]*40,'clock':1200,'gpu_busy':80,
             'ahead':0,'transfers':{'sent':0},'cpu_ms':100,
             'seal':dict(failed=0,changed=0,after=0,sent=40,ack=40,offered=40)}
        data={'windows':[row]*3}
        seal.check_pace(data,'1')
        with self.assertRaises(ValueError):
            seal.check_pace(data,'off')
        row['seal']['sent']-=1
        with self.assertRaises(ValueError):
            seal.check_pace(data,'1')
