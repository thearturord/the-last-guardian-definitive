# SPDX-License-Identifier: GPL-2.0-or-later
"""Review one isolated, early-refusal-only two-light run. No speed verdict."""
from pathlib import Path
import hashlib
import json
import sys
from worker_omissions import review


def require(ok, what):
    if not ok:
        raise ValueError(what)


def check(run, passes, log):
    require(passes['expect']=='two', 'wrong mode')
    for role in ('shadow','second','geometry'):
        gate=passes['gate'][role]
        require(gate['live'] and gate['drew']=='native' and
                min(gate['ours'],gate['ours_gpu'])>0 and
                gate['game']==gate['game_gpu']==0,'missing or duplicate '+role)
    end=run['end']
    details=list(review(end,log))
    require(all(x['whole_map_restored'] for x in details),'unexplained output')
    require(len(run['rows'])==len(passes['windows'])==1,'missing or extra window')
    row=run['rows'][0]
    require(row['kind']=='f' and row['back_after']>0 and passes['windows'][0]['ok'],
            'missing recovery')
    before,after=row['recovery']
    samples=[]
    for i,role in enumerate(('shadow','second')):
        source=end if i==0 else end['second_light']
        require(source['faults']==source['lost_views']==0,'fault or lost view')
        window=passes['windows'][0][role]
        require(window['game_gpu']>0 and window['ours_gpu']>0,'missing actual fallback')
        for phase in ('checked','checked_with_faults','end'):
            x=run[phase]['pictures']['by_view'][str(0x60000+i)]
            exact=x['equal_changed']+x['equal_unchanged']
            require(exact>0 and x['control_caught']>0 and
                    x['control_missed_original_changed']==x['control_missed_original_unchanged']==0,
                    'missing comparisons or ineffective control')
            if phase!='end':
                require(x['different']<=end['pictures']['by_view'][str(0x60000+i)]['different'],
                        'lost raw difference')
        require(x['different']==sum(t['light']==i for t in details),'incomplete differences')
        a,b=before[i],after[i]
        require(b['preparation_completed_in_the_frame']>a['preparation_completed_in_the_frame'],
                'no same-frame refusal')
        for key in ('slots_cleared','draws_left_out','planned_again_in_vain'):
            require(a[key]==b[key]==0, 'loss or clear '+role)
        samples.append(dict(role=role,exact=exact,raw=x['different'],controls=x['control_caught']))
    return dict(samples=samples,details=details,back_after=row['back_after'])


def main(root,lib=None):
    # Old captures may no longer have a corresponding binary. Report that
    # explicitly. Never issue or stand in for the replay launch stamp.
    sha=(hashlib.sha256(lib.read_bytes()).hexdigest() if lib is not None
         else (root/'lib.sha256').read_text().split()[0])
    require(len(sha)==64 and int(sha,16)>0,'missing digest')
    require((root/'lib.sha256').read_text().split()[0]==sha,'library changed')
    require('trouble [] at ' in (root/'driver.txt').read_text().splitlines()[-1],'driver trouble')
    run=json.loads((root/'costs.json').read_text())
    passes=json.loads((root/'passes.json').read_text())
    log=(root/(root.name+'.log')).read_text().splitlines()
    result=check(run,passes,log)
    faults=0
    for i,role in enumerate(('shadow','second')):
        for node,name,value in (
            (passes['gate'][role],'game_gpu',1),
            (passes['gate'][role],'ours_gpu',0),
            (passes['windows'][0][role],'game_gpu',0),
            (run['rows'][0]['recovery'][1][i],'preparation_completed_in_the_frame',0),
            (run['rows'][0]['recovery'][1][i],'slots_cleared',1),
            (run['end']['pictures']['by_view'][str(0x60000+i)],'different',
             result['samples'][i]['raw']+1)):
            saved=node[name]
            node[name]=value
            try:
                check(run,passes,log)
            except ValueError:
                faults+=1
            else:
                raise ValueError('missed fault '+role+' '+name)
            finally:
                node[name]=saved
    print(json.dumps(dict(library=sha,verified_binary=lib is not None,run=root.name,controls_rejected=faults,**result)))


if __name__=='__main__':
    main(*map(Path,sys.argv[1:]))
