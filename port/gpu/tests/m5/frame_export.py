# SPDX-License-Identifier: GPL-2.0-or-later
"""Build a standalone HTML or a Trace Event file for Perfetto. Inputs stay separate."""
import argparse
import json
from pathlib import Path


def trace(run):
    result, lanes = [], {}
    zero = run['frames'][0]['time']-1000

    def event(lane, name, start, end=None, **args):
        if lane not in lanes:
            lanes[lane] = len(lanes)+1
            result.append(dict(ph='M',pid=1,tid=lanes[lane],name='thread_name',args=dict(name=lane)))
        e = dict(name=name,pid=1,tid=lanes[lane],ts=round((start-zero)*1000,3),args=args)
        if end is None:
            e.update(ph='i',s='t')
        elif end > start:
            e.update(ph='X',dur=round((end-start)*1000,3))
        else:
            return
        result.append(e)
        return e

    for f in run['frames']:
        t = f['time']
        event('Frame',str(f['id']),t,t+f['span'],slow=f['slow'])
        for g in f['gaps']:
            event('Empty graphics context',g['phase'],t+g['start'],t+g['end'],
                  next_submit=str(g['target']),cpu_ms=g['cpu'])
        for l,r,state in f['submitter']['off']:
            event('Next submitter off CPU',state,t+l,t+r,thread=f['submitter']['thread'])
        for l,r in f['cpu']:
            event('Render CPU','Scheduled',t+l,t+r)
        for l,r,site in f['waits']:
            event('Guest waits',{'0x800c546e9':'Request','0x800c4e27f':'Submit'}.get(site,site),t+l,t+r)
        for k,r in f['points'].items():
            event('Handoffs',k,t+r,frame=f['id'])
        for j in f['queue']:
            val = str(j['value'] or j['thread'])
            event('Kernel dispatch',val,t+j['start'],ioctl=t+j['submit']-zero,fence=t+j['end']-zero)
            if 'gpu' in j:
                l,r = j['gpu']
                event('GPU commands',val,t+l,t+r)
        for n,j in f['tasks'].items():
            if 'latest' in j:
                # The last task can hold waiting for a reply. Stop at publication.
                event('Observed predecessors',j['name'],t+j['start'],t+min(j['end'],f['points']['post']),
                      node=n,predecessor=str(j['latest']),workers=j['count'])
        d = f['detail']
        if not d:
            continue
        for edge in d['held']:
            event('Held labels','Needs',t+edge['time'],wait=edge['wait'],signal=edge['signal'])
        for j in d['jobs']:
            l,r = j['recording']
            event('Recorder '+str(j['thread']), 'Job '+str(j['id']),t+l,t+r,
                  inputs=j['uses'],submission=j['value'],needs=str(j['needs']),conflicts=str(j['edges']))
        for l,r,name,v,i in d['bars']:
            event('GPU charges',name,t+l,t+r,job=i,submission=v)
    return dict(traceEvents=result)


def compact(run):
    """Strip individual GPU timestamp rows but retain the navigable graph."""
    for f in run['frames']:
        for i,j in f['tasks'].items():
            j['id'] = i
        f['tasks'] = list(f['tasks'].values())
        d = f['detail']
        if not d:
            continue
        d.pop('bars')
        jobs = d.pop('jobs')
        d['count'] = len(jobs)
        d['needs'] = len(d['held'])
        d['conflicts'] = sum(len(j['edges']) for j in jobs)
        d['graph'] = [[j['id'],j['value'],max(j['tags'],key=j['tags'].get),
                       sum(j['tags'].values()),j['edges'],j['uses']] for j in
                      sorted(jobs,key=lambda j:sum(j['tags'].values()),reverse=True)]
    return run


def html(runs):
    if len({r['summary']['library'] for r in runs})!=1:
        raise ValueError('different libraries')
    data = json.dumps(runs,separators=(',',':'),allow_nan=False).replace('<',r'\u003c')
    return Path(__file__).with_name('frame_view.html').read_text().replace('/*DATA*/',data)


if __name__ == '__main__':
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('output',type=Path)
    p.add_argument('reports',type=Path,nargs='+')
    a = p.parse_args()
    files = (json.loads(path.read_text()) for path in a.reports)
    if a.output.suffix=='.html':
        a.output.write_text(html([compact(r) for r in files]))
    elif a.output.suffix=='.json' and len(a.reports)==1:
        a.output.write_text(json.dumps(trace(next(files)),allow_nan=False,separators=(',',':')))
    else:
        p.error('use .html or .json (one report per trace)')
