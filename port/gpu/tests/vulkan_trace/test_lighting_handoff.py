# SPDX-License-Identifier: GPL-2.0-or-later
import unittest
from lighting_handoff import await_reports, paired, timer_only, trial, window


def sample(mode):
    a = dict(mode=mode, refused=0, early=0, late=0)
    for k in ('game','native','recovery'):
        a[k] = dict(dispatches=0, gpu=0, ns=0)
    path = dict(game='game', own='native', late='recovery', early='recovery')[mode]
    b = dict(a, **{path:dict(dispatches=60,gpu=20,ns=12345)})
    if mode in ('early','late'):
        b[mode] = 20
    producers = {p:dict(live=True, ours=20, ours_gpu=20,game=0,game_gpu=0)
                 for p in ('shadow','second','geometry')}
    q = dict(closed=15, matches=15, unknown=0, delivery=dict(checked=350),errors={})
    return dict(mode=mode, before=a, after=b, passes=producers,query=q,
                **{k:b[k] for k in ('native','game','recovery')})


class HandoffTest(unittest.TestCase):
    def test_graph(self):
        for mode in ('game','own','early','late'):
            w=sample(mode)
            path='native' if mode=='own' else 'game'
            for i,k in enumerate(('before','after')):
                x=w[k]
                x['tiles']={p:dict(x[p]) for p in ('native','recovery','game')}
                x['mask']=dict(game=0,native=0,game_gpu=0,native_gpu=0,
                               native_ns=0,game_ns=0,checks=32,wrong=0,refused=0)
                x['mask'].update({path:20*i,path+'_gpu':20*i,path+'_ns':2000*i})
                if mode in ('early','late'):
                    x['mask'][mode]=20*i
                    x['tile_'+mode]=20*i
            w['geometry']=[dict(bypass=dict(native_exits=i*20,exit_refusals=0)) for i in range(2)]
            self.assertGreater(window(w)['total_us'],window(w)['us'])
            for counter, key in [(x['mask'],'wrong'), (x['mask'],path+'_gpu'),
                                 (x['tiles']['game'],'dispatches'), (w['geometry'][1]['bypass'],'native_exits')]:
                counter[key]+=40
                with self.assertRaises(ValueError): window(w)
                counter[key]-=40

    def test_windows(self):
        for mode in ('own', 'game','early','late'):
            self.assertEqual(window(sample(mode))['samples'],20)
            w = sample(mode)
            w['passes']['geometry']['game_gpu'] = 1
            with self.assertRaises(ValueError): window(w)
            w = sample(mode)
            w['query']['errors']['changed'] = 1
            with self.assertRaises(ValueError): window(w)
            w = sample(mode)
            w['after'][mode if mode in ('early','late') else 'refused'] = 0 if mode in ('early','late') else 1
            with self.assertRaises(ValueError): window(w)
        w = sample('own')
        w['after']['game'] = w['game'] = dict(dispatches=1, gpu=0, ns=0)
        with self.assertRaises(ValueError): window(w)
        w = sample('own')
        w['native']['gpu'] = 0
        with self.assertRaises(ValueError): window(w)

    def test_late_timer_stays_excluded(self):
        w = sample('own')
        w['before']['recovery'] = dict(dispatches=6, gpu=1, ns=4321)
        w['after']['recovery'] = dict(dispatches=6, gpu=2, ns=9876)
        w['recovery'] = dict(dispatches=0, gpu=1, ns=5555)
        self.assertEqual(timer_only(w), {'recovery': 1})
        with self.assertRaises(ValueError): window(w)
        w['after']['recovery']['dispatches'] += 3
        self.assertEqual(timer_only(w), {})
        w = sample('early')
        w['query']['unknown'] = 1
        with self.assertRaises(ValueError): window(w)

    def test_settle(self):
        old = sample('own')['before']
        old['recovery'] = dict(dispatches=6, gpu=1, ns=438880)
        end = dict(old, recovery=dict(dispatches=9, gpu=2, ns=886600))
        # The new dispatches do not move the pre-window target.
        self.assertEqual(await_reports(old, 'own', lambda: end, lambda _: None)['polls'], 1)
        with self.assertRaises(ValueError):
            await_reports(old, 'own', lambda: old, lambda _: None)
        with self.assertRaises(ValueError):
            await_reports(old, 'late', lambda: end, lambda _: None)

    def test_pairs(self):
        order = 'gaagga'
        windows = [dict(mode='own' if k=='a' else 'game', n=8, ms=[30]*8) for k in order]
        rows = [dict(index=i) for i in (0, 3, 4, 5)]
        self.assertEqual(paired(windows, rows, order), [[4, 5]])
        self.assertEqual(paired(windows[:4], rows[:2], order), [])
        with self.assertRaises(ValueError): paired(windows, rows, 'agagga')
        windows[-1]['ms'] = []
        with self.assertRaises(ValueError): paired(windows, rows, order)

    def test_link(self):
        lines = []
        for i in range(1,33):
            bad = int(i%4==0)
            lines.append(f'light-check serial={i} control={bad} stages=0,0,{bad} '
                         f'first=57600,57600,{0 if bad else 57600} timeline=1,2,3 '
                         f'atlas={500+i} producers=7 camera=1')
        self.assertEqual(len(trial(lines)['ordinary']),24)
        for tag in ('camera=0','producers=3'):
            with self.assertRaises(ValueError):
                trial([s.replace('producers=7 camera=1',tag+' '+('camera=1' if tag=='producers=3' else 'producers=7'))
                       if 'control=1' in s else s for s in lines])
        lines[-1] = lines[-1].replace('atlas=532','atlas=531')
        with self.assertRaises(ValueError): trial(lines)


if __name__ == '__main__':
    unittest.main()
