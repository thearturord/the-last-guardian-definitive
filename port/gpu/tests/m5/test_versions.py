# SPDX-License-Identifier: GPL-2.0-or-later
import random
import unittest
import versions as v

r = v.r


def ev(k, i, a=0, b=0, c=0):
    return r.EVENT.pack(0, a, b, c, i, k, 0, 0)


def sample():
    rows=[]
    for i,tag in [(10,0),(11,0),(12,1)]:
        rows.append(ev(r.ENQ,i,int(tag==0)))
        write=0 if tag else 1<<63
        rows.append(ev(v.PREPARED_USE,i,44,write,write|8))
        rows.append(ev(v.PREPARED,i,tag,1,1))
        rows.append(ev(r.HOLD,i))
    for i in [10,11,12]:
        rows.append(ev(v.GRANT,i,0,9))
        rows.append(ev(r.ADD,i,101+(i==12)))
        if i==12:
            rows.append(ev(r.NATIVE,i,1))
        write=0 if i==12 else 1<<63
        rows.append(ev(r.USE,i,44,write,write|8))
        rows.append(ev(v.CHECKED,i,2<<16,1,0x100+i))
    return rows


class Versions(unittest.TestCase):
    def test_partial(self):
        key=('buffer',1)
        s=v.Frontier()
        s.write(key,0,64,1)
        s.write(key,12,16,2)
        s.write(key,8,14,3)
        self.assertEqual(s.prior(key,0,32),({1,2,3},0))
        self.assertEqual(s.prior(key,9,16),({2,3},0))
        self.assertEqual(s.prior(key,62,70),({1},6))
        self.assertEqual(s.prior(('image',1),0,1),(set(),1))

    def test_random(self):
        rng=random.Random(7405)
        for _ in range(100):
            source=v.Source()
            state=[None]*128
            previous=[]
            for i in range(1,51):
                start,stop=sorted(rng.sample(range(129),2))
                prior=set(state[start:stop])-{None}
                previous.append(prior)
                write=rng.randrange(2)
                if write:
                    state[start:stop]=[i]*(stop-start)
                source.order.append(i)
                source.uses[i].add((('buffer',1),start,stop,write))
            deps,roots=v.predict(source)
            self.assertEqual(list(deps.values()),previous)
            self.assertEqual((deps,roots),v.oracle(source))

    def test_aliased(self):
        mappings={1:(4,0,64),2:(4,32,64)}
        self.assertEqual(v.decode(1,32,64,mappings),v.decode(2,0,32,mappings))
        with self.assertRaises(ValueError):
            v.decode(2,64,v.ALL,mappings)

    def test_valid(self):
        summary,rows=v.summarize(b''.join(sample()),{})
        self.assertFalse(summary['errors'])
        self.assertEqual(rows[0]['writers'],[[11,'0000010b',101]])
        self.assertEqual(summary['previous'],{'0000010a -> 0000010b':1})
        self.assertEqual(summary['groups'][1]['same_grant'],1)

    def test_grants_held_out(self):
        raw=b''.join(sample())
        allowed=(r.ENQ,r.HOLD,v.PREPARED,v.PREPARED_USE)
        clean=v.early((x for x in r.EVENT.iter_unpack(raw) if x[5] in allowed),{})
        self.assertEqual(v.predict(clean)[0],{10:set(),11:{10},12:{11}})

    def test_projected_routes(self):
        src=v.Source()
        src.order=[10,11,12,13,14]
        src.draws={12:1,13:2,14:1}
        key=('buffer', 7)
        src.uses[10].add((key,0,20,1))
        src.uses[11].add((key,0,30,1))
        for i in src.draws:
            src.uses[i].update([(key,10,20,0),(key,20,40,0)])
        plans=list(v.slices(src))
        self.assertEqual(plans[0][1],[(10,[(key,10,20)]),(11,[(key,10,30)]),
                                      (12,[(key,10,40)])])
        self.assertEqual(len(plans[1][1]),3)
        self.assertEqual(len(plans[2][1]),1)
        src.unknown.add(10)
        with self.assertRaises(ValueError):
            list(v.slices(src))

    def test_intervening_upload(self):
        rows=sample()
        idx=rows.index(ev(r.ADD,12,101+1))
        rows[idx:idx]=[ev(r.ADD,51,101),ev(r.USE,51,44,1<<63,(1<<63)|8)]
        summary,cases=v.summarize(b''.join(rows),{})
        self.assertEqual(summary['metrics']['whole_stream_differs'],1)
        self.assertEqual(cases[0]['other_writers'],[51])
        self.assertEqual(summary['groups'][1]['replaced_parents'],1)

    def test_other_logical_queue(self):
        rows=sample()
        rows[4]=ev(r.ENQ,11,1 | (3<<8))
        summary,_=v.summarize(b''.join(rows),{})
        self.assertFalse(summary['errors'])
        self.assertEqual(summary['logical_queues']['other_dispatches'],{'0000010b':1})
        rows[6]=ev(v.PREPARED,11,0,1,0)
        gap=v.summarize(b''.join(rows),{})[0]['logical_queues']
        self.assertEqual(gap['opaque'],{'0000010b':1})
        self.assertEqual(gap['observed_pairs']['missed_dispatch_pairs'],1)
        self.assertEqual(gap['observed_pairs']['extra_pairs'],1)
        with self.assertRaisesRegex(ValueError,'side lane'):
            v.summarize(b''.join(rows)+ev(r.ROUTE,11),{})

    def test_upload_timing(self):
        for event,field in [(True,'before_hold'),(False,'after_hold'),(None,'unknown')]:
            rows=sample()
            rows[11:11]=[ev(r.ENQ,51,(255<<8)|v.UPLOAD)]
            if event:
                rows.insert(12,ev(r.END,51))
            idx=rows.index(ev(r.ADD,12,102))
            rows[idx:idx]=[ev(r.ADD,51,101),ev(r.USE,51,44,1<<63,(1<<63)|8)]
            if event is False:
                rows.append(ev(r.END,51))
            audit=v.summarize(b''.join(rows),{})[0]['logical_queues']
            key='upload_unknown' if event is None else 'upload_recorded_'+field
            self.assertEqual(audit['observed_pairs'][key],1)
            self.assertEqual(audit['upload_jobs_by_write_sizes'],{'(8,)':1})
            self.assertEqual(audit['late_upload_consumers'],{51:[12]} if event is False else {})
            self.assertEqual(audit['observed_pairs']['extra_pairs'],1)

    def test_damage(self):
        for old,new,error in [
            (ev(v.PREPARED,11,0,1,1), ev(v.PREPARED,11,0,1,0),'unknown_declaration'),
            (ev(v.PREPARED_USE,12,44,0,8),ev(v.PREPARED_USE,12,46,0,8),'wrong_predecessors'),
            (ev(r.ADD,11,101),ev(r.ADD,11,103),'future_value'),
            (ev(r.NATIVE,12,1),ev(r.NATIVE,12,2),'wrong_tags'),
            (ev(v.GRANT,11,0,9),b'','no_grant'),
            (ev(r.USE,12,44,0,8),ev(r.USE,12,44,0,9),'wrong_imports')]:
            rows=sample()
            rows[rows.index(old)]=new
            self.assertIn(error,v.summarize(b''.join(rows),{})[0]['errors'])

    def test_late(self):
        rows=sample()
        rows[2],rows[3]=rows[3],rows[2]
        with self.assertRaisesRegex(ValueError,'late'):
            v.summarize(b''.join(rows),{})

    def test_no_evidence(self):
        with self.assertRaises(ValueError):
            v.summarize(b'',{})


if __name__=='__main__':
    unittest.main()
