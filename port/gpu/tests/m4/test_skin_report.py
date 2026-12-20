"""Refuse unexercised arms, a missed control and falsely 'clean' fallback."""
import unittest
from copy import deepcopy
from skin_report import PROGRAMS, verdict, good


def snapshot(n,mode=1):
    return {'mode':mode,'planned':n,'lists':n,'owned_cb':n,'split':0,'diverged':0,'fallback':0,
            'refused':{'deliberate':len(PROGRAMS)} if mode==2 else {},
            'programs':{k:dict(offered=n,sampled=12,same=n if mode==1 else 0,wrong=0,aborted=0,
                 taken=0 if mode==1 else n-int(mode==2),gpu=int(mode!=1),discarded=int(mode==2),
                 damage=dict(control_caught=1,control_missed_original_changed=0,control_missed_original_unchanged=0),
                 results=dict(equal_changed=10,equal_unchanged=0,control_caught=1,different=0,control_missed_original_changed=0))
                        for k in PROGRAMS}}


def sample(n):
    return dict(generator=dict(enabled=True,generated_dispatches=n,passes_run_by_the_loop=0),
                matrices=dict(slots_renamed=n,declined=0,ring_allocation_failed=0),recorded=n,native=dict(submit_failed=0),
                ao=dict(mode='own',live=True,dropped=dict(any=0),ours_whole=n,ours_part=0,game_whole=0),
                simulation=dict(on=True,recorded=n,disagreed=0,unsupported=0,unpublished=0))


class Report(unittest.TestCase):
    def test_bad_output(self):
        for mode in (1,2,3):
            s=snapshot(20,mode)
            verdict(s,mode)
            for k,v in ([('equal_changed',0),('different',1),('control_caught',0),
                          ('control_missed_original_changed',1)] if mode==1 else [('gpu',0),('discarded',2)]):
                x=deepcopy(s)
                row=x['programs']['f9a5a832']
                (row['results'] if mode==1 else row)[k]=v
                with self.assertRaises(ValueError):
                    verdict(x,mode)

    def test_window(self):
        w=dict(first=sample(1),last=sample(20),cave=True,verified=True,before=None,after=None)
        self.assertTrue(good(w,0))
        w['before'],w['after']=snapshot(1,3),snapshot(20,3)
        self.assertTrue(good(w,3))
        self.assertFalse(good(w,0))
        for key in ('fallback','split','diverged'):
            x=deepcopy(w)
            x['after'][key]+=1
            self.assertFalse(good(x,3))
        w['last']['generator']['passes_run_by_the_loop']=1
        self.assertFalse(good(w,3))


if __name__=='__main__':
    unittest.main()
