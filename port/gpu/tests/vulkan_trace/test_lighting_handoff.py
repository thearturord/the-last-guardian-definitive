# SPDX-License-Identifier: GPL-2.0-or-later
import unittest
from lighting_handoff import camera_clears, clears_drained
from lighting_handoff import forward_comparison, forward_depth, forward_drained
from lighting_handoff import await_reports, drained, paired, timer_only, trial, window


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
    def test_forward(self):
        a=dict(mode=2,equal=12,changed=5,control=5,wrong=0,failed=0,issued=0,recorded=0,
               early=0,late=0,refused=0,completed=21,last=0)
        forward_comparison(dict(a,mode=1))
        for bad in [dict(issued=1),dict(recorded=2),dict(mode=0),dict(equal=11),dict(changed=0)]:
            check=dict(a,mode=1)
            check.update(bad)
            with self.assertRaises(ValueError): forward_comparison(check)
        for mode in ('game','own','early','late'):
            b=dict(a,completed=80)
            if mode=='own':
                b.update(issued=20,recorded=20,last=81)
            if mode in ('early','late'):
                b[mode]=20
            w=dict(mode=mode,geometry=[dict(forward_depth=s) for s in (a,b)])
            forward_depth(w,20)
            for key in ('issued','recorded','early','late','refused','wrong','failed','control','changed'):
                b[key]+=6
                with self.assertRaises(ValueError): forward_depth(w,20)
                b[key]-=6
            b['mode']=1
            with self.assertRaises(ValueError): forward_depth(w,20)
        end=dict(a,issued=20,recorded=20,last=19)
        forward_drained(end)
        for key in ('last','recorded','issued','completed'):
            with self.assertRaises(ValueError): forward_drained(dict(end,**{key:0}))

    def test_camera_clears(self):
        a=dict(native=0,game=0,recorded=0,submitted=0,refused=0,last=0,completed=5)
        b=dict(a,native=15,recorded=15,submitted=15,completed=30,last=28)
        game=dict(a,game=15)
        clears_drained([b]*4)
        for mode in ('game','own','early','late'):
            end=b if mode=='own' else game
            camera_clears(mode,[a]*4,[end]*4,15)
            with self.assertRaises(ValueError): camera_clears(mode,[a]*4,[end]*3,15)
            for i in range(4):
                for key in ('native','game','recorded','submitted','refused'):
                    bad=[end]*4
                    bad[i]=dict(end,**{key:end[key]+7})
                    with self.assertRaises(ValueError): camera_clears(mode,[a]*4,bad,15)
        with self.assertRaises(ValueError): clears_drained([b]*3+[dict(b,completed=23)])

    def test_camera(self):
        for mode in ('own','late','game','early'):
            w=sample(mode)
            a=dict(native=0,game=0,matched=0,submitted=0,recorded=0,last=5,completed=4,invalid=0)
            b=dict(a,completed=50)
            if mode in ('own','late'):
                b.update(native=20,matched=20,recorded=20,submitted=20,last=49)
                bad=dict(matched=0,submitted=0,recorded=1,game=1,completed=4,last=5)
            else:
                b.update(game=20)
                bad=dict(matched=1,submitted=2,native=1,game=0)
            w['before']['camera_depth']=a
            w['after']['camera_depth']=b
            self.assertIn('depth',window(w))
            for key, value in dict(bad,invalid=1).items():
                saved=b[key]
                b[key]=value
                with self.assertRaises(ValueError): window(w)
                b[key]=saved

    def test_drained(self):
        final=dict(native=34,recorded=34,submitted=34,invalid=0,last=644,completed=645,matched=17)
        drained(final)
        for key, value in dict(native=33,recorded=35,submitted=33,invalid=1,last=0,
                               completed=643,matched=0).items():
            with self.assertRaises(ValueError): drained(dict(final, **{key:value}))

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
