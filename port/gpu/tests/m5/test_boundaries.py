# SPDX-License-Identifier: GPL-2.0-or-later
import unittest
import versions as v
from test_versions import ev, sample

r,bb=v.r,v.bb
W=1<<63
programs=sorted(bb.LIGHTS)+[bb.COMBINE]


def integrated():
    # Input publication and job creation precede ALL graphics grants.
    # The scene is free to reuse the CPU addresses before recording.
    rows=[]
    for j,size in [(101,448),(102,1920)]:
        rows.extend([ev(r.ENQ,j,(255<<8)|10),ev(bb.SOURCE,j,900+j,j,0),
                     ev(bb.FROZEN,j,j,size,55+j)])
    for i,h in enumerate(programs,1):
        more=int(h!=bb.COMBINE)
        rows.extend([ev(r.ENQ,i,1),ev(bb.BASE,i,31,W,W|8)])
        if more:
            rows.append(ev(bb.EXTRA,i,50+i,0,8))
        rows.extend([ev(bb.CONTRACT,i,h,1,more),ev(v.PREPARED,i),ev(r.HOLD,i)])
    for i,tag in [(11,1),(12,1),(13,2)]:
        rows.extend([ev(r.ENQ,i),ev(v.PREPARED_USE,i,31,0,8)])
        for j,size in [(101,448),(102,1920)]:
            if tag==1:
                rows.append(ev(bb.STREAM,i,j,900+j,j))
            rows.append(ev(v.PREPARED_USE,i,j,0,size))
        rows.extend([ev(v.PREPARED,i,tag,3,1),ev(r.HOLD,i)])
    for j,size in [(101,448),(102,1920)]:
        rows.extend([ev(r.ADD,j,80),ev(r.BEGIN,j),ev(r.USE,j,j,W,W|size),
                     ev(bb.INLINE,j,j,size,55+j),ev(r.END,j)])
    for i,h in enumerate(programs,1):
        more=int(h!=bb.COMBINE)
        rows.extend([ev(v.GRANT,i,0,1),ev(r.ADD,i,81),ev(r.BEGIN,i),
                     ev(r.USE,i,31,W,W|8),ev(v.CHECKED,i,0,1,h)])
        if more:
            rows.append(ev(bb.CHOSEN_USE,i,50+i,0,8))
        rows.extend([ev(bb.CHOSEN,i,h,1 if more else 3,more),ev(r.END,i)])
    for i,tag in [(11,1),(12,1),(13,2)]:
        rows.extend([ev(v.GRANT,i,0,1),ev(r.ADD,i,82),ev(r.NATIVE,i,tag),
                     ev(r.USE,i,31,0,8),ev(r.USE,i,101,0,448),ev(r.USE,i,102,0,1920)])
    return rows


def judge(rows):
    return v.summarize(b''.join(rows),{},contracts=True)[0]


class Boundaries(unittest.TestCase):
    def test_integrated(self):
        verdict=judge(integrated())
        self.assertEqual(verdict['errors'],{})
        b=verdict['boundaries']
        self.assertEqual(b['stats']['frozen_pairs'],6)
        self.assertEqual(b['stats']['recorded_later'],6)
        self.assertEqual(b['paths'],{'native':6,'plain_combine':1})

    def test_shared_stream(self):
        rows=integrated()
        for i in (11,12):
            rows[rows.index(ev(bb.STREAM,i,101,1001,101))]=ev(bb.STREAM,i,101,1001,0xffffffff)
        report=judge(rows)
        self.assertFalse(report['errors'])
        self.assertEqual(report['boundaries']['stats']['shared_packed_streams'],2)

    def test_inherited_tag(self):
        for kind in (4,1):
            rows=integrated()+[ev(r.ENQ,80,kind),ev(v.PREPARED_USE,80,35,0,8),
                    ev(v.PREPARED,80,0,1,1),ev(r.HOLD,80),ev(r.ADD,80,83),
                    ev(r.USE,80,35,0,8),ev(v.CHECKED,80,7<<16,2,bb.COMBINE)]
            report=judge(rows)
            if kind==1:
                self.assertIn('missing_program_contract',report['errors'])
            else:
                self.assertFalse(report['errors'])
                self.assertEqual(report['boundaries']['stats']['other_with_shader_tag'],1)
                rows[-1]=ev(v.CHECKED,80,7<<16,2,programs[1])
                self.assertIn('missing_program_contract',judge(rows)['errors'])

    def test_timing(self):
        rows=integrated()
        early=v.early(bb.prepared(r.EVENT.iter_unpack(b''.join(rows[:rows.index(ev(r.ADD,101,80))]))),
                      {},logical_queues=True,uploads=True)
        self.assertEqual(v.predict(early)[0][11],{7,101,102})
        s=ev(bb.FROZEN,101,101,448,156)
        rows.remove(s)
        rows.insert(rows.index(ev(r.ADD,101,80)),s)
        self.assertIn('late_snapshot',judge(rows)['errors'])

    def test_faults(self):
        for old,new,expected in [
            (ev(bb.CHOSEN,7,bb.COMBINE,3),ev(bb.CHOSEN,7,bb.COMBINE,4),'branch_changed'),
            (ev(bb.CHOSEN_USE,2,52,0,8),ev(bb.CHOSEN_USE,2,53,0,8),'wrong_extra_uses'),
            (ev(bb.CHOSEN,2,programs[1],1,1),b'','unconfirmed_branch'),
            (ev(bb.BASE,4,31,W,W|8),ev(bb.BASE,4,30,W,W|8),'ordinary_uses_changed'),
            (ev(bb.INLINE,101,101,448,156),ev(bb.INLINE,101,101,448,155),'changed_snapshot'),
            (ev(bb.INLINE,101,101,448,156),b'','missing_snapshot'),
            (ev(bb.STREAM,11,101,1001,101),ev(bb.STREAM,11,101,1002,101),'unmatched_stream'),
            (ev(bb.STREAM,11,101,1001,101),ev(bb.STREAM,11,101,1001,0),'unresolved_packed_owner'),
            (ev(r.END,101),ev(r.USE,101,400,0,448)+ev(r.END,101),'upload_reads_borrowed_storage')]:
            rows=integrated()
            rows[rows.index(old)]=new
            with self.subTest(fault=expected):
                self.assertIn(expected,judge(rows)['errors'])

    def test_fallback_keeps_prediction(self):
        rows=integrated()
        h=programs[1]
        rows.remove(ev(bb.CHOSEN_USE,2,52,0,8))
        rows[rows.index(ev(bb.CHOSEN,2,h,1,1))]=ev(bb.CHOSEN,2,h,0,0)
        verdict=judge(rows)
        self.assertIn('changed_binding',verdict['errors'])
        self.assertIn('non_native_branch',verdict['errors'])
        self.assertFalse(verdict['boundaries']['errors'])
        self.assertEqual(verdict['boundaries']['paths']['fallback'],1)
        rows[rows.index(ev(r.USE,2,31,W,W|8))]=ev(r.USE,2,32,W,W|8)
        self.assertIn('ordinary_uses_changed',judge(rows)['boundaries']['errors'])

    def test_original_only(self):
        import recovery
        rows=integrated()
        with self.assertRaisesRegex(ValueError,'recovery job'):
            recovery.original_only(b''.join(rows),{})
        for i,h in enumerate(programs[:6],1):
            rows.remove(ev(bb.CHOSEN_USE,i,50+i,0,8))
            rows[rows.index(ev(bb.CHOSEN,i,h,1,1))]=ev(bb.CHOSEN,i,h,0,0)
        self.assertEqual(recovery.original_only(b''.join(rows),{}),10)
        rows[rows.index(ev(r.USE,2,31,W,W|8))]=ev(r.USE,2,32,W,W|8)
        with self.assertRaisesRegex(ValueError,'recovery job'):
            recovery.original_only(b''.join(rows),{})

    def test_reference_layout(self):
        self.assertEqual(bb.shape([(('buffer',1),10,18,0),(('buffer',2),0,8,0),
                                   (('image',1),0,1,1)]),{(0,8):2,(1,0):1})
        refs={h:bb.Counter({(0,16):1}) for h in programs}
        v1=v.summarize(b''.join(integrated()),{},contracts=True,reference=refs)[0]
        self.assertEqual(v1['errors']['reference_layout'],7)
        self.assertIn('combine_alias',v1['errors'])

    def test_incomplete(self):
        for old in [ev(bb.EXTRA,3,53,0,8),ev(bb.SOURCE,102,1002,102,0)]:
            rows=integrated()
            rows.remove(old)
            with self.assertRaises(ValueError):
                judge(rows)

    def test_no_lighting(self):
        self.assertIn('absent_252f2091',judge(sample())['errors'])


if __name__=='__main__':
    unittest.main()
