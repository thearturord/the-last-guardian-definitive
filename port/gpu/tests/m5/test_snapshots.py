# SPDX-License-Identifier: GPL-2.0-or-later
import unittest
from snapshots import check_binding
from grant_control import ordinary
import receipts as s


class Versions(unittest.TestCase):
    def test_substitute(self):
        src=(('buffer',55),32,64,0)
        plan=(False,True,0x1020,32)
        dst=(True,3,640)
        check_binding('1','eb218825',src,plan,dst)
        check_binding('check','eb218825',src,plan,(False,55,32))
        check_binding('reject','eb218825',src,(False,False,0x1020,32),(False,55,32))
        for mode,program,old,copy,bound in (
            ('1','00000000',src,plan,dst),
            ('1','eb218825',(*src[:3],1),plan,dst),
            ('1','eb218825',src,plan,(True,55,640)),
            ('1','eb218825',src,plan,(True,3,641)),
            ('1','eb218825',src,(False,False,0x1020,32),dst),
            ('reject','eb218825',src,plan,(False,55,32)),
            ('check','eb218825',src,plan,(False,55,36))):
            with self.assertRaises(ValueError):
                check_binding(mode,program,old,copy,bound)

    def test_pose(self):
        src=(('buffer',5),0,4<<20,0)
        for size in (0,1,65,(4<<20)+64):
            with self.assertRaises(ValueError):
                check_binding('1','b5a91460',src,(True,True,4096,size),(True,9,0))
        check_binding('1','b5a91460',src,(True,True,4096,6400),(True,9,0))

    def test_restore_first_graphics_only(self):
        events=[(0,9,1,2,13,s.ADMITTED,0,0),(1,1,55,2,0,s.DECISION,0,0),
                (2,0,56,2,0,s.DECISION,0,0),(3,0,57,2,0,s.DECISION,0,0)]
        self.assertEqual(list(ordinary(events)),[events[1],events[2],(2,0,56,0,13,s.GRANT,0,0),events[3]])
