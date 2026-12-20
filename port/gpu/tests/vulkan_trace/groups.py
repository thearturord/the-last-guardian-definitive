# SPDX-License-Identifier: GPL-2.0-or-later
"""Direct bindings or rows resolved by rows.py. Match cull inputs and outputs to indirect draws.
Descriptor compatibility and order are necessary. They cannot establish
that a particular shader lane wrote a particular instance.
"""
from collections import Counter
import json
import sys


def require(ok,detail):
    if not ok:
        raise ValueError(detail)


def check(trace):
    data=list(map(json.loads,open(trace)))
    meta=data.pop()
    require(len(meta['queues'])==1,'multiple queues')
    counts=Counter()
    for i,(_,_,_,op,args) in enumerate(data):
        if op!='DispatchIndirect' or args['offset']!=12:
            continue
        if sum(x[3]=='CopyImageToBuffer' for x in data[i-49:i])<3:
            continue
        counts['frames']+=1
        jobs=data[i-3750:i]
        require(jobs[-1][0]-jobs[0][0]+1==len(jobs),'gap in submission order')
        reads=[(j,b) for j,(_,_,_,kind,b) in enumerate(jobs) if kind=='DrawIndexedIndirect']
        require(len(reads)==68,'draw count')
        tables={b['buffer'] for _,b in reads}
        require(len(tables)==17,'argument table count')
        indirect={}
        for table in tables:
            uses=[]
            for j,(_,_,_,kind,b) in enumerate(jobs[:reads[0][0]]):
                if kind!='Dispatch':
                    continue
                ds=b['descriptors']
                for slot,d in enumerate(ds):
                    if d[0]=='STORAGE_BUFFER' and d[1]==table:
                        uses.append((j,slot,ds))
            require([s for _,s,_ in uses] in ([0,3,3,3],[0,7,7,7],[0,7,7,7,0]),
                    ('unknown cull sequence',table,[s for _,s,_ in uses]))
            require(len({ds[s+1][1] for _,s,ds in uses[1:4]})==3,'reused view list')
            indirect[table]=uses
            counts['tables']+=1
            counts['fixups']+=len(uses)==5
        for j,b in reads:
            uses=indirect[b['buffer']]
            require(b['drawCount']==1 and b['stride']==20,'unsupported indirect layout')
            require(b['offset']+20<=uses[0][2][0][3],'indirect argument outside table')
            inputs={(x[1],x[2],x[3]) for x in b['descriptors'] if x[0]=='STORAGE_BUFFER'}
            hits=[k for k,(at,s,ds) in enumerate(uses[1:4]) if at<j and tuple(ds[s+1][1:]) in inputs]
            require(len(hits)==1,('missing or ambiguous kept list',hits))
            require(b['offset']%216==hits[0]*24,'wrong list for indirect offset')
            require(b['offset']<216 or len(uses)==5,'missing section fixup')
            counts['draws']+=1
    require(counts['frames']==12,'incomplete sample')
    print('PASS argument and list bindings in submission order',dict(counts))


if __name__=='__main__':
    check(sys.argv[1])
