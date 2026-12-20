# SPDX-License-Identifier: GPL-2.0-or-later
import unittest
import spans as s
import writers
import receipts
import release_audit as r


def event(kind,i,a,b=0,c=0):
    return r.EVENT.pack(0,a,b,c,i,kind,0,0)


class Ranges(unittest.TestCase):
    def test_overlap(self):
        uses=[(0,64,5,1),(32,64,8,0),(64,99,9,0),(0,32,4,0)]
        self.assertEqual(list(s.intervals(uses)),[(0,32,5,5),(32,64,5,8)])

    def test_import_alias(self):
        raw = b''.join([event(r.ADD,1,5),event(r.NATIVE,1,2),event(r.ADD,2,7),
                        event(r.USE,1,1,0,100),event(r.USE,2,2,0,s.ALL),
                        event(s.COMPLETE,0,7)])
        counts,ranges=s.collect(raw,{1:(4,100,100),2:(4,150,500)})
        self.assertEqual(counts['ranges'],2)
        self.assertIn(('mapped',150,200,5,7,4),ranges)
        self.assertFalse(s.collect(raw[:-40],{})[1])

    def test_boundary(self):
        missing = event(r.USE,0,9,0,20)
        counts, _ = s.collect(missing+event(r.FLIP,0,0)+missing,{})
        self.assertEqual(counts['unidentified_start'],1)
        self.assertEqual(counts['missing_mapping'],1)

    def test_pending_writers(self):
        def job(i):
            return event(r.ENQ,i,0)+event(r.HOLD,i,0)
        first = job(1)+event(r.USE,1,1,1<<63,64)
        second = job(2)+event(r.NATIVE,2,1)+event(r.USE,2,2,0,10)
        maps={1:(4,0,64),2:(4,63,10)}
        for stream, expected in [(first+second,1),
                                 (first+event(receipts.GRANT,1,0,1)+second,0)]:
            self.assertEqual(writers.audit(stream,maps)[1]['with_writer'],expected)
        maps[2]=(4,64,10)
        self.assertEqual(writers.audit(first+second,maps)[1]['with_writer'],0)

    def test_wrong_queue(self):
        with self.assertRaises(ValueError):
            s.collect(event(r.ROUTE,0,2),{})


if __name__=='__main__':
    unittest.main()
