"""Conservative verdicts from particle_monitor.py. No FPS from checks/captures."""
import json
from pathlib import Path
import statistics
import sys


def require(good, why):
    if not good:
        raise ValueError(why)


def checked(rep, exercise):
    require(rep['published']>0,'no S21 publication')
    require(rep['mode']==(2 if exercise else 1),'wrong mode')
    for layer in ('full','reduced'):
        d=rep[layer]
        require(d['changed_equal']>=8 and d['caught']>0,layer+' lacks a visible check or control')
        require(not d['wrong'] and not d['split'],layer+' mismatched or split')
        if exercise:
            require(d['taken']>=8 and d['gpu']>=5 and d['discarded']==1,layer+' incomplete takeover/recovery')
        else:
            require(d['taken']==0,layer+' unexpected replacement')
    if exercise:
        require(rep['refused'].get('deliberate')==2,'missing deliberate rollback')


def window(row, enabled):
    if not row['verified'] or not row['cave']:
        return False
    if not enabled:
        return not row['before'] and not row['after']
    a,b=row['before'],row['after']
    if not a or not b or a['mode']!=3 or b['mode']!=3:
        return False
    for layer in ('full','reduced'):
        x,y=a[layer],b[layer]
        if y['split'] or y['wrong'] or y['fallbacks']!=x['fallbacks']:
            return False
        if y['taken']-x['taken'] < .95*row['work']['frames']-2 or y['gpu']==x['gpu']:
            return False
    return True


def report(path):
    env=dict(line.split('=',1) for line in (path/'env').read_text().splitlines())
    mode=env['TLG_M4_S21']
    data=json.loads((path/'windows.json').read_text())
    require(data['library']==(path/'lib.sha256').read_text().split()[0],'hash')
    log=(path/'game.log').read_text(errors='replace').lower()
    require(not any(x in log for x in ('fault: exception','vuid-','device_lost','gpu reset','gpu hang','fatal error','assertion failed')),'fault')
    if mode!='0':
        rep=data['report']
        print(path.name,rep)
        require(not any(rep['refused'].get(k) for k in ('aborted','discard','disabled')),'draw failure')
    if mode in ('check','exercise'):
        checked(rep,mode=='exercise')
        print('PASS S21',mode)
        return
    good=[r for r in data['windows'] if window(r,mode=='1')]
    require(good,'no verified steady cave interval')
    print(path.name,'used',len(good),'of',len(data['windows']), 'windows',
          {k:round(statistics.mean(r[k] for r in good),3)
           for k in ('fps','med','p95','p99','cpu','gpu','mhz')})
    print('aggregate FPS',round(sum(r['n'] for r in good)/sum(r['n']/r['fps'] for r in good),2))


if __name__=='__main__':
    for name in sys.argv[1:]:
        report(Path(name))
