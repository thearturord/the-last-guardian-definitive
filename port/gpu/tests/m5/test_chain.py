# SPDX-License-Identifier: GPL-2.0-or-later
import unittest

import carry
import chain
import history
import compare_pace

r = chain.r


def example(*,alias=False,partial=False,late=False,wrong=False,drop=False,colour=False,grant=False,lanes=True):
    rows = []
    seq = job = 0
    def add(k, a=0, b=0, c=0, idx=None):
        rows.append(r.EVENT.pack(len(rows)+1,a,b,c,job if idx is None else idx,k,0,0))
    def new(work=0):
        nonlocal job
        job += 1
        add(r.ENQ,work)
    def end():
        nonlocal seq
        seq += 1
        add(r.ADD,seq)
        add(r.SUBMIT,seq,idx=0)
    def use(handle,write=False,image=True,kind=r.USE,n=64):
        add(kind,handle,(int(write)<<63)|(int(image)<<62),n)
    for frame in range(41):
        now, prev = 100+frame%2,101-frame%2
        new(1)
        add(chain.v.CHECKED,0,0,0xb5a91460)
        use(now,True,False,n=32 if partial else 64)
        end()
        for shadow in [11,12]:
            new()
            add(r.NATIVE,1)
            use(shadow,True)
            end()
        if late and frame==3:
            new(1)
            add(chain.v.CHECKED,0,0,0xb5a91460)
            use(200,True,False)
            end()
        new()
        use(prev,False,False,chain.POSE)
        if lanes:
            add(chain.LANE)
        add(r.BEGIN)
        add(r.NATIVE,2)
        use(prev,False,False)
        use(13,True)
        add(r.END)
        if not grant:
            add(chain.receipts.GRANT)
        add(r.RELEASE)
        end()
        if grant:
            add(chain.receipts.GRANT)
        new(4)
        for h in (11,12,13):
            use(h,kind=chain.MASK_USE)
        for h in (13,14):
            use(h,True,kind=chain.MASK_USE)
        for h in (51,52):
            use(h,False,False,chain.MASK_USE)
        add(chain.TARGETS,14,13,16 if wrong else 15)
        end()
        new()
        use(20,True)
        end()
        new()
        use(20)
        use(15,True)
        end()
        for j,prog in enumerate(chain.DEFERRED):
            new(1)
            add(chain.bb.CHOSEN,prog)
            if j<2 and not drop:
                use(14)
            if not colour:
                use(15,kind=chain.bb.CHOSEN_USE)
            use(15,True)
            end()
        if frame!=40:
            add(r.FLIP,idx=0)
    maps={100:(77,0,64),101:(77,64,64),200:(77,0 if alias else 128,64)}
    return b''.join(rows), maps, seq, lanes


class ChainTests(unittest.TestCase):
    def test_retirement(self):
        # Exclude an adjacent byte range and a later version of the same
        # storage, but not a partial read inside this version.
        uses=[(2,0,8),(3,4,10),(4,16,24),(5,8,16)]
        self.assertEqual(chain.last_reader(uses,8,16,1,5),3)
        self.assertEqual(chain.last_reader(uses,10,16,1,5),1)
        self.assertEqual(chain.last_reader(uses,8,16,1,6),5)

    def test_orders(self):
        for lane in (False,True):
            x=chain.audit(*example(lanes=lane))
            self.assertEqual(x['counts']['mask_reads'],82)
            self.assertEqual(x['counts']['reused_next_interval'],39)
            self.assertEqual(sum(x['pose_sources'].values()),40)

    def test_corrupt(self):
        for name,why in [('partial','partial'),('wrong','colour'),('drop','mask'),
                         ('colour','partial colour'),('grant','submitted early')]:
            with self.subTest(name=name), self.assertRaisesRegex(ValueError,why):
                chain.audit(*example(**{name:True}))

    def test_alias(self):
        chain.audit(*example(late=True))
        with self.assertRaisesRegex(ValueError,'clobber|pose writer'):
            chain.audit(*example(late=True,alias=True))

    def test_short_tail(self):
        raw,maps,n,l=example()
        with self.assertRaisesRegex(ValueError,'terminal'):
            chain.audit(raw,maps,n-1,l)

    def test_history(self):
        data=[dict(texture=11,before=i,after=i+1) for i in [3,4,5]]
        self.assertEqual(history.links(data),[3,4,5,6])
        data[1]['before']=5
        with self.assertRaisesRegex(ValueError,'broken'):
            history.links(data)
        self.assertEqual(history.surviving([bytes(8), bytes(8), b'x'+bytes(7), bytes(8)]),1)

    def test_input_control(self):
        black=bytes(320*180*4)
        one=bytes([1])+black[1:]
        normal=bytes([0,0,0,64])+black[4:]
        self.assertEqual(carry.count(one,normal,[one]*3,black),(1,1))
        with self.assertRaisesRegex(ValueError,'lost earlier'):
            carry.count(one,normal,[one,black,one],black)

    def test_camera_qualification(self):
        stats={'transfer':{'mode':1},'ahead':{'level':0}}
        w=dict(ahead_levels=[0,0],ahead=38,transfers=dict(sent=0,refused=0))
        data=dict(before=stats,after=stats,windows=[w])
        compare_pace.verify_camera(data,True)
        with self.assertRaises(ValueError):
            compare_pace.verify_camera(data,False)
        w['ahead']=0
        with self.assertRaises(ValueError):
            compare_pace.verify_camera(data,True)
        w['ahead_levels']=[0,1]
        with self.assertRaises(ValueError):
            compare_pace.verify_camera(data,False)
