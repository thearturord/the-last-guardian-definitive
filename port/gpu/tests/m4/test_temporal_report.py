# SPDX-License-Identifier: GPL-2.0-or-later
import unittest
from temporal_report import report


def row(**kw):
    return 'm4-temporal '+' '.join(f'{k}={v}' for k,v in kw.items())


def claim(n):
    return row(seq=n,read=100+n%2,write=101-n%2,scene=3,history=4)


def pair(n,mode):
    return [row(seq=n,plane=p,mode=mode,pattern=int(mode==1 and p==4),exact=int(mode!=1),changed=int(p==3),size='320x180',format=122)
            for p in (3,4)]+[row(seeded=n)]


class TemporalReport(unittest.TestCase):
    def test_check(self):
        rows=[claim(1),claim(2)]+pair(1,0)+pair(2,1)
        self.assertTrue(report(rows, False)['supported'])
        for i in [0,1]:
            for word in (('exact','changed') if i==0 else ('exact',)):
                spoiled=rows.copy()
                spoiled[2+i]=spoiled[2+i].replace(word+'=1',word+'=0')
                self.assertFalse(report(spoiled, False)['supported'])
        for index in (3,6):
            altered=rows.copy()
            altered[index]=altered[index].replace('pattern=0','pattern=1') if index==3 else altered[index].replace('pattern=1','pattern=0')
            self.assertFalse(report(altered,False)['supported'])
        with self.assertRaises(ValueError):
            report(rows[:-1],False)
        self.assertFalse(report(rows[:5], False)['supported'])
        rows[0]=rows[0].replace('write=100','write=200')
        self.assertFalse(report(rows,False)['supported'])

    def test_issue(self):
        rows=[claim(1),claim(2),row(discard=1),row(issued=2)]+pair(1,2)
        self.assertFalse(report(rows,True)['supported'])
        rows.append(row(gpu=2,ns=700))
        self.assertTrue(report(rows,True)['supported'])
        for bad in (row(issued=1),row(gpu=1,ns=800),row(gpu=2,ns=700)):
            with self.assertRaises(ValueError):
                report(rows+[bad],True)


if __name__=='__main__':
    unittest.main()
