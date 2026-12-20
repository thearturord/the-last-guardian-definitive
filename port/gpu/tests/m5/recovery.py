# SPDX-License-Identifier: GPL-2.0-or-later
"""Judge deliberately refused lighting trials. Never issues plan export."""
import argparse
from pathlib import Path
import json
import boundaries as bb
import versions as v


def original_only(raw,maps):
    """Test a preselected all-fallback hypothesis. No per-job decisions
    or recorded outputs enter the prediction. Never export these plans.
    """
    def base():
        for row in bb.r.EVENT.iter_unpack(raw):
            t,a,b,c,i,k,w,p=row
            if k==bb.EXTRA:
                continue
            if k==bb.CONTRACT:
                row=(t,a,b,0,i,k,w,p)
            yield row
    predicted=v.early(bb.prepared(base()),maps)
    observed,_,values,_,_=v.observe(bb.r.EVENT.iter_unpack(raw),maps,True)
    if [i for i in predicted.order if i in values]!=observed.order or not observed.order:
        raise ValueError('recovery order')
    deps,imports=v.predict(predicted)
    actual,external=v.oracle(observed)
    for i in observed.order:
        if (i in predicted.unknown or predicted.uses[i]!=observed.uses[i] or
                deps[i]!=actual[i] or imports[i]!=external[i]):
            raise ValueError(f'recovery job {i} differed')
    return len(observed.order)


def check(summary,before,after,restored,resumed):
    def need(ok,why):
        if not ok:
            raise ValueError(why)
    evidence=summary['boundaries']
    need(not evidence['errors'],'damaged declaration or snapshot')
    need(not set(summary['errors'])-{'changed_binding','wrong_predecessors','wrong_imports','non_native_branch'},
         'unexpected prediction failure')
    # The full union includes private allocations that fallback never uses.
    # Require exact original branches, counters and subsequent GPU recovery.
    for h in bb.LIGHTS:
        row=evidence['branch_counts'].get(f'{h:08x}',{})
        need(set(row)=={'fallback'} and row['fallback']>0,'missing fallback')
    need(evidence['paths'].get('plain_combine',0)>0,'missing combine')
    need(before['mode']==after['mode']=='late' and restored['mode']==resumed['mode']=='own',
         'missing transition')
    results={}
    for name in ('tiles','lighting'):
        a,b,c,d=[x[name] if name=='tiles' else x for x in (before,after,restored,resumed)]
        need(b['native']['dispatches']==a['native']['dispatches'],'mixed capture')
        refused=b['recovery']['gpu']-a['recovery']['gpu']
        returned=d['native']['gpu']-c['native']['gpu']
        need(min(refused,returned)>0,'no GPU recovery evidence')
        results[name]=dict(refused=refused,resumed=returned)
    return results


if __name__=='__main__':
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('folder',type=Path)
    parser.add_argument('summary',type=Path)
    args=parser.parse_args()
    def read(name):
        return json.loads((args.folder/(name+'.json')).read_text())
    maps=read('windows')
    if maps!=read('buffers-before'):
        raise ValueError('window changed')
    capture=read('capture')
    raw=Path(capture['dump']['written']).read_bytes()
    if (capture['dump']['dropped'] or capture['status']['dropped'] or capture['status']['frames_left']
            or len(raw)!=capture['dump']['events']*bb.r.EVENT.size):
        raise ValueError('invalid capture')
    print('original-path jobs matched',original_only(raw,{k:(m,o,n) for k,m,o,n in maps}))
    print(check(json.loads(args.summary.read_text()),read('before')['light_own'],
                read('after')['light_own'],*read('lighting-resume')))
