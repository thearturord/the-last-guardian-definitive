# SPDX-License-Identifier: GPL-2.0-or-later
"""Offline controls. Deliberately separate graphics pacing from Linux sleeps."""
import unittest
from critical_jobs import repeats
from recorder_waits import split
from particle_windows import sequence, check, contrasts


class FrameTrials(unittest.TestCase):
    def test_partial_inputs(self):
        rows = [(i,9,10,1) for i in range(1,6)]
        uses = {i:[(2,0,0,4096,1)] for i,_,_,_ in rows}
        inputs = {i:[(0,h,96),(1,0,20000)] for i,h in enumerate([8,9,8,0,10],1)}
        d = repeats(rows,uses,inputs)['00000009']
        self.assertEqual(d['newSlot0'],1)
        self.assertEqual(d['slot0Seen'],2)
        self.assertNotIn('sameSamples',d)

    def test_normal_scratch(self):
        rows = [(1,0x48ff2aab,10,1),(2,0x9a6cbac7,6,1),(3,0xf9a5a832,10,1),(4,0x48ff2aab,10,1)]
        uses = {i:[(12,0,0,64,int(i!=3))] for i,_,_,_ in rows}
        def count():
            return repeats(rows,uses,{})['48ff2aab'].get('scratchConsumed',0)
        self.assertEqual(count(),1)
        for i in (2,3):
            old = uses.pop(i)
            self.assertEqual(count(),0)
            uses[i] = old
        uses[3] = [(13,0,0,64,0)]
        self.assertEqual(count(),0)

    def test_wake_identity(self):
        def event(us,kind,s):
            return f'tlg_short: worker-123 [002] d..2. 100.{us:06}: sched_{kind}: {s}'
        leave = event(10,'switch','prev_comm=vkb:Record1 prev_pid=71 prev_prio=120 prev_state=D ==> next_comm=other next_pid=99')
        enter = event(31,'switch','prev_comm=other prev_pid=99 prev_prio=120 prev_state=R ==> next_comm=vkb:Record1 next_pid=71')
        wrong = event(11,'wakeup','comm=vkb:Record1 pid=73 prio=120')
        wake = event(30,'wakeup','comm=vkb:Record1 pid=71 prio=120')
        self.assertNotIn('wake',split([leave,wrong,enter])[0])
        w, = split([leave,wrong,wake,enter])
        self.assertEqual((w['wake']-w['out'],w['resume']-w['wake']),(20,1))
        with self.assertRaises(ValueError):
            split([leave,wake,wake,enter])

    def test_balance(self):
        rows = []
        for i,order in enumerate(('012','130','203','321')):
            for j,a in enumerate(sequence(order)):
                rows.append(dict(run=i,index=j,arm=a,fps=20*i+a,median_ms=20,p95_ms=24,
                                 cpu_ms=120,gfx_ms=18,ms_per_pair=2,us_per_draw=15,
                                 us_publish=600,clock_mhz=830,other_cpu_ms=40))
        c = contrasts(rows)
        self.assertEqual([c[k]['mean']['fps'] for k in ('fusion','planning','both')],[1,2,3])
        rows[1]['index'],rows[2]['index']=2,1
        with self.assertRaises(ValueError):
            contrasts(rows)

    def test_arms(self):
        self.assertEqual(sequence('013'),[0,1,3])
        for bad in ('1','1200','012 ','a12','014'):
            with self.assertRaises(ValueError):
                sequence(bad)

    def test_interleaving(self):
        def snap(arm,n):
            layer = dict(taken=n,offered=n,discarded=0,fallbacks=0,split=0,wrong=0,blind=0,
                         draws=n*50,cpu_ns=n*10000,gpu=n,gpu_ns=n*5000)
            p = dict(full=layer.copy(),reduced=layer.copy(),chain=layer,chain_low=layer,
                     mode=3,trial=True,arm=arm,arms=[int(i==arm)*2*n for i in range(4)],
                     published=n,attempted=n,publish_ns=n*100,rows=0,
                     fused=2*n if arm&1 else 0,queued=n if arm&2 else 0,
                     resolved=2*n if arm&2 else 0,ready=2*n if arm&2 else 0)
            return dict(lane=dict(queue_made=False),particles=p)
        for arm in range(4):
            a,b = snap(arm,2),snap(arm,72)
            self.assertEqual(check(a,b,arm)['layers'],140)
            b['particles']['arms'][(arm+1)%4] += 1
            with self.assertRaises(ValueError):
                check(a,b,arm)
        for fault in ('discarded','fallbacks','split','wrong'):
            b = snap(3,72)
            b['particles']['full'][fault] += 1
            with self.assertRaises(ValueError):
                check(snap(3,2),b,3)


if __name__=='__main__':
    unittest.main()
