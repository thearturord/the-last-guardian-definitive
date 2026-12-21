# SPDX-License-Identifier: GPL-2.0-or-later
import json
import random
from tempfile import TemporaryDirectory
from pathlib import Path
import unittest

import frame_gaps as fg


class FrameGaps(unittest.TestCase):
    def test_submit_gate_uses_condition_and_sender(self):
        threads = {'42':'ps4render_submi'}
        e = {'render':[2],3:[(0,0,0),(9,0,0),(18,0,0)],
             'flip_fences':[(9,6,8),(18,13,16)],
             ('wait',2):[(3,7,'0x800c4e27f')],('submit_wait',2):[(3,7,55)],
             ('signal',55):[(6.5,42)],('signal',56):[(6.9,42)],'submit_done':[(6.25,42)]}
        report = fg.submit_waits(e,threads)
        self.assertEqual(report['waited'],1)
        self.assertEqual(report['signal_before_copy'],1)
        self.assertEqual(report['mean_ms']['before_fence'],3)
        self.assertEqual(report['mean_ms']['after_fence'],1)
        self.assertEqual(report['mean_ms']['signal_to_return'],.5)
        for field,bad in [(('signal',55),[(6.5,41)]),(('signal',55),[(8,42)]),
                          ('submit_done',[(6.7,42)]),('submit_done',[(6.1,42),(6.3,42)]),
                          (('submit_wait',2),[])]:
            with self.assertRaises(ValueError):
                fg.submit_waits({**e,field:bad},threads)

    def test_settle_counts_are_paired_and_weighted(self):
        def light(count,ms):
            return dict(lights=2,shadow_extent=1024,live=True,check=False,
                        lost_views=0,lost_buffers=0,faults=0,
                        totals=dict(settle=dict(n=count,ns=ms*1000000)))
        with TemporaryDirectory() as root:
            folder=Path(root)
            for i,(before,after) in enumerate([(10,11),(20,23)]):
                for side,n in [('before',before),('after',after)]:
                    row=light(n,n*(i+1))
                    row['second_light']=light(n,2*n)
                    path=folder/f'lights-{i}-{side}.json'
                    path.write_text(json.dumps(row))
            result=fg.shadow_waits(folder,2)
            self.assertEqual(result['pairs'],4)
            self.assertEqual(result['per_light_ms'],[1.75,2])
            self.assertEqual(result['pair_ms'],3.75)
            for bad in [light(22,46),light(23,39),dict(light(23,46),faults=1),
                        dict(light(23,46),shadow_extent=2048)]:
                row['second_light']=bad
                path.write_text(json.dumps(row))
                with self.assertRaises(ValueError):
                    fg.shadow_waits(folder,2)

    def test_graphics_only_keeps_late_query_out_of_physics_metrics(self):
        graphics = [(2,2),(4,5)]
        for kicks in (graphics, [(1,1),*graphics], [(1,1),(2,2),(3,1),(4,5)]):
            with self.assertRaisesRegex(ValueError,'CPU sequence'):
                fg.split_kicks(kicks,[5],False,'PWV')
            self.assertEqual(fg.split_kicks(kicks,[5],True,'PWV'),(graphics,None))
        normal = [(2,2),(3,1),(4,5)]
        self.assertEqual(fg.split_kicks(normal,[5],False,'PWV'),(graphics,3))
        crossed = [(1,1)]+normal
        self.assertEqual(fg.split_kicks(crossed,[5],True,'PWVVV'),(graphics,None))
        for kicks,tail in [(normal,'PWVVV'),(crossed,'PWVVVV'),(crossed,'PVV')]:
            with self.assertRaisesRegex(ValueError,'frame tail'):
                fg.split_kicks(kicks,[5],True,tail)
        for kicks,flips in [(normal,[]),(graphics,[5,6]),(normal[1:],[5]),
                            (normal[:-1],[5]),(normal+[(6,2)],[5])]:
            with self.assertRaisesRegex(ValueError,'CPU sequence'):
                fg.split_kicks(kicks,flips,True,'PWV')

    def test_pulses(self):
        rng = random.Random(123)
        pulses = [20*i+rng.uniform(-3,3) for i in range(165)]
        switches = [t+4532.10+rng.uniform(-.009,.009) for t in pulses[10:-10]]
        switches[27] += .75
        result = fg.align(pulses, switches)
        self.assertAlmostEqual(result['offset_ms'],4532.1,delta=.003)
        self.assertEqual(result['matches'],144)
        with self.assertRaises(ValueError):
            fg.align(pulses,[t+rng.uniform(-3,3) for t in switches])
        with self.assertRaises(ValueError):
            fg.align(pulses,[t+(.07 if i>70 else 0) for i,t in enumerate(switches)])

    def test_periodic_is_ambiguous(self):
        with self.assertRaisesRegex(ValueError,'ambiguous'):
            fg.align(range(150), range(30,140))

    def test_intersections(self):
        first = [(1,3),(4,6),(8,10)]
        second = [(1,5),(2,7),(9,12)]
        spans = fg.concurrent(first,second)
        self.assertEqual(fg.overlap(0,12,spans),5)
        self.assertEqual(fg.overlap(2,5,spans),2)

    def test_holes(self):
        intervals = [(0,4,{'cs':3},'post1'), (6,10,{'cs':4},'head')]
        row = fg.partition(1,8,intervals,[(0,2),(1,3),(5,7)])
        self.assertEqual(row['empty'],5)
        self.assertEqual(row['other_ring_or_client'],3)
        self.assertEqual(row['wait_post1'],2)
        self.assertEqual(row['wait_head'],0)
        self.assertEqual(row['after_ioctl'],3)
        with self.assertRaisesRegex(ValueError,'overlapping'):
            fg.partition(0,20,intervals*2,[])

    def test_incomplete(self):
        with TemporaryDirectory() as root:
            path = Path(root)/'sample'
            path.write_text('CPU: 2 [LOST 3 EVENTS]\n')
            with self.assertRaisesRegex(ValueError,'events lost'):
                fg.kernel(path,{'threads':{}})
        jobs = {('a',str(i)):dict(thread='vkb:Record1',tid=42,cs=i,done=i+1)
                for i in [3,5]}
        with self.assertRaisesRegex(ValueError,'missing fence'):
            fg.link(jobs,{'threads':{'42':'vkb:Record1'}},{},{})
