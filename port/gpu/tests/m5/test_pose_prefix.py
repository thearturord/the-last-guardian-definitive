# SPDX-License-Identifier: GPL-2.0-or-later
import unittest
from collections import Counter
import pose_prefix as p
import handoff as h


class Prefix(unittest.TestCase):
    def test_wait_for_signal_generation(self):
        # The graphics grant is first. A wait on queue 0 has no Release
        # event, but still holds up the next graphics job until queue 1.
        enq={1:(4,1,1),2:(4,0,2),3:(1,0,0),4:(0,0,0)}
        decisions={(0,10):50,(1,1):70}
        grants={1:(1,1,0),2:(0,10,0),3:(0,10,0)}
        def run(needs,actual):
            return p.before_pose(enq,enq,decisions,grants,needs,{4},actual,100)
        self.assertEqual(run({2:[1]},{3:70,4:70})[3],70)
        for deps,at in [({},70),({2:[99]},70),({2:[1]},50)]:
            with self.assertRaises(ValueError):
                run(deps,{3:at,4:at})

    def test_inputs(self):
        exact=h.MATCH|h.WATCH
        sample=Counter([h.UNKNOWN,exact,exact])
        self.assertFalse(p.eligible(sample,True,3,2))
        for bad in (h.CHANGE,h.UNKNOWN,h.BUSY,h.MATCH,h.REBIND):
            self.assertTrue(p.eligible(Counter([h.UNKNOWN,exact,bad]),True,3,2))
        self.assertTrue(p.eligible(sample,False,3,2))
        self.assertTrue(p.eligible(sample,True,4,2))
        self.assertTrue(p.eligible(sample,True,3,0))

    def test_overlap(self):
        base=[(('mapped',3),10,20,False)]
        self.assertTrue(p.hazard(base,[(('mapped',3),19,30,True)]))
        for k,pos,write in [(3,20,True),(4,19,True),(3,19,False)]:
            self.assertFalse(p.hazard(base,[(('mapped',k),pos,30,write)]))


if __name__=='__main__':
    unittest.main()
