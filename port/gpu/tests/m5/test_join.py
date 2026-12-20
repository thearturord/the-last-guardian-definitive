# SPDX-License-Identifier: GPL-2.0-or-later
import unittest
from join import linked


class Join(unittest.TestCase):
    def test_scoped(self):
        counts=dict(same_camera=12,lighting_to_forward=12,forward_attachments=84,
                    late_shadow_links=24,fog_boundaries=12,changed_by_transparency=12)
        meta=dict(intervals=12,pairs=8,counts=counts,missing_upstream={})
        files=['a'*64+'  /root with spaces/'+k for k in
               ['dataset.json','libtlggpu.so','frames.jsonl','dispatches.jsonl','pieces']]
        upstream=files+[f'Matched S16 {stage} {i} raw colour pixels 1'
                        for stage in ('leading','sorted') for i in range(12)]+['published masks equal 12/12',
            'Recorded commands with native geometry (2 and 3 frames): reference vs raw 2, 1, 0 pixels',
            'PASS through both forward lists. The subsequent combined scene remains imported.']
        display=files+[line for i in range(12) for line in [
            f'Carry {i} raw 1 fog 1 secondary 1 temporal input 0',
            f'fog {i} exact, erased source changed 14 pixels, decal changes 1',
            'late mask and 2 indexed draws exact, omission caught']]+[
            'Temporal 12 exact, history links 8']+[
            f'Matched layers {i} temporal 1 particles 1' for i in range(12)]+[
            f'Matched HDR reference {i} raw 2' for i in range(12) if (i+1)%3]+[
            f'Published display input {i}' for i in range(12) if (i+1)%3]+[
            'M5 HDR: 8 reference, 8 repeat, 8 separate submissions, 57600 texels each']*2+[
            'PASS one-bit matched HDR control']+[f'control {k} sensitive 12 / 12' for k in (1,2,3)]+[
            'PASS 8 matched display outputs through HDR. Upstream imports, active UI and scanout excluded.']
        self.assertEqual(linked(meta,upstream,display)['display_pairs'],8)
        self.assertEqual(linked(meta,upstream,display)['hdr_raw'],16)
        with self.assertRaises(ValueError):
            linked(meta,upstream,[s.replace('display input 0','display input 1') for s in display])
        for sample in [upstream,display]:
            for i,line in enumerate(sample):
                sample[i]=line.replace('a'*64,'b'*64) if i<5 else ''
                with self.assertRaises(ValueError):
                    linked(meta,upstream,display)
                sample[i]=line
        for label,bad in [('raw 1','raw 2'),('input 0','input 57601')]:
            with self.assertRaises(ValueError):
                linked(meta,upstream,display[:5]+[display[5].replace(label,bad)]+display[6:])
        for k in counts:
            counts[k]-=1
            with self.assertRaises(ValueError):
                linked(meta,upstream,display)
            counts[k]+=1


if __name__=='__main__':
    unittest.main()
