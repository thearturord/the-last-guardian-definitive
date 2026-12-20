# SPDX-License-Identifier: GPL-2.0-or-later
import unittest
import handoff as h


class Ticket(unittest.TestCase):
    def setUp(self):
        self.decl=[(('buffer',31),20,60,0),(('buffer',33),0,4,1),(('image',31),0,1,0)]
        self.args=dict(job=1,decl=self.decl,actual=set(self.decl),
                       readings={0:(0x1234,17),2:(0x22,30)},
                       versions={0:(3,9,9),2:(1,0,0)},
                       cuts={1:(7,9,12)},grant={1:(0,7,0)},keep={1:(7,2,2)})

    def test_partial(self):
        self.assertEqual([x[-1] for x in h.check_job(**self.args)],['unchanged','unwatchable'])
        self.args['versions'][0]=(h.CHANGE,9,10)
        self.args['keep'][1]=(7,1,2)
        self.assertEqual(h.check_job(**self.args)[0][-1],'rewritten')

    def test_missing_or_damaged(self):
        for key,value in [
            ('grant',{1:(1,7,0)}),('grant',{1:(0,6,0)}),('grant',{1:(0,7,1)}),
            ('cuts',{}),('keep',{}),('keep',{1:(7,1,2)}),('readings',{0:(0x1234,17)}),
            ('versions',{0:(3,9,8),2:(1,0,0)}),('versions',{0:(2,9,9),2:(1,0,0)}),
            ('actual',{self.decl[2],(('buffer',31),21,60,0)})]:
            with self.subTest(key=key,value=value),self.assertRaises(ValueError):
                h.check_job(**{**self.args,key:value})

    def test_clock(self):
        for b,c,want in [(0,4,'open_at_cut'),(4,8,'open_at_bind'),(5,5,'unchanged')]:
            self.assertEqual(h.classify(3,10,1,5,5,b,c),want)
        self.assertEqual(h.classify(3,10,1,0,0,0,0),'no_announced_write')
        for flags in (h.UNKNOWN,h.BUSY,h.REBIND):
            self.assertNotEqual(h.classify(flags,0,0,0,0,0,0),'unchanged')
        with self.assertRaises(ValueError):
            h.classify(3,10,1,5,5,6,5)


class Cut(unittest.TestCase):
    def test_graph_to_gpu(self):
        r=h.r
        def event(k,i,a=0,b=0,c=0):
            return r.EVENT.pack(1,a,b,c,i,k,0,0)
        read=event(h.READ,1,0,0x10000,11)
        ticket=event(h.KEEP,1,8,1,1)
        submit=event(r.SUBMIT,0,10)
        w=1<<63
        trace=b''.join([
            event(r.ENQ,1,1),event(h.v.PREPARED_USE,1,100,0,32),
            event(h.v.PREPARED_USE,1,200,w,w+16),event(h.v.PREPARED,1,0,2,1),
            event(r.HOLD,1),event(r.ENQ,2),event(h.v.PREPARED_USE,2,200,0,16),
            event(h.v.PREPARED,2,2,1,1),event(r.HOLD,2),
            read,event(h.VERSION,1,3<<32,1,1),event(h.CUT,1,8,3,4),
            event(h.receipts.GRANT,1,0,8),event(r.RELEASE,1),
            event(r.ADD,1,10),event(r.BEGIN,1,10),ticket,event(r.USE,1,100,0,32),
            event(h.v.CHECKED,1,0,0,0xb5a91460),event(r.END,1),
            event(r.NATIVE,2,2),submit])
        result=h.audit(trace,{},10)
        self.assertEqual(result['counts']['jobs_retained'],1)
        self.assertEqual(result['external_reads'],{'unchanged':1})
        for corrupt in [trace.replace(read,b''),trace.replace(ticket,b''),
                        trace.replace(ticket,ticket+ticket),trace.replace(submit,b''),
                        trace.replace(ticket,b'')+ticket]:
            with self.assertRaises(ValueError):
                h.audit(corrupt,{},10)
        with self.assertRaises(ValueError):
            h.audit(trace,{},9)

    def test_ring_and_slack(self):
        ring=(0x10000,128)
        self.assertEqual(h.ring_read(ring,0x10001,1,128),'within_ring')
        self.assertEqual(h.ring_read(ring,0x10001,1,129),'extends_into_slack')
        for address,lo,hi in [(0x10000,1,2),(0x10080,128,129),(0x10001,1,(16<<20)+129)]:
            self.assertEqual(h.ring_read(ring,address,lo,hi),'unidentified')

    def test_next_writer(self):
        order={i:(i//3,i) for i in range(8)}
        writes=[(7,0,100),(5,30,40),(3,0,10),(4,19,21),(1,5,50)]
        self.assertEqual(h.following(writes,order,2,10,20),4)
        self.assertIsNone(h.following(writes,order,7,10,20))

    def test_keep_large_range_separate(self):
        self.assertEqual(h.split_ranges({(1,0,4<<20),(1,20,24),(1,22,32)}),(1,2,12))
