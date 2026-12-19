"""Small verdict checks, independent of the test machine."""
import unittest
from copy import deepcopy
from particle_monitor import check_settings
from particle_report import check_log, checked_window, chain_check, together, window


class Report(unittest.TestCase):
    def setUp(self):
        image = dict(wrong=0, split=0, taken=20, gpu=19, discarded=1,
                     changed_equal=16, restored=1, fallbacks=1)
        self.rep = {k:image.copy() for k in ('chain','chain_low','full','reduced')}
        self.rep.update(mode=2, published=60, detected=[1,2,1],
                        refused={'deliberate':2,'composite-deliberate':1})
        self.row = dict(cave=True, verified=True, work={'frames':80})
        for i,k in enumerate(('first','last')):
            self.row[k]=dict(
                ao=dict(mode='own', live=True, game_whole=2, ours_part=3,
                        ours_whole=10+i*80,dropped={'capsules':0}),
                simulation=dict(on=True,recorded=20+i*100,disagreed=0,unsupported=0,unpublished=0))
        for i,k in enumerate(('before','after')):
            r=deepcopy(self.rep)
            r['mode']=3
            for key in ('chain','full','reduced'):
                r[key].update(gpu=18+i*80,taken=20+i*80)
            self.row[k]=r

    def test_host_fault(self):
        with self.assertRaises(ValueError):
            check_log('host fault (signal 11) in /usr/lib64/libvulkan_radeon.so')

    def test_manifest(self):
        fixed=[b'TLG_RESOLUTION=320x180',b'TLG_VKB_AA=off']
        wanted=['TLG_M4_S21_COMPOSE=1','TLG_M4_AO=1']
        check_settings(fixed+[k.encode() for k in wanted],wanted)
        for bad in (fixed,fixed+[b'TLG_M4_S21_COMPOSE=0',b'TLG_M4_AO=1']):
            with self.assertRaises(RuntimeError):
                check_settings(bad,wanted)

    def test_exercise(self):
        chain_check(self.rep,True)
        for key in ('chain','full','reduced','chain_low'):
            for field,bad in [('wrong',1),('split',1)]+(
                [('changed_equal',0),('restored',0)] if key.startswith('chain') else []):
                r=deepcopy(self.rep)
                r[key][field]=bad
                with self.assertRaises(ValueError):
                    chain_check(r,True)
        for i in range(3):
            r=deepcopy(self.rep)
            r['detected'][i]=0
            with self.assertRaises(ValueError):
                chain_check(r,True)

    def test_timing(self):
        self.assertTrue(together(self.row,True) and window(self.row,True,True))
        self.assertFalse(window(self.row,True,False))
        self.assertFalse(window(self.row,True,True,2))
        for group,key,bad in [('ao','game_whole',3),('ao','ours_part',4),
                              ('ao','live',False),('ao','dropped',{'screen':1}),
                              ('simulation','recorded',20),('simulation','on',False),
                              ('simulation','disagreed',1)]:
            row=deepcopy(self.row)
            row['last'][group][key]=bad
            self.assertFalse(together(row,True))
        for key in ('chain','full','reduced'):
            for field,bad in [('gpu',18),('taken',20),('fallbacks',2),('wrong',1),('split',1)]:
                row=deepcopy(self.row)
                row['after'][key][field]=bad
                self.assertFalse(window(row,True,True))
        self.row['verified']=False
        self.assertFalse(window(self.row,True,True))

    def test_check_window(self):
        self.row['before']['mode']=self.row['after']['mode']=1
        self.assertFalse(checked_window(self.row))
        self.row['after']['chain']['changed_equal']+=1
        self.assertFalse(checked_window(self.row))
        self.row['after']['chain_low']['changed_equal']+=1
        self.assertTrue(checked_window(self.row))
        self.row['after']['reduced']['fallbacks']+=1
        self.assertFalse(checked_window(self.row))


if __name__=='__main__':
    unittest.main()
