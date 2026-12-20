# SPDX-License-Identifier: GPL-2.0-or-later
import unittest
import lifecycle


class Disrupted(unittest.TestCase):
    def setUp(self):
        self.log=(b'Lua: warp jump s02_TricosCave s02_01_Care_Step1_001\n'
                  b'blocking overlay started\nblocking overlay ended\n'
                  b'Lua: warp stat stage=s02_TricosCave scene=s02_01_Care_Step1_001\n')
        def sample(i):
            v={k:dict(drew='native',ours=4,ours_gpu=4,game=0,game_gpu=0)
               for k in ('geometry','shadow','second')}
            m=dict(log_at=len(self.log),verdict=v,early=0,scheduler=dict(fallback=0,differences=0),
                   seal=dict(sent=i,ack=i,mode=4,failed=0,changed=0,after=0,missing=0),
                   conversion={k:i for k in ('published','sample_completed','acquired',
                                              'frame_submitted','fence_completed')})
            m['conversion'].update(wrong_buffer=0,unavailable=0,skipped=0,replaced=0)
            for k in ('one','two'):
                m[k]=dict(taken=i,lost_views=0,recovery=dict(slots_cleared=0))
            return dict(more=m,seconds=i,events={},others=dict(m4_fog=dict(ours_whole=i)))
        self.rows=[sample(i) for i in range(1,5)]
        self.rows[0]['events']['restart']='JUMP'
        self.rows[1]['events']['loaded']='s02_01_Care_Step1_001'

    def test_restart(self):
        self.assertEqual(lifecycle.visit(self.log,self.rows,'reload')['sent'],1)
        with self.assertRaises(ValueError):
            lifecycle.visit(self.log.replace(b'ended',b'paused'),self.rows,'reload')

    def test_incomplete(self):
        for name,key,bad in [('seal','ack',3),('seal','failed',1),
                             ('conversion','fence_completed',3),('one','taken',3),
                             ('two','lost_views',1),('scheduler','differences',1)]:
            field=self.rows[-1]['more'][name]
            saved=field[key]
            field[key]=bad
            with self.assertRaises(ValueError):
                lifecycle.visit(self.log,self.rows,'reload')
            field[key]=saved

    def test_camera_handback(self):
        self.rows[-1]['more']['verdict']['geometry']['game_gpu']=1
        with self.assertRaises(ValueError):
            lifecycle.visit(self.log,self.rows,'reload')
