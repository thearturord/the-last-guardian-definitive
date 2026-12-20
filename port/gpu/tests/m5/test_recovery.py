# SPDX-License-Identifier: GPL-2.0-or-later
import unittest
import recovery as r


def snapshot(mode,fallback,gpu):
    def stats():
        return dict(native=dict(gpu=gpu,dispatches=gpu*3),recovery=dict(gpu=fallback))
    return dict(mode=mode,tiles=stats(),**stats())


class Recovery(unittest.TestCase):
    def test_return(self):
        evidence=dict(errors={},paths=dict(plain_combine=1),
                      branch_counts={f'{h:08x}':dict(fallback=1) for h in r.bb.LIGHTS})
        args=[dict(boundaries=evidence,errors={}),snapshot('late',0,1),snapshot('late',10,1),
              snapshot('own',11,1),snapshot('own',11,12)]
        self.assertEqual(r.check(*args)['tiles']['resumed'],11)
        args[-1]['tiles']['native']['gpu']=1
        with self.assertRaisesRegex(ValueError,'GPU recovery'):
            r.check(*args)
        args[-1]=snapshot('own',11,12)
        args[2]['native']['dispatches']+=1
        with self.assertRaisesRegex(ValueError,'mixed'):
            r.check(*args)
        evidence['branch_counts'].popitem()
        with self.assertRaisesRegex(ValueError,'missing fallback'):
            r.check(*args)


if __name__=='__main__':
    unittest.main()
