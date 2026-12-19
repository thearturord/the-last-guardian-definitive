"""Read-only report for one isolated S21 run. The launcher owns the game."""
import argparse
import glob
import hashlib
import json
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import time
import urllib.request


def get(path):
    try:
        with urllib.request.urlopen('http://127.0.0.1:7777/' + path, timeout=1.5) as r:
            obj=json.load(r)
            return json.loads(obj) if isinstance(obj, str) else obj
    except (OSError, ValueError):
        return None


def pid_for(lib):
    # Match the owner of the actual port. Never signal unrelated applications.
    who = subprocess.check_output(['ss', '-Hltnp', 'sport = :7777'], text=True)
    m = re.search(r'"tlg-probe",pid=(\d+),', who)
    if not m:
        return None
    proc = Path('/proc') / m[1]
    if str(lib) not in (proc / 'maps').read_text():
        raise RuntimeError('debug port belongs to another library')
    env = (proc / 'environ').read_bytes().split(b'\0')
    if b'TLG_RESOLUTION=320x180' not in env or b'TLG_VKB_AA=off' not in env:
        raise RuntimeError('wrong camera settings')
    return proc


def measure(proc):
    game = (proc/'stat').read_text().rsplit(')', 1)[1].split()
    gpu = {}
    for fd in (proc/'fdinfo').iterdir():
        try:
            s = fd.read_text()
        except OSError:
            continue
        client = re.search(r'drm-client-id:\s*(\d+)', s)
        gfx = re.search(r'drm-engine-gfx:\s*(\d+) ns', s)
        if client and gfx:
            gpu[client[1]] = int(gfx[1])
    return time.monotonic(), (int(game[11])+int(game[12]))/os.sysconf('SC_CLK_TCK'), sum(gpu.values())


def record(out, lib, duration):
    # Use the same execution proof as every other cave driver.
    sys.path.insert(0,str(out.parent.parent/'gbuffer-own'))
    import native_passes
    start = time.monotonic()
    stop = start + duration - 1
    capture='TLG_SCENE_CAPTURE=' in (out/'env').read_text()
    proc = None
    while time.monotonic()<stop and not proc:
        proc = pid_for(lib)
        if not proc:
            time.sleep(.25)
    if not proc:
        raise RuntimeError('no game at the debug port')
    paths = glob.glob('/sys/class/drm/card*/device/gpu_metrics')
    log = dict(library=hashlib.sha256(lib.read_bytes()).hexdigest(),pid=proc.name,windows=[])
    with (out/'reports.jsonl').open('x') as reports:
        while time.monotonic()<stop and proc.exists():
            s = get('m4_s21')
            if s:
                reports.write(json.dumps([time.monotonic()-start,s])+'\n')
                reports.flush()
                log['report']=s
            if capture:
                time.sleep(.5)
                continue
            g = get('gbuffer_own')
            if not g or g.get('frames',{}).get('published',0)<2 or time.monotonic()+2.3>=stop:
                time.sleep(.45)
                continue
            initial = native_passes.counters(get)
            a = measure(proc)
            clocks=[]
            while time.monotonic()-a[0]<2:
                if paths:
                    clocks.append(struct.unpack_from('<H',Path(paths[0]).read_bytes(),64)[0])
                time.sleep(.1)
            if not proc.exists():
                break
            z = measure(proc)
            fr = get('frames?n=400')
            after = get('m4_s21')
            end = get('gbuffer_own')
            if not (fr and end):
                continue
            dt=z[0]-a[0]
            vals=sorted(v for t,v in fr['frames'] if 0<=fr['now_ms']-t<1000*dt)
            n=len(vals)
            if not n:
                continue
            dg = {k:end['planned'][k]-g['planned'][k] for k in ('seen','bodies')}
            dg['frames']=end['frames']['published']-g['frames']['published']
            stable=dg['frames']>0 and dg['seen']>100*dg['frames'] and dg['bodies']>1000*dg['frames']
            passes = native_passes.verdict(initial,native_passes.counters(get),dg['frames'])
            native = native_passes.right(passes,'two')
            log['windows'].append(dict(verified=native,owners=passes,at=z[0]-start,n=n,dt=dt,cave=stable,work=dg,
                  fps=1000*n/sum(vals),med=vals[n//2],p95=vals[int(.95*n)],p99=vals[int(.99*n)],
                  mhz=sum(clocks)/len(clocks) if clocks else None,cpu=(z[1]-a[1])*1000/n,
                  gpu=(z[2]-a[2])/1e6/n,before=s,after=after))
            (out/'windows.json').write_text(json.dumps(log))
    (out/'windows.json').write_text(json.dumps(log))


if __name__ == '__main__':
    parser=argparse.ArgumentParser()
    parser.add_argument('out',type=Path)
    parser.add_argument('lib',type=Path)
    parser.add_argument('seconds',type=int)
    args=parser.parse_args()
    record(args.out,args.lib.resolve(),args.seconds)
