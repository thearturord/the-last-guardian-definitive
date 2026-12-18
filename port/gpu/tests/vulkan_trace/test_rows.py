# SPDX-License-Identifier: GPL-2.0-or-later
"""Run with python3 -B tests/vulkan_trace/test_rows.py. No game or driver."""
import unittest

from camera_reuse import entry_loads, footprint, selection, forward_resources, forward_blend, forward_pair, forward_upload
from rows import parse, bind, intervening, ordinary
from row_memory import spans
from tables import latest


class Mapping(unittest.TestCase):
    def setUp(self):
        self.row='101 320 180 0 0 50 18 2 4 9 5 0:1:3:8:24 3:2:5 4:3:6'
        self.draw=[6,7,30,'DrawIndexed',dict(firstIndex=50,indexCount=18,targets=[[],[]],
                                           sets=[444],descriptors=[])]
        self.slots={(444,0,0):[(1,dict(buffer=70))],
                    (444,1,3):[(4,dict(buffer=24,offset=0,range=32)),
                               (60,dict(buffer=25,offset=0,range=32))],
                    (444,2,5):[(11,dict(sampler=23))],
                    (444,3,6):[(12,dict(imageView=55))]}
        self.trace=({7:(40,91,101)}, {55:808}, {70:28,24:32,25:32}, self.slots)

    def test_forward_pair(self):
        import copy
        seq=[]
        for writes in (False,True):
            dyn=dict(depth=writes,depthTest=True,depthBounds=False,
                     depthCompare='VK_COMPARE_OP_LESS_OR_EQUAL')
            for face in ('0x00000001','0x00000002'):
                for name,val in [('Compare','VK_COMPARE_OP_ALWAYS'),('Ref',0),
                                 ('Mask',255),('CompareMask',255)]:
                    dyn['stencil'+name+face]=val
            for op in ('BeginRendering','DrawIndexed','EndRendering'):
                seq.append([len(seq)+20,2,0,op,dict(dynamic=dyn)])
        def check(rows):
            return forward_pair(rows,[rows[1],rows[4]],[1])
        self.assertEqual(check(seq),[seq[1]])
        for i,k,v in [(1,'depth',True),(4,'depth',False),(4,'depthTest',False),
                      (1,'depthBounds',True),(1,'depthCompare','VK_COMPARE_OP_LESS'),
                      (4,'stencilCompare0x00000002',None),(1,'stencilRef0x00000001',3),
                      (4,'stencilCompareMask0x00000001',0),(4,'stencilMask0x00000002',0)]:
            bad=copy.deepcopy(seq)
            bad[i][4]['dynamic'][k]=v
            with self.assertRaises(ValueError): check(bad)
        for i,k,v in [(2,3,'Draw'),(3,1,1),(3,3,'CopyImage')]:
            bad=copy.deepcopy(seq)
            bad[i][k]=v
            with self.assertRaises(ValueError): check(bad)

    def test_forward_upload(self):
        kinds=['indexed']*11+['ordinary']*2+['indexed','push']
        earlier=[dict(kind=k,event=i+10,submit=15 if i<11 else 16,buffers=[[6,120,12288]])
                 for i,k in enumerate(kinds)]
        memory={'5':(12,0,50000),'6':(17,0,20000),'8':(17,100,15000)}
        def transfer(seq,off=0,n=12308,sub=16):
            return [seq,sub,0,'CopyBuffer',dict(srcBuffer=5,dstBuffer=8,
                    pRegions=[dict(srcOffset=100,dstOffset=off,size=n)])]
        def run(*rows):
            return forward_upload(rows,earlier,memory)
        self.assertTrue(run(transfer(19))['split'])
        for bad in ([],[transfer(19,1)],[transfer(21)],[transfer(19,sub=15)],
                    [transfer(19),transfer(20,20,1)],[transfer(19,0,12307)]):
            with self.assertRaises(ValueError): run(*bad)
        earlier[12]['buffers'][0][1]+=1
        with self.assertRaises(ValueError): run(transfer(19))

    def test_camera_storage(self):
        memory={'1':(88,10,20),'2':(88,30,12),'3':(89,10,20)}
        self.assertEqual(footprint([1,2,3,1],memory),dict(images=3,allocations=2,bytes=52))
        for bad in ((88,29,12),(88,9,2),(88,30,0),(0,30,12)):
            with self.assertRaises(ValueError): footprint([1,2],dict(memory,**{'2':bad}))

    def test_camera_entry(self):
        import copy
        data=[]
        for i,k in enumerate([5,4,2,3]):
            a=dict(image=k,rangeCount=1,pRanges=[dict(aspectMask='0x00000006' if k==5 else '0x00000001',
                   baseMipLevel=0,levelCount=1,baseArrayLayer=0,layerCount=1)])
            if k==5:
                a['pDepthStencil']=dict(depth=1.,stencil=128)
            else:
                a['pColor']=dict(uint32=[0]*4)
            data.append([i,0,0,'ClearDepthStencilImage' if k==5 else 'ClearColorImage',a])
        data.append([4,0,0,'BeginRendering',[[n,'LOAD','STORE'] for n in (0,1,2,3,4,5,5)]])
        data.append([5,0,0,'CopyImage',{}])
        self.assertEqual(entry_loads(data,5,5)['preserved'],[0,1])
        for i in range(5):
            bad=copy.deepcopy(data)
            if i==0: bad[0][-1]['pDepthStencil']['stencil']=0
            if i==1: bad[1][-1]['image']=0
            if i==2: bad[2][-1]['pRanges'][0]['levelCount']=2
            if i==3: bad[3][-1]['pColor']['uint32'][2]=1
            if i==4: bad[4][-1][0][1]='CLEAR'
            with self.assertRaises(ValueError): entry_loads(bad,5,5)

    def test_forward_blend(self):
        first=dict(blendEnable=True,srcColorBlendFactor='VK_BLEND_FACTOR_SRC_ALPHA',
                   dstColorBlendFactor='VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA',colorBlendOp='VK_BLEND_OP_ADD',
                   srcAlphaBlendFactor='VK_BLEND_FACTOR_ONE',dstAlphaBlendFactor='VK_BLEND_FACTOR_ZERO',
                   alphaBlendOp='VK_BLEND_OP_ADD')
        states=[first]+[dict(blendEnable=False)]*5
        forward_blend(states,set())
        with self.assertRaises(ValueError): forward_blend(states,{'VK_DYNAMIC_STATE_COLOR_BLEND_ENABLE_EXT'})
        for k in first:
            with self.assertRaises(ValueError): forward_blend([dict(first,**{k:False})]+states[1:],set())

    def test_forward_resources(self):
        roles=[10,20,30,40,50,60,808,70,80,90]
        self.draw[4].update(targets=[[n,'LOAD','STORE'] for n in (60,10,30,40,50,80,20,20)],
                            instanceCount=1,pipeline=111,
                            dynamic=dict(depth=True,stencil=True,color=[15]*6,
                                         stencilOp0x00000001=['KEEP']*3,stencilOp0x00000002=['KEEP']*3))
        row=parse(self.row.replace('320 180 0','320 180 6'))
        key=row[:2]
        extra={key:[row]}
        def read(unique=None):
            return forward_resources([self.draw],roles,self.trace,extra,set() if unique is None else unique)
        seen=set()
        found=read(seen)
        self.assertEqual(found[0]['images'],[808])
        self.assertTrue(found[0]['mask'])
        self.assertFalse(found[0]['depth'])
        with self.assertRaises(ValueError): read(seen)
        extra[key]=[row,row]
        with self.assertRaises(ValueError): read()
        extra[key]=[row]
        roles[6]=909
        with self.assertRaises(ValueError): read()
        roles[6]=808
        self.draw[4]['targets'][-1][0]=70
        with self.assertRaises(ValueError): read()

    def test_mask_selection(self):
        # Both descriptors are installed throughout, only one is named by the row.
        self.slots[444,3,7]=[(12,dict(imageView=56))]
        self.trace[1][56]=909
        self.assertEqual(selection(parse(self.row),self.draw,self.trace,808),[[3,6]])
        other=parse(self.row.replace('4:3:6','4:3:7'))
        self.assertEqual(selection(other,self.draw,self.trace,808),[])
        self.assertEqual(selection(other,self.draw,self.trace,909),[[3,7]])
        for bad in ('101 321','102 320'):
            with self.assertRaises(ValueError):
                selection(parse(self.row.replace('101 320',bad)),self.draw,self.trace,808)
        self.slots[444,3,6].append((35,dict(imageView=56)))
        with self.assertRaises(ValueError): selection(parse(self.row),self.draw,self.trace,808)

    def test_plain_set(self):
        self.assertIsNone(ordinary(self.draw,self.trace))
        self.slots.clear()
        for i in range(32):
            self.slots[444,i,0]=[(12,dict(buffer=24,offset=4,range=2**64-1))]
        actual=ordinary(self.draw,self.trace)
        self.assertEqual(len(actual['uses']),32)
        self.assertEqual(actual['uses'][0][3],['STORAGE_BUFFER',24,4,28])
        self.slots[444,12,0].append((18,dict(sampler=23)))
        with self.assertRaisesRegex(ValueError,'partial'):
            ordinary(self.draw,self.trace)
        self.slots[444,12,0].append((32,dict(sampler=24)))
        with self.assertRaisesRegex(ValueError,'changed'):
            ordinary(self.draw,self.trace)
        self.slots[444,32,0]=[(12,dict(sampler=26))]
        with self.assertRaisesRegex(ValueError,'shape'):
            ordinary(self.draw,self.trace)

    def test_intervening(self):
        def draw(seq,targets):
            return [seq,7,30,'DrawIndexed',dict(sets=[444],targets=targets)]
        stream=[[0,6,25,'UpdateBuffer',dict(dataSize=65536)],
                draw(1,[[8],[]]),draw(2,[[9],[]]),draw(3,[[9],[],[]]),
                [4,7,40,'DispatchIndirect',{}]]
        self.assertEqual(list(intervening(stream,4,9)),[stream[1],stream[3]])
        with self.assertRaisesRegex(ValueError,'incomplete'):
            list(intervening(stream[1:],3,9))
        with self.assertRaisesRegex(ValueError,'incomplete'):
            list(intervening(stream[:2]+stream[3:],3,9))

    def test_physical(self):
        self.assertEqual(list(spans([(7,8,15),(7,0,9),(7,10,14),(7,16,19),(8,1,7)])),
                         [(7,0,15),(7,16,19),(8,1,7)])

    def test_copy(self):
        writes=[(15,(2,6,9),1),(17,(3,6,9),2),(20,(2,6,9),3)]
        self.assertEqual(latest(writes,(2,6,9),20),(15,1))
        with self.assertRaisesRegex(ValueError,'missing'):
            latest(writes,(2,6,9),15)
        writes.append((21,(2,8,9),4))
        with self.assertRaisesRegex(ValueError,'partial'):
            latest(writes,(2,6,9),22)

    def test_inline_upload(self):
        writes=[(15,(2,4,65540),None),(16,(2,65540,94212),None)]
        self.assertEqual(latest(writes,(2,4,94212),17),(16,None))
        for bad in [writes[:1],writes[1:],[(14,writes[0][1],None),writes[1]],
                    [writes[0],(16,(2,65541,94212),None)],
                    [writes[0],(16,(2,65539,94212),None)],
                    [(15,writes[0][1],7),writes[1]]]:
            with self.assertRaises(ValueError):
                latest(bad,(2,4,94212),17)

    def test_exact_row(self):
        m=bind(parse(self.row),self.draw,self.trace)
        self.assertEqual(m['uses'],[(1,3,4,['STORAGE_BUFFER',24,8,24]),
                                    (2,5,11,['SAMPLER',23]),(3,6,12,['IMAGE',808])])
        self.assertEqual(m['table'],[70,8,20])

    def test_reuse(self):
        self.trace[0][7]=(90,91,101)
        self.draw[2]=80
        self.assertEqual(bind(parse(self.row),self.draw,self.trace)['uses'][0][3][1],25)
        self.draw[2]=30
        with self.assertRaisesRegex(ValueError,'changed before submission'):
            bind(parse(self.row),self.draw,self.trace)

    def test_refusals(self):
        for old,new,why in [('101','102','timeline'),(' 50 ',' 51 ','signature'),
                            ('0:1:3','0:1:8','not written'),(' 18 2 ',' 18 3 ','host buffer'),
                            ('8:24','9:24','outside'),('4:3:6','3:3:6','overlapping'),
                            (' 4:3:6','','incomplete'),('8:24','8:0','invalid field')]:
            with self.subTest(why=why), self.assertRaisesRegex(ValueError,why):
                bind(parse(self.row.replace(old,new)),self.draw,self.trace)
        self.slots[(444,1,3)].pop(0)
        with self.assertRaisesRegex(ValueError,'not written'):
            bind(parse(self.row),self.draw,self.trace)


if __name__=='__main__':
    unittest.main()
