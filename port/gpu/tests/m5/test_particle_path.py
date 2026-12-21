# SPDX-License-Identifier: GPL-2.0-or-later
import unittest

from particle_exposure import coverage, measure
from particle_path import average, phases


class ParticlePath(unittest.TestCase):
    def test_accounting(self):
        for hold in [None,(18,19)]:
            p = phases(3,24,7,10,18.5,hold)
            self.assertEqual(p['period'],sum(p[k] for k in ('to_kick','to_reply','tail','hold')))
            self.assertEqual(p['period'],p['completion']+p['completion_to_flip'])
        with self.assertRaises(ValueError):
            phases(3,24,7,10,18.5,(9,11))
        with self.assertRaises(ValueError):
            phases(3,24,17,10,18.5,None)
        with self.assertRaises(ValueError):
            average([p]*19)

    def test_coverage(self):
        threads = {'4':'vkb:Record1','9':'ps4render'}
        jobs = {(8,n):dict(cs=n-1,run=n,done=n+.75,tid=4,thread=threads['4'],ring='gfx')
                for n in range(1,6)}
        jobs[8,3].update(tid=9,thread=threads['9'])
        jobs[8,0] = dict(done=1.9)
        jobs[8,6] = dict(run=4.8)
        l,r,spans = coverage(jobs,threads)
        self.assertEqual((l,r,len(spans)),(1.9,4.8,5))
        with self.assertRaises(ValueError):
            coverage(jobs,{'4':'vkb:Record1'})
        jobs[7,1] = jobs[8,1]
        with self.assertRaises(ValueError):
            coverage(jobs,threads)
        del jobs[7,1],jobs[8,3]
        with self.assertRaises(ValueError):
            coverage(jobs,threads)

    def test_partial_overlap(self):
        frames = [(i,i+10,i+4,(i,i+3,9)) for i in range(0,200,10)]
        d = measure(frames,[(0,4),(2,6)],{9:[(0,2)]},[
            (3,'transparent','issue'),(4,'transparent','issue'),
            (6,'transparent','preflight'),(10,'transparent','describe')])
        self.assertEqual(d['all_tail'],{'particle/issue':1,'particle/preflight':1})
        self.assertEqual(d['uncovered'],{'particle/preflight':1})
        self.assertEqual(d['earlier_particles'],{'issue':1,'describe':1})
        p = d['times']
        self.assertEqual(p['busy'],.3)
        self.assertEqual(p['scene_running'],.1)
        self.assertAlmostEqual(p['gap_before']+p['gap_tail']+p['busy'],p['period'])

class SceneWaits(unittest.TestCase):
    def test_worker_split(self):
        import scene_sleeps
        lines = [
            'tlg_short: vkb:ShadowPlan-5 [001] d..3. 1.002000: sched_wakeup: comm=workerThread1 pid=7',
            'tlg_short: vkb:ShadowPlan-5 [001] d.h3. 1.007000: sched_wakeup: comm=workerThread1 pid=7']
        w = scene_sleeps.wakeups(lines,1000,{'5':'vkb:ShadowPlan','7':'workerThread1'})
        sleeps = scene_sleeps.split({7:[(1,3,'S'),(4,5,'R+'),(6,8,'S'),(9,10,'D')]},w)
        d = scene_sleeps.durations((0,11,7),sleeps,5)
        self.assertAlmostEqual(d['runnable'],3)
        self.assertAlmostEqual(d['vkb:ShadowPlan'],1)
        self.assertAlmostEqual(d['interrupt'],1)
        self.assertAlmostEqual(d['unknown'],1)
        with self.assertRaises(ValueError):
            scene_sleeps.durations((0,11,7),sleeps,1)

    def test_settle(self):
        from scene_joins import scene
        tasks = [(i+1,1,k,9) for i,k in enumerate([13,2,1,2,1,3,3,14])]
        inputs = {1:[(0,5),(7,8)]}
        d = scene((0,8,1),tasks,inputs,[(6.5,8)])
        self.assertEqual(d['settle'],3)
        self.assertEqual(d['while_shadow'],.5)
        self.assertEqual(d['settle_off_cpu'],2)
        with self.assertRaises(ValueError):
            scene((0,8,1),tasks[1:],inputs,[])
