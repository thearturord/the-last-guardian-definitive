"""Judge the M4 skin runs recorded by particle_monitor.py --endpoint m4_skin."""
import json
from pathlib import Path
import statistics
import sys
from particle_report import check_log, require, together

PROGRAMS=set('b5a91460 bdcd8c92 async-b5a91460 async-bdcd8c92 46e97de8 54e22353 dca25e50 06b8f121 a2f5a6cc 48ff2aab 9a6cbac7 f9a5a832'.split())


def good(w,mode):
    if not (w['cave'] and w['verified'] and together(w,True)):
        return False
    first,last=w['first'],w['last']
    g,h=first['generator'],last['generator']
    if not g.get('enabled') or not h.get('enabled'):
        return False
    if h['generated_dispatches']<=g['generated_dispatches'] or h['passes_run_by_the_loop']!=g['passes_run_by_the_loop']:
        return False
    # SkinRingRestore publishes only every 256 lists. Require a known good
    # ring and use the per-list B3 and candidate counts for actual progress.
    if not last['matrices'].get('slots_renamed') or last['recorded']<=first['recorded']:
        return False
    if any(last['matrices'][k] for k in ('declined','ring_allocation_failed')):
        return False
    if last['native']['submit_failed']!=first['native']['submit_failed']:
        return False
    a,b=w['before'],w['after']
    if not mode:
        return not a and not b
    if not a or not b or a['mode']!=mode or b['mode']!=mode:
        return False
    if b['planned']<=a['planned'] or b['planned']-a['planned']!=b['lists']-a['lists']:
        return False
    if b['fallback']!=a['fallback'] or b['diverged'] or b['split']:
        return False
    if not PROGRAMS <= a['programs'].keys() or not PROGRAMS <= b['programs'].keys():
        return False
    for key in PROGRAMS:
        x,y=a['programs'][key],b['programs'][key]
        n=y['offered']-x['offered']
        field='same' if mode==1 else 'taken'
        # Sampling may catch a command in the middle of stage or compare.
        # Check the completed count here, require exact totals at the end.
        if n<=0 or y[field]<=x[field] or abs(y[field]-x[field]-n)>1:
            return False
    return True


def verdict(rep,mode):
    require(rep['mode']==mode and rep['planned']>0 and rep['owned_cb']>0,'unpublished')
    require(not rep['diverged'] and not rep['split'],'boundary or ordering failure')
    require(set(rep['programs'])==PROGRAMS,'unexpected coverage')
    for key,row in rep['programs'].items():
        require(row['offered'] and not row['wrong'] and not row['aborted'],key+' missing or mismatch')
        if mode==1:
            require(row['same']==row['offered'] and not row['taken'],key+' reference')
            r=row['results'] or {}
            damage=row['damage'] or {}
            require(r and r['equal_changed']+r['equal_unchanged']>=8,key+' insufficient output checks')
            require(damage and damage['control_caught'] and not damage['control_missed_original_changed']
                    and not damage['control_missed_original_unchanged'],key+' missed corrupt output')
            require(r['equal_changed'] and r['control_caught'],key+' no sensitive check for this queue')
            require(row['sampled']==sum(r.values())+sum(damage.values()),key+' pending checks')
            require(not r['different'] and not r['control_missed_original_changed'],key+' wrong output')
        else:
            require(row['gpu'] and row['taken'] and row['discarded']==int(mode==2) and
                    row['taken']+row['discarded']==row['offered'],key+' incomplete ownership')
    if mode==2:
        require(rep['refused'].get('deliberate')==len(PROGRAMS),'rollback count')


def report(path):
    env=dict(line.split('=',1) for line in (path/'env').read_text().splitlines())
    mode=['0','check','exercise','1'].index(env['TLG_M4_SKIN'])
    data=json.loads((path/'windows.json').read_text())
    require(data['library']==(path/'lib.sha256').read_text().split()[0],'hash')
    check_log((path/'game.log').read_text(errors='replace').lower())
    if mode:
        rep=data['report']
        print('lists',rep['lists'],'planned',rep['planned'],'refused',rep['refused'])
        verdict(rep,mode)
    windows=[w for w in data['windows'] if good(w,mode)]
    require(windows,'missing integrated steady cave interval')
    print(path.name,'PASS',len(windows),'of',len(data['windows']))
    if mode in (0,3):
        n=sum(r['n'] for r in windows)
        fps=n/sum(r['n']/r['fps'] for r in windows)
        gpu_busy=100*sum(r['n']*r['gpu'] for r in windows)/sum(r['dt']*1000 for r in windows)
        print({k:round(statistics.mean(r[k] for r in windows),3) for k in ('fps','med','p95','p99','cpu','gpu','mhz')})
        print('aggregate FPS',round(fps,2),'n',n,'gfx %',round(gpu_busy,1))


if __name__=='__main__':
    for name in sys.argv[1:]:
        report(Path(name))
