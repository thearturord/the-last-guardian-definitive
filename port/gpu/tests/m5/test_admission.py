# SPDX-License-Identifier: GPL-2.0-or-later
import unittest

import admission as a
import release_audit as r
import versions as v


def job(i, draw=0, buf=123, lo=1, hi=4, queue=0, valid=1):
    w=0 if draw else 1<<63
    return [(i,r.ENQ,(queue<<8) | (0 if draw else v.DISPATCH),0,0),
            (i,v.PREPARED_USE,buf,w|lo,w|hi),
            (i,v.PREPARED,draw,1,valid),(i,r.HOLD,0,0,0)]


class Admission(unittest.TestCase):
    def test_order(self):
        for tag in (1,2):
            trace=job(5)+job(4,lo=3)+job(9,lo=4,hi=6)+job(7,tag)
            self.assertEqual(a.predict(trace),({7:tag},{7:(4,{123})}))

    def test_no_invented_witness(self):
        for prefix in ([],job(1,queue=1),job(1,buf=124),job(1,lo=4,hi=8),
                       job(1,valid=0),job(1,draw=1),job(1)[:2]+job(1)[3:]):
            self.assertEqual(a.predict(prefix+job(4,1)+job(5))[1],{})

    @staticmethod
    def trace():
        events=[]
        for frame in range(40):
            for tag in (1,1,2):
                j=len(events)+1
                i=j+1
                events+=job(j)+job(i,tag)+[
                    (i,a.receipts.ADMITTED,j,tag,123),
                    (j,a.receipts.GRANT,0,j,0),
                    (j,r.RELEASE,0,0,0),(i,r.RELEASE,0,0,0),
                    (j,r.ADD,j,0,0),(i,r.ADD,i,0,0),
                    (i,r.NATIVE,tag,0,0),(i,a.receipts.PACKET,i,tag,0)]
        return events

    def test_bad_stream(self):
        def run(rows):
            return a.verify(b''.join(r.EVENT.pack(n,x,y,z,i,k,3,0)
                                     for n,(i,k,x,y,z) in enumerate(rows)))
        items=self.trace()
        self.assertEqual(run(items)['counts']['camera'],40)
        for pos,n,change in ((8,1,[]),(8,1,[(2,a.receipts.ADMITTED,1,1,124)]),
                             (9,0,[(2,a.receipts.GRANT,0,1,0)]),
                             (9,1,[]),(10,2,items[10:12][::-1]),
                             (12,2,items[12:14][::-1]),(15,1,[]),
                             (0,16,[])):
            with self.assertRaises(ValueError):
                run(items[:pos]+change+items[pos+n:])

    def test_bad_evidence(self):
        trace=job(1)
        for events in (trace*2,trace+trace[1:2],trace+trace[2:3],
                       trace+trace[3:],trace+[(1,a.receipts.GRANT,0,1,0)],
                       trace[0:1]+trace[2:],job(1,draw=1,queue=2),
                       job(1,draw=2,valid=0),job(1,lo=4,hi=4)):
            with self.assertRaises(ValueError):
                a.predict(events)


if __name__=='__main__':
    unittest.main()
