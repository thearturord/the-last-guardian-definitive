# SPDX-License-Identifier: GPL-2.0-or-later
import unittest
import first_batch as fb
import first_trace as ft
from test_parallel import fixture


class Head(unittest.TestCase):
    def test_pace(self):
        f=fixture()
        for row in [f['before'],*f['windows'],f['after']]:
            row['head']=dict(weight=32,timing=False,rows=[],cuts=46)
            row['head_start']=10
        self.assertIsNone(fb.validate(f,32,False))
        for w,t in ((0,False),(32,True)):
            with self.assertRaises(ValueError):
                fb.validate(f,w,t)
        f['windows'][1]['head']['cuts']-=1
        with self.assertRaises(ValueError):
            fb.validate(f,32,False)

    def test_gaps(self):
        p=dict(previous=10,decision=13,begin=14,end=19,sent=23,stage0=20,stage1=22,gpu0=23,gpu1=30,next=34)
        t=fb.timings([p]*31)['median_ms']
        self.assertEqual(t['both_gaps'],14/1e6)
        self.assertEqual(t['after_submit_notice'],0)
        self.assertEqual(t['recording_outside_stamps'],5/1e6)
        p.update(stage0=0,stage1=0,previous=17)
        t=fb.timings([p]*31)['median_ms']
        self.assertEqual(t['both_gaps'],10/1e6)
        self.assertEqual(t['recording_outside_stamps'],2/1e6)
        p['sent']=18
        with self.assertRaises(ValueError):
            fb.timings([p]*31)

    def trace(self, early=False):
        for frame in range(1,36):
            v=2*frame
            yield (2,frame,0,0,0,ft.s.VERDICT,0,0)
            for x,h in ((v,1),(v+1,2)):
                yield (3,0,0,0,x,ft.r.RELEASE,0,0)
                yield (4,x,0,0,x,ft.r.ADD,0,0)
                yield (1 if early else 5,x,0,0,x,ft.r.BEGIN,h,0)
                yield (6 if h==1 else 12,0,0,0,x,ft.r.END,h,0)
                yield (7 if h==1 else 13,x,0,0,0,ft.r.SUBMIT,0,0)
                yield (17,x,9,10,0,ft.r.GPU,0,0)
            yield (18,frame,v+1,0,0,ft.s.CLOSED,0,0)

    def test_partial_and_absent_writers(self):
        class Source:
            unknown={3}
            uses={1:[('buffer',0,4,True)],2:[('buffer',2,6,False)]}
        both=ft.classify(Source,[1,2,3])
        self.assertEqual(both['reads_prior_prefix_write'],1)
        self.assertEqual(both['reads_outside_prefix'],1)
        self.assertEqual(both['unclassified'],1)
        self.assertEqual(ft.classify(Source,[2])['reads_prior_prefix_write'],0)

    def test_approval(self):
        counts=ft.analyze(self.trace())['counts']
        self.assertEqual(counts['first_gpu_intersects_second_recording'],33)
        self.assertEqual(counts['distinct_workers'],33)
        with self.assertRaises(ValueError):
            ft.analyze(self.trace(True))
