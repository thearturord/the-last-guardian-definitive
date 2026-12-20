# SPDX-License-Identifier: GPL-2.0-or-later
import unittest
from screen import review as screen_review
from retirement import verify, audit
from cascades.live import judge as layers
from display_stage.live import judge
from recovery import check
from transitions import window
from compute_extra.counts import check as survey

def picture():
    return dict(control_caught=0,control_missed_original_unchanged=0,control_missed_original_changed=0,
                different=0,equal_changed=1,equal_unchanged=0)

class TestClose(unittest.TestCase):
    def test_display_receipts(self):
        def row(n):
            return dict(more=dict(conversion=dict(enabled=True,published=n,acquired=n,
                frame_submitted=n,fence_completed=n-1,sample_completed=n-1,
                unavailable=0,replaced=0,skipped=0,wrong_buffer=0),
                presenter=dict(frames_shown=n),
                late=dict(on=True,units=n,units_reading_in_place=n,checked=n,ranges_hashed=n,
                          bytes_hashed=n*4,ranges_too_large=0,unreadable=0,dropped=0,
                          changed_ranges=0,changed_units=0)),
                post=dict(triangles=dict(offered=[n]*4,issued=[n]*4,gpu=[n]*4)))
        rows=[row(4),row(8)]
        self.assertEqual(verify(rows)['unconfirmed'],1)
        self.assertEqual(audit(rows)['checked'],8)
        for key in ('unavailable','replaced','skipped','wrong_buffer','frame_submitted','fence_completed','sample_completed'):
            bad=row(8)
            bad['more']['conversion'][key]=1
            with self.assertRaises(ValueError):
                verify([row(4),bad])
        under=row(8)
        under['post']['triangles']['gpu'][3]=4
        with self.assertRaises(ValueError):
            verify([row(4),under])
        under=row(8)
        under['post']['triangles']['issued'][3]-=1
        with self.assertRaises(ValueError):
            verify([row(4),under])
        rows[-1]['more']['late']['changed_ranges']=1
        with self.assertRaises(ValueError):
            audit(rows)

    def test_five_commands(self):
        c=picture()
        c.update(equal_changed=6,control_caught=5)
        names=dict(half_depth=12,tile_cull=3,capsules=3,screen=12,blur_x=12,blur_y=12,lighting=12)
        a=dict(mode="check",dropped={},screen_only=dict(plans=9,mode=2,checks=9,controls=4),
               check=dict(complete=12,same_command=names,different_command={},undescribed={},
                          first_difference="",pictures=dict(by_view={"160":c})))
        self.assertEqual(screen_review(a)['caught_at_least'],2)
        for k in names:
            names[k]-=1
            with self.assertRaises(ValueError):
                screen_review(a)
            names[k]+=1
        c["control_caught"]=3
        with self.assertRaises(ValueError):
            screen_review(a)

    def test_require_picture(self):
        for mode in ('verify','recovery','own'):
            self.assertTrue(judge({},mode)['problems'])
        t=dict(offered=[2]*4,issued=[1]*4,discarded=[1]*4,recovery_check=[1]*4)
        sample=dict(mode=1,display_mode=3,triangles=t,display={'matched_with_game_overlays':1},
                    commands=[dict(issued=1)]*16,pictures=dict(by_view={str(i):picture() for i in range(372,376)}))
        self.assertFalse(judge(sample,'recovery')['problems'])
        for row in sample['pictures']['by_view'].values():
            row['different']=1
            self.assertTrue(judge(sample,'recovery')['problems'])
            row['different']=0
        t['recovery_check'][2]=0
        self.assertTrue(judge(sample,'recovery')['problems'])

    def test_every_rollback(self):
        sites=[*range(400,416),*range(432,435),*range(448,451)]
        rows={str(i):picture() for i in sites}
        inp={'m4_post':dict(pictures=dict(by_view=rows))}
        self.assertEqual(len(check(inp)['counts']),22)
        for key in list(rows):
            old=rows.pop(key)
            self.assertEqual(len(check(inp)['missing']),1)
            rows[key]=dict(old, different=1)
            self.assertEqual(len(check(inp)['wrong']),1)
            rows[key]=dict(old, equal_changed=0, equal_unchanged=1)
            self.assertEqual(len(check(inp)['no_change_seen']),1)
            rows[key]=old

    def test_layers(self):
        slots=[dict(differ=0, cache_view_missing=0, cache_lookup_missing=0) for _ in range(4)]
        d=dict(texels=2048**2,before=9,after=9,changed=0)
        sample=dict(frame=0,layer=2,initial=1,target=100,z=False,depth=d)
        report=dict(on=True,sequence_equal=1,sequence_different=0,unsupported=0,
                    slots=slots,depth_samples=[sample])
        self.assertEqual(layers(report)['retained'],[2])
        d.update(after=10,changed=2)
        self.assertTrue(layers(report)['invalid'])
        sample.update(initial=3,z=True,count=17)
        self.assertTrue(layers(report)['invalid'])
        sample.update(matrix=[0]*16)
        self.assertTrue(layers(report)['invalid'])
        sample.update(matrix=[1]+[0]*15)
        self.assertTrue(layers(report)['invalid'])
        d.update(before=2599222487558194051)
        self.assertEqual(layers(report)['visible'],[2])
        self.assertFalse(layers(report)['invalid'])
        report['depth_samples'].append(sample)
        self.assertTrue(layers(report)['invalid'])

    def test_after_boundary(self):
        def row(n):
            t=dict(gpu=[n]*4, issued=[n]*4)
            views={str(i):dict(picture(),equal_changed=n) for i in [242,243,372,373,374,375]}
            fog=dict(ours_whole=n,live=True,dropped={'volume':0},
                     gpu={k:dict(ours_n=n) for k in ('volume','rasterize','aberration')})
            return dict(seconds=n,post=dict(triangles=t,pictures=dict(by_view=views)),
                        others=dict(m4_fog=fog,m4_facing=dict(live=True,recorded=n)))
        a,b=row(1),row(2)
        self.assertEqual(window(a,b)['missing'],[])
        b['post']['pictures']['by_view']['243']['equal_changed']=1
        self.assertEqual(window(a,b)['missing'],['fog'])
        b['post']['triangles']['gpu'][3]=1
        self.assertIn('display',window(a,b)['missing'])
        b['others']['m4_facing']['recorded']=0
        with self.assertRaises(ValueError):
            window(a,b)

    def test_inputs(self):
        def one(shader,x,width,word,expected):
            sample=[x,int(bool(x)),int(bool(x)),64,width,*word]
            result=survey(shader,dict(total=3,missing=0,overflow=0,samples=[(sample,3)]))
            self.assertEqual(result['wrong'],expected)
        for shader in ('3720723f','5d756296'):
            one(shader,3,496,[129]+[0]*7,0)
            one(shader,3,496,[128]+[0]*7,3)
        one('e15f3156',2,96,[1,1,65]+[0]*5,0)
        one('e15f3156',2,96,[65,1,1]+[0]*5,3)
        one('2c06b143',0,0,[0]*8,0)
        one('2c06b143',0,12,[0]*8,3)

if __name__=='__main__':
    unittest.main()
