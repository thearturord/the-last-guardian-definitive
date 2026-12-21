# SPDX-License-Identifier: GPL-2.0-or-later
"""Untraced, fixed-mode cave windows. Loaded by the workspace run.sh."""
from pathlib import Path
import json
import statistics
import subprocess
import os
import re
import struct
import sys
import time

folder=Path(sys.argv[1]).resolve()
sys.path.insert(0,str(folder.parent))
from common import get, now, passes_window, proof, save_proof, _cave
import native_passes


def meters():
    stats=get('stats')
    recorder=stats['vkb']['compute']['stream']['recorder']
    stream=recorder['release_at_submit']
    workers=recorder['r4a_recorders_submissions_jobs_transition_jobs_worker_waits_batches'][0]
    return dict(changed_pages=stats['vkb_objects'].get('changed_pages',{}),
                head=stream.get("first_batch"),workers=workers,splits=recorder['split_submits'],turn=recorder['in_turn'],
                seal=stream.get('frame_seal',{}),ahead=recorder['record_ahead'],
                transfer=stream.get('transfer_plan',{}),m5=stream['m5'],
                early=stream['released_early'],display=stats['vkb_objects']['conversion_lifetime'])


def load(proc):
    stat=(proc/'stat').read_text()
    f=stat[stat.rindex(')')+2:].split()
    cpu=(int(f[11])+int(f[12]))/os.sysconf('SC_CLK_TCK')
    host=list(map(int,Path('/proc/stat').read_text().splitlines()[0].split()[1:9]))
    rest=(sum(host)-host[3]-host[4])/os.sysconf('SC_CLK_TCK')-cpu
    clients={}
    for fd in (proc/'fdinfo').iterdir():
        try:
            line=fd.read_text()
        except OSError:
            continue
        key=re.search(r'drm-client-id:\s*(\d+)',line)
        gfx=re.search(r'drm-engine-gfx:\s*(\d+) ns',line)
        if key and gfx:
            clients[key[1]]=int(gfx[1])
    return cpu,rest,sum(clients.values())/1e9


def main(observer=None):
    save_proof()
    if not _cave(46):
        raise SystemExit('cave unavailable')
    if os.environ.get('M5_THROUGHPUT'):
        import throughput
        throughput.start()
    first=native_passes.counters(get)
    while now()<50:
        time.sleep(1)
        last=native_passes.counters(get)
        gate=native_passes.verdict(first,last)
        if native_passes.right(gate,'two'):
            proof['gate']=gate
            save_proof()
            break
        first=last
    else:
        raise SystemExit('no two-light gate')
    metrics=next(Path('/sys/class/drm').glob('card*/device/gpu_metrics'))
    pid,=subprocess.check_output(['pgrep','-x','tlg-probe'],text=True).split()
    proc=Path('/proc')/pid
    before=meters()
    time.sleep(3.0 if os.environ.get("M5_THROUGHPUT") else 1.0)
    rows=[]
    for n in range(3):
        if now()>(55 if os.environ.get("M5_THROUGHPUT") else 52):
            break
        if observer and n==1:
            observer.begin(proc)
        if os.environ.get('M5_THROUGHPUT'):
            if order:=os.environ.get('TLG_PARTICLE_WINDOWS'):
                import particle_windows
                arm=particle_windows.sequence(order)[n]
                if throughput.arm!='b' or observer:
                    raise ValueError('particle windows require untraced baseline')
                throughput.report['particle_windows']=order
                particle_windows.select(get,arm)
            throughput.sample('start',n)
        if os.environ.get('TLG_M5_SHADOW_WAITS') == '1':
            (folder/f'lights-{n}-before.json').write_text(json.dumps(get('shadow_own')))
        close=passes_window('two')
        prev=meters()
        previous=prev.get('transfer',{})
        start=load(proc)
        a=get('frames?n=1')['now_ms']
        clocks=[]
        busy=[]
        # Reserve time for the queue self-test, takeover and server polling.
        for _ in range(12 if os.environ.get("M5_THROUGHPUT") else 20):
            clocks.append(struct.unpack_from('<H',metrics.read_bytes(),64)[0])
            busy.append(int((metrics.parent/'gpu_busy_percent').read_text()))
            time.sleep(.2)
            if observer and n==1 and _==9:
                observer.middle()
        b=get('frames?n=1000')
        elapsed=[x-y for x,y in zip(load(proc),start)]
        cur=meters()
        current=cur.get('transfer',{})
        ordered=[(t,d) for t,d in b['frames'] if a<t<=b['now_ms']]
        if any(u[0]>=v[0] for u,v in zip(ordered,ordered[1:])):
            raise SystemExit('non-monotonic frame times')
        ms=sorted(d for _,d in ordered)
        if len(ms)<30 or not all(0<d<2000 for d in ms):
            raise SystemExit('missing frame samples')
        if observer and n==1:
            observer.finish()
        verdict=close(len(ms))
        if os.environ.get('M5_THROUGHPUT'):
            throughput.sample('end',n)
        if os.environ.get('TLG_M5_SHADOW_WAITS') == '1':
            (folder/f'lights-{n}-after.json').write_text(json.dumps(get('shadow_own')))
        rows.append(dict(pages_before=prev['changed_pages'],pages_after=cur['changed_pages'],
                         cpu_ms=1000*elapsed[0]/len(ms),other_cpu_ms=1000*elapsed[1]/len(ms),
                         gfx_ms=1000*elapsed[2]/len(ms) if elapsed[2]>0 else None,
                         gpu_busy=statistics.mean(busy),
                         ahead=cur['ahead']['command_buffers']-prev['ahead']['command_buffers'],
                         ahead_levels=[m['ahead']['level'] for m in (prev,cur)],
                         head=cur['head'],head_start=prev['head']['cuts'] if prev['head'] else None,
                         splits=cur['splits']-prev['splits'],
                         turn={k:v-prev['turn'][k] for k,v in cur['turn'].items()},
                         seal={k:v-prev['seal'][k] for k,v in cur['seal'].items() if k!='mode'},
                         transfers={k:current[k]-previous[k] for k in current if k!='mode'},
                         n=n,count=len(ms),ok=verdict['ok'],clock=statistics.mean(clocks),
                         fps=1000/statistics.mean(ms),median=statistics.median(ms),
                         p95=ms[int(.95*len(ms))],p99=ms[int(.99*len(ms))],ms=ms,ordered_ms=[d for _,d in ordered]))
    report=dict(before=before,after=meters(),windows=rows)
    (folder/'pace.json').write_text(json.dumps(report))
    if not rows or not all(v['ok'] for v in rows):
        raise SystemExit('incomplete takeover')
    print([(w['count'],round(w['fps'],2)) for w in rows])


if __name__=='__main__':
    main()
