# SPDX-License-Identifier: GPL-2.0-or-later
import struct
import unittest

import preflip as p


def record(t,ip,kind=9,flags=2):
    return struct.pack('<IHHQQQQQQ',kind,flags,56,ip,t,3,2**64-512,ip,0x211)


class RenderSamples(unittest.TestCase):
    def test_exact_timestamp(self):
        self.assertEqual(list(p.samples(record(10100000,0x123))),[(10.1,(0x123,0x211))])

    def test_corruption(self):
        for bad in (record(123,1,2),record(123,1,5),record(123,1)[:-1],
                    record(123,1)+record(122,1),b'bad',record(123,1)[:-16]+bytes(16)):
            with self.assertRaises(ValueError):
                list(p.samples(bad))

    def test_frame_edges(self):
        frames = [(1,4,3,1,[(2,3,'post2')],{}),(4,9,7,1,[(6,7,'post1')],{})]
        seen = list(p.classify([(t,[]) for t in range(10)],frames))
        self.assertEqual([r[2] for r in seen],['comparison','post2','other',
                         'comparison','comparison','post1','other','other'])
        self.assertEqual([r[1] for r in seen],[False]*3+[True]*5)

    def test_no_guessing_from_nearby_symbol(self):
        table = p.table([(2,4,'a'),(7,8,'b')])
        self.assertIsNone(p.lookup(*table,1))
        self.assertIsNone(p.lookup(*table,4))
        self.assertEqual(p.lookup(*table,7)[2],'b')

    def test_distinct_scopes(self):
        self.assertEqual(p.category(['foo::TransparentListHook()'],p.SCOPES),'transparent')
        self.assertEqual(p.category(['foo::WetSim()'],p.SCOPES),'wet')
        self.assertEqual(p.category(['foo::CanDrawNative()'],p.STEPS),'preflight')
        self.assertEqual(p.category(['foo::DrawNativeEx()'],p.STEPS),'issue')
        self.assertEqual(p.category(['foo::CanDrawNativeLocked()'],p.STEPS),'other')

    def test_post_can_precede_previous_flip(self):
        e = {('request',1):[9],('signal',9):[(0,1),(3,2),(4,1),(5,2),(9,1)],
             'workers':[(2.9,3.3,2,'fn Task:ComputeFrame'),(4.9,5.3,2,'fn Task:ComputeFrame')],
             ('joined',1):(3.7,{'cs':3.8,'done':4},3.9,.05)}
        for base in (1,3):
            e['workers'].extend([(base+1.5,base+1.6,2,'fn Task:SceneDraw'),
                                 (base+.9,base+1.1,2,'fn Task:DelayPostPhysicsCollectComputeResults')])
            for i,k in enumerate(('DelayPostPhysicsCollectComputeResults','AnimationTick',
                                  'SceneCull','SceneDraw','ComputeFrame')):
                e.setdefault(('task','Task:'+k),[]).append(base+.4+i*.35)
        frames = [(1,7,6,1,[],{}),(7,14,10,1,[],{})]
        data = p.handoffs(e,frames)
        self.assertEqual(data['prior_fences'],1)
        self.assertAlmostEqual(data['longer']['mean_ms']['fence_to_collect_end'],.1)
        e['signal',9].append((5.5,2))
        with self.assertRaisesRegex(ValueError,'ambiguous post'):
            p.handoffs(e,frames)

    def test_reject_unconfirmed_layer(self):
        fields = dict(taken=0,offered=0,draws=0,wrong=0,discarded=0,fallbacks=0,split=0)
        data = {'s21':{'full':fields}}
        with self.assertRaisesRegex(ValueError,'unconfirmed'):
            p.counters({'pass_start':data,'pass_end':data})
