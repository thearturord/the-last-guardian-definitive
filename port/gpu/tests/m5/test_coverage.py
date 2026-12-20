# SPDX-License-Identifier: GPL-2.0-or-later
import json
from pathlib import Path
import tempfile
import unittest

from coverage_m5 import inventory


class Coverage(unittest.TestCase):
    def setUp(self):
        tmp=tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.folder=Path(tmp.name)
        rows=[dict(n=n,burst=0,frame_view=100+n%2,**extra)
              for n in range(6) for extra in ({},{'pass':'second_light'},{'pass':'gbuffer'})]
        (self.folder/'frames.jsonl').write_text(''.join(json.dumps(r)+'\n' for r in rows))
        self.frames=[]
        for i in range(6):
            view=100+i%2
            inputs={k:dict(n=i,view=view,reference={'draws':[1]}) for k in ('after24','hdrAfter')}
            snaps={k:[dict(size=[320,180,1,1],piece='x'+str(i))]
                   for k in ('after21','before23','before26','ui28','hdrRead','hdrScene',
                             'fullscreen21','transparent21')}
            snaps['fullscreen21'][0]['piece']='old'
            self.frames.append(dict(n=i,seen_to_the_end=True,s11=dict(view=view),
                late=dict(n=i,view=view,inputs=inputs,snapshots=snaps)))

    def run_check(self):
        data=dict(bursts=1,frames_a_burst=6,whole_frames=self.frames,
                  dispatches=dict(whole_missing_something=0))
        (self.folder/'dataset.json').write_text(json.dumps(data))
        return inventory(self.folder)

    def test_scoped(self):
        x=self.run_check()
        self.assertEqual(x['pairs'],5)
        self.assertEqual(sum(x['missing_upstream'].values()),18)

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
