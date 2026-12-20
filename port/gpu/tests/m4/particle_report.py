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


def chain_check(rep, exercise):
    require(rep['mode']==(2 if exercise else 1) and rep['published']>0, 'wrong mode or no S21')
    for name in ('chain','chain_low','full','reduced'):
        d=rep[name]
        require(not d['wrong'] and not d['split'],name+' mismatch or split')
        if name in ('chain','chain_low'):
            require(d['changed_equal']>=(16 if name=='chain' else 8) and d['restored']>0,name+' missing image or rollback')
        if name!='chain_low':
            if exercise:
                require(d['taken']>=10 and d['gpu']>=8 and d['discarded']==1,name+' incomplete exercise')
            else:
                require(d['taken']==0 and not d['discarded'],name+' unexpected replacement')
    require(len(rep['detected'])==3 and min(rep['detected'])>=1,'missing visible control')
    if exercise:
        require(rep['refused'].get('deliberate')==2 and rep['refused'].get('composite-deliberate')==1,
                'missing deliberate rollback')


def together(row, simulation):
    if not row.get('first') or not row.get('last'):
        return False
    a,b=row['first']['ao'],row['last']['ao']
    if any(v.get('mode')!='own' or not v.get('live') or not v.get('dropped') or any(v['dropped'].values()) for v in (a,b)):
        return False
    if b['ours_whole']<=a['ours_whole'] or b['ours_part']!=a['ours_part'] or b['game_whole']!=a['game_whole']:
        return False
    x,y=row['first']['simulation'],row['last']['simulation']
    return (x.get('on') is simulation and y.get('on') is simulation and
            (y['recorded']>x['recorded'] if simulation else y['recorded']==0) and
            not any(y[k] for k in ('disagreed','unpublished','unsupported')))


def window(row, enabled, composite=False, mode=3):
    if not row['verified'] or not row['cave']:
        return False
    if not enabled:
        return not row['before'] and not row['after']
    a,b=row['before'],row['after']
    if not a or not b or a['mode']!=mode or b['mode']!=mode:
        return False
    if not composite and any(b.get('chain',{}).get(k) for k in ('taken','gpu','checked')):
        return False
    if composite and (a['chain_low']['wrong'] or b['chain_low']['wrong']):
        return False
    for layer in (('full','reduced','chain') if composite else ('full','reduced')):
        x,y=a[layer],b[layer]
        if y['split'] or y['wrong'] or y['fallbacks']!=x['fallbacks']:
            return False
        if y['taken']-x['taken'] < .95*row['work']['frames']-2 or y['gpu']<=x['gpu']:
            return False
    return True


def checked_window(row):
    a,b=row['before'],row['after']
    if not a or not b or a['mode']!=1 or b['mode']!=1:
        return False
    for k in ('chain','full','reduced'):
        if b[k]['fallbacks']!=a[k]['fallbacks']:
            return False
    return all(b[k]['changed_equal']>a[k]['changed_equal'] for k in ('chain','chain_low'))


def check_log(log):
    require(not any(x in log for x in ('host fault (signal','fault: exception','vuid-','device_lost','gpu reset','gpu hang','fatal error','assertion failed')),'fault')


def report(path):
    env=dict(line.split('=',1) for line in (path/'env').read_text().splitlines())
    mode=env['TLG_M4_S21']
    composite=env.get('TLG_M4_S21_COMPOSE')=='1'
    integrated=env.get('TLG_M4_AO')=='1'
    data=json.loads((path/'windows.json').read_text())
    require(data['library']==(path/'lib.sha256').read_text().split()[0],'hash')
    log=(path/'game.log').read_text(errors='replace').lower()
    check_log(log)
    if integrated:
        verified=[w for w in data['windows'] if w['cave'] and w['verified'] and together(w,env['TLG_M4_PARTICLES']=='1')]
        require(verified,'no co-execution of the required passes')
        print(path.name,'verified AO, shadows, geometry and simulation mode',len(verified))
    if mode!='0':
        rep=data['report']
        print(path.name,rep)
        require(not any(rep['refused'].get(k) for k in ('aborted','discard','disabled','chain-aborted','composite-discard')),'draw failure')
    if mode in ('check','exercise'):
        (chain_check if composite else checked)(rep,mode=='exercise')
        if composite and integrated:
            active=[w for w in verified if (checked_window(w) if mode=='check' else window(w,True,True,2))]
            require(active,'no steady S21 progress with the required passes')
            print('Steady integrated windows',len(active))
        print('PASS S21',mode)
        return
    good=[r for r in (verified if integrated else data['windows']) if window(r,mode=='1',composite)]
    require(good,'no verified steady cave interval')
    print(path.name,'used',len(good),'of',len(data['windows']), 'windows',
          {k:round(statistics.mean(r[k] for r in good),3)
           for k in ('fps','med','p95','p99','cpu','gpu','mhz')})
    print('aggregate FPS',round(sum(r['n'] for r in good)/sum(r['n']/r['fps'] for r in good),2))


if __name__=='__main__':
    for name in sys.argv[1:]:
        report(Path(name))
