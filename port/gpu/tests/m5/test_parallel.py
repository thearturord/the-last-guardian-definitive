# SPDX-License-Identifier: GPL-2.0-or-later
import unittest
import parallel


def fixture(turn=False, split=False):
    def stats(i):
        display=dict(enabled=True, wrong_buffer=0,unavailable=0,skipped=0,replaced=0,
                     published=i,acquired=i,frame_submitted=i,sample_completed=i,fence_completed=i)
        return dict(seal=dict(mode=4,after=0,changed=0,failed=0,sent=i,ack=i,jobs=i*700),
                    display=display,ahead=dict(level=0),splits=3*i,
                    turn=dict(asked=i*turn,done=i*turn,waited_us=0))
    windows=[]
    for _ in range(3):
        windows.append(dict(ok=True,ms=[25.]*40,count=40,clock=1100,cpu_ms=120,gpu_busy=80,
                            gfx_ms=20,other_cpu_ms=3,ahead=0,ahead_levels=[0,0],
                            transfers=dict(sent=0),splits=90 if split else 20,
                            seal=dict(failed=0,changed=0,after=0,sent=36,ack=36,offered=36),
                            turn=dict(asked=36*turn,done=36*turn,at_once=0,waited_us=0)))
    return dict(before=stats(20),after=stats(140),windows=windows)


class Overlap(unittest.TestCase):
    def test_flip_receipts_use_the_same_interval_as_releases(self):
        f=fixture(True)
        rows=parallel.check(f,True)
        self.assertEqual(parallel.summary(rows)['gfx_pct'],80)
        with self.assertRaises(ValueError):
            parallel.check(f,False)
        for k in ('done','asked','at_once'):
            t=f['windows'][1]['turn']
            t[k]+=1
            with self.assertRaises(ValueError):
                parallel.check(f,True)
            t[k]-=1

    def test_smaller_batches(self):
        for active in (True,False):
            f=fixture(split=active)
            parallel.check(f,active,True)
            with self.assertRaises(ValueError):
                parallel.check(f,not active,True)
            f['windows'][1]['turn']['asked']=1
            with self.assertRaises(ValueError):
                parallel.check(f,active,True)

    def test_worker_count(self):
        f=fixture()
        for k in ('before','after'):
            f[k]['workers']=4
        parallel.check(f,True,workers=True)
        f['after']['workers']=2
        with self.assertRaises(ValueError):
            parallel.check(f,True,workers=True)

    def test_reject_stale_mixed_or_partial(self):
        for name,value in [('seal',{'sent':35}),('transfer',{'sent':1}),
                           ('display',{'fence_completed':20}),('display',{'wrong_buffer':1})]:
            f=fixture()
            source=f['after'] if name=='display' else f['windows'][0]
            source['transfers' if name=='transfer' else name].update(value)
            with self.assertRaises(ValueError):
                parallel.check(f,False)


class RecordingOverlap(unittest.TestCase):
    def events(self):
        import release_audit as r
        for t in (0,10,20,30,40):
            yield (t*10**6,0,0,0,0,r.FLIP,0,0)
        # One nested interval on the first thread and one independent job.
        for i,h,start,end in ((1,1,11,19),(2,1,12,16),(3,2,17,25)):
            yield (start*10**6,1,0,0,i,r.BEGIN,h,0)
            yield (end*10**6,0,0,0,i,r.END,h,0)
        yield (35000000,1,14000000,24000000,0,r.GPU,0,0)

    def test_intersection(self):
        import overlap
        m=overlap.measure(self.events())
        self.assertEqual(m['frames'],2)
        self.assertEqual(m['recording_ms'],7)
        self.assertEqual(m['multiple_threads_ms'],1)
        self.assertEqual(m['gpu_and_recording_ms'],5)
        self.assertEqual(m['unstamped_recording_ms'],2)
        with self.assertRaises(ValueError):
            overlap.measure(list(self.events())[:-1])
