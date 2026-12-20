# SPDX-License-Identifier: GPL-2.0-or-later
import json
from pathlib import Path
import tempfile
import unittest

from coverage_m5 import inventory, forward_links, fog_links, box_shadows


class Coverage(unittest.TestCase):
    def setUp(self):
        tmp=tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.folder=Path(tmp.name)
        rows=[dict(n=n,burst=0,frame_view=100+n%2,**extra)
              for n in range(6) for extra in ({},{'pass':'second_light'},{'pass':'gbuffer'})]
        (self.folder/'frames.jsonl').write_text(''.join(json.dumps(r)+'\n' for r in rows))
        self.dispatches=[dict(whole=dict(frame=i),program='fog') for i in range(6)]
        self.frames=[]
        for i in range(6):
            view=100+i%2
            inputs={k:dict(n=i,view=view,reference={'draws':[1]}) for k in ('after24','hdrAfter')}
            snaps={k:[dict(size=[320,180,1,1],piece='x'+str(i))]
                   for k in ('after21','before23','before26','ui28','hdrRead','hdrScene',
                             'fullscreen21','transparent21')}
            snaps['fullscreen21'][0]['piece']='old'
            self.frames.append(dict(n=i,seen_to_the_end=True,came_by=dict(fog=1),s11=dict(view=view),
                late=dict(n=i,view=view,inputs=inputs,snapshots=snaps)))

    def run_check(self,left_out=0):
        (self.folder/'dispatches.jsonl').write_text(''.join(json.dumps(r)+'\n' for r in self.dispatches))
        data=dict(bursts=1,frames_a_burst=6,whole_frames=self.frames,
                  given_up=0,dispatches=dict(whole=6,kept=6,left_out=left_out,whole_missing_something=0))
        (self.folder/'dataset.json').write_text(json.dumps(data))
        return inventory(self.folder)

    def test_missing_fog(self):
        with self.assertRaises(ValueError):
            self.run_check(left_out=1)
        self.dispatches[3]['whole']['frame']=4
        with self.assertRaises(ValueError):
            self.run_check()
        self.dispatches.pop(3)
        with self.assertRaises(ValueError):
            self.run_check()

    def test_scoped(self):
        x=self.run_check()
        self.assertEqual(x['pairs'],5)
        self.assertEqual(sum(x['missing_upstream'].values()),18)

    def test_forward_links(self):
        def images():
            return [dict(size=[320,180,1,1],piece=str(k),view=k+1,depth=k==6,stencil=k==6,
                         format=130 if k==6 else 122,parts=[[0]]) for k in range(7)]
        a,b=images(),images()
        b[-1]['view']=8
        frame=dict(n=0,view=42,steps=['before700','after700','before760','after760'],
                   snapshots=dict(after700=a,before760=b))
        for key,name in [('leading_inputs','700'),('inputs','760')]:
            frame[key]=dict(n=0,view=42,list=name,reference=dict(draws=[1]))
        forward_links(frame,0,42)
        for obj,key,bad in [(b[0],'view',0),(b[-1],'piece',''),(b[-1],'stencil',False),
                            (b[4],'piece','changed'),(frame['inputs'],'list','700'),
                            (frame['leading_inputs'],'n',1),(frame['inputs'],'view',99)]:
            old=obj[key]
            obj[key]=bad
            with self.assertRaises(ValueError):
                forward_links(frame,0,42)
            obj[key]=old

    def test_fog_links(self):
        names=['before18a','after18a','before18b','after18b','before19']
        shots={name:[dict(format=122,size=[320,180,1,1],view=5 if i else 3,piece=piece)]
               for i,(name,piece) in enumerate(zip(names,'abbcc'))}
        bindings={k:dict(view=4,n=1,reference=dict(unread=0,draws=[1])) for k in names[1:4:2]}
        late=dict(n=1,view=4,steps=names,targets={k:v[0]['view'] for k,v in shots.items()},
                  snapshots=shots,inputs=bindings)
        src=dict(view=3,piece='a')
        self.assertTrue(fog_links(late,src))
        for d,k,v in [(src,'piece','b'),(shots['before18b'][0],'view',0),
                      (shots['before19'][0],'piece','b'),(bindings['after18a'],'n',0),
                      (bindings['after18b']['reference'],'unread',1),
                      (bindings['after18a']['reference'],'draws',[]),(late,'steps',names[1:])]:
            old=d[k]
            d[k]=v
            with self.assertRaises(ValueError):
                fog_links(late,src)
            d[k]=old

    def test_shadow_bindings(self):
        rows=[{'pass':'second_light','reference':dict(piece='b')},dict(reference=dict(piece='a'))]
        images=[dict(view=i,format=126,size=[2048,2048,1,1],piece=p) for i,p in [(4,'a'),(7,'b')]]
        draws=[dict(ps=dict(images=[[0,1],[0,i]])) for i in (4,7)]
        x=dict(reference=dict(draws=draws),device=dict(textures=images))
        late=dict(inputs=dict(after18b=x))
        box_shadows(late,rows)
        box_shadows(late,rows[::-1])
        draws.reverse()
        with self.assertRaises(ValueError):
            box_shadows(late,rows)

    def test_bad_pair(self):
        frame=self.frames[2]
        late=frame['late']
        for d,k,v in [(frame,'n',0),(frame,'seen_to_the_end',False),(late,'view',101),
                      (late['inputs']['after24'],'n',0),(late['inputs']['hdrAfter'],'view',0),
                      (late['snapshots']['ui28'][0],'piece','draw'),
                      (late['snapshots']['before23'][0],'piece','changed')]:
            old=d[k]
            d[k]=v
            with self.assertRaises(ValueError):
                self.run_check()
            d[k]=old


if __name__=='__main__':
    unittest.main()
