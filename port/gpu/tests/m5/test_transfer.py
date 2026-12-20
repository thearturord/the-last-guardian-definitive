# SPDX-License-Identifier: GPL-2.0-or-later
import unittest
import imports
import transfer as t
from test_versions import ev, sample

r,bb=t.r,t.bb
MASK=1<<63
IMAGE=1<<62


def data():
    events=[]
    for i,n in [(1,448),(2,1920)]:
        events.extend([ev(r.ENQ,i,t.LOCKED|255<<8|10),ev(t.RESOLVE,i),ev(bb.SOURCE,i,i,i),
                       ev(bb.FROZEN,i,i,n,i),ev(r.ADD,i,6)])
    events.append(ev(t.END_PACKET,2,6,2,2368))
    for i,n in [(1,448),(2,1920)]:
        events.extend([ev(r.USE,i,i,MASK,MASK|n),ev(bb.INLINE,i,i,n,i)])
    events.extend([ev(r.SUBMIT,0,6),ev(r.REACH,0),ev(bb.PREPARED,3,1),ev(r.HOLD,3),
                   ev(r.ADD,3,8),ev(r.NATIVE,3,1),ev(r.USE,3,1,0,448)])
    return events


class Packet(unittest.TestCase):
    def test_candidate_restart_is_not_proof(self):
        prefix=[ev(r.ENQ,9,t.LOCKED|255<<8|3),ev(t.RESOLVE,9),
                ev(r.ENQ,10,255<<8|4),ev(t.RESOLVE,10)]
        raw=b''.join(prefix+data())
        self.assertEqual(t.verify(raw,'1',8)['restart_only'],1)
        # A resolver callback that left the old work in the packet
        # must fail even though it predicted the same candidate cut.
        with self.assertRaises(ValueError):
            t.verify(b''.join(prefix+[ev(r.ADD,9,6)]+data()),'1',8)
        # A non-recording callback between intact transfers is not a cut.
        rows=data()
        rows[5:5]=prefix[2:]
        self.assertEqual(t.verify(b''.join(rows),'1',8)['physical']['jobs'],2)

    def test_inherited(self):
        prefix=[ev(r.ADD,0,4),ev(r.USE,0,1,0,448),ev(r.SUBMIT,0,4),ev(r.FLIP,0)]
        def replay(events,after=10):
            return imports.inventory(b''.join(events+data()+[ev(r.ADD,6,10)]),
                                     {},after,pin_start=True)
        report,leases=replay(prefix)
        self.assertEqual(report['identity']['unknown_id'],1)
        self.assertEqual(report['reads']['shadow.buffer']['overlaps_inherited'],1)
        self.assertEqual(report['reads']['shadow.buffer']['covered_by_owned_snapshot'],0)
        self.assertTrue(any(row[2:]==(448,6,10) for row in leases))
        for invalid in [prefix[1:],prefix[:2],prefix+[prefix[1]],
                        [prefix[0],ev(r.ADD,0,5)]+prefix[1:]]:
            with self.assertRaises(ValueError):
                replay(invalid)
        with self.assertRaises(ValueError):
            replay(prefix,9)

    def test_draw_wait(self):
        events=sample()
        def waits():
            return imports.draw_limits(b''.join(events),{})['shadow']['awaiting_dispatch']
        self.assertEqual(waits(),1)
        grant=ev(t.receipts.GRANT,11,0,9)
        events.remove(grant)
        events.insert(events.index(ev(r.HOLD,12)),grant)
        self.assertEqual(waits(),0)

    def test_submit(self):
        rows=data()
        a=t.verify(b''.join(rows),'1',8)
        self.assertEqual(a['sent'],1)
        self.assertEqual(a['physical']['sent_before_next_submit_reached'],1)
        with self.assertRaises(ValueError):
            t.verify(b''.join(rows),'reject',8)
        with self.assertRaises(ValueError):
            t.verify(b''.join(rows),'1',5)
        rows.remove(ev(t.END_PACKET,2,6,2,2368))
        self.assertEqual(t.verify(b''.join(rows),'check',8)['proposals'],1)
        self.assertEqual(t.verify(b''.join(rows),'reject',8)['sent'],0)
        with self.assertRaises(ValueError):
            t.verify(b''.join(rows),'1',8)

    def test_unready(self):
        for row in (ev(r.ADD,99,6),ev(r.ADD,1,7),ev(r.SUBMIT,0,6),
                    ev(t.receipts.GRANT,1), ev(r.HOLD,2),
                    ev(r.ROUTE,1),ev(r.USE,1,3,0,100),ev(bb.INLINE,1,1,448,8)):
            with self.subTest(row=row),self.assertRaises(ValueError):
                t.verify(b''.join(data()+[row]),'1',8)
        with self.assertRaises(ValueError):
            t.predict(r.EVENT.iter_unpack(ev(r.REACH,0)))
        with self.assertRaises(ValueError):
            t.verify(b''.join([ev(r.ENQ,9,t.LOCKED|255<<8|10),ev(t.RESOLVE,9)]+data()),'1',8)

    def test_lifetime(self):
        events=data()+[ev(r.USE,3,8,IMAGE|MASK,MASK|32),ev(t.receipts.COMPLETE,0,8),
                ev(r.FLIP,0),ev(r.ADD,4,9),ev(r.USE,4,1,MASK|128,MASK|256),
                ev(r.ADD,5,10),ev(r.NATIVE,5,2),ev(r.USE,5,1,0,448),ev(r.USE,5,8,IMAGE,32)]
        raw=b''.join(events)
        result,_=imports.inventory(raw,{})
        self.assertTrue(result['leases']['pending_after'])
        result,rows=imports.inventory(raw,{},10)
        self.assertEqual(result['leases']['pending_after'],0)
        self.assertTrue(rows)
        self.assertEqual(result['reads']['shadow.buffer']['covered_by_owned_snapshot'],1)
        for key in ('camera.image','camera.buffer'):
            self.assertEqual(result['reads'][key]['requires_external_contract'],1)
            self.assertEqual(result['reads'][key]['previous_interval'],1)
        with self.assertRaises(ValueError):
            imports.inventory(raw,{},7)
        with self.assertRaises(ValueError):
            imports.inventory(raw+ev(r.ROUTE,4),{})

    def test_overlapping_windows(self):
        events=[ev(r.ADD,1,5),ev(r.USE,1,5,MASK,MASK|80),ev(r.FLIP,0),
                ev(r.ADD,2,6),ev(r.NATIVE,2,1),ev(r.USE,2,6,0,64)]
        for base,expected in [(79,1),(80,0)]:
            j,_=imports.inventory(b''.join(events),{5:(20,0,80),6:(20,base,64)},6)
            self.assertEqual(j['reads']['shadow.mapped']['previous_interval'],expected)
            self.assertEqual(j['identity']['multi_handle_mappings'],1)


if __name__=='__main__':
    unittest.main()
