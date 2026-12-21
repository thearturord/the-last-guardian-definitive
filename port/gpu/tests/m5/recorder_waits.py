# SPDX-License-Identifier: GPL-2.0-or-later
"""Break down vkb:RecordN uninterruptible waits using trace-cmd scheduler events.

State D describes switch-out only. The wakeup trace supplies the runnable
boundary. A process printed in interrupt context is not necessarily the waker.
"""
import argparse
from collections import Counter
import json
from pathlib import Path
import re
from frame_gaps import EVENT, require

OUT = re.compile(r'prev_comm=vkb:Record(\d+) prev_pid=(\d+) .*?prev_state=D\b')
IN = re.compile(r'next_comm=vkb:Record(\d+) next_pid=(\d+)\b')
WAKE = re.compile(r'comm=vkb:Record(\d+) pid=(\d+)\b')


def split(lines):
    pending, waits = {}, []
    for line in lines:
        require('LOST' not in line or 'EVENTS' not in line,'kernel trace lost events')
        if 'vkb:Record' not in line:
            continue
        ev = EVENT.match(line)
        if not ev:
            continue
        t = round(float(ev[3])*1e6)
        body = ev[5]
        if ev[4]=='sched_switch':
            if m:=OUT.search(body):
                tid = int(m[2])
                require(tid not in pending,'two switch-outs')
                pending[tid] = dict(tid=tid,worker=int(m[1]),out=t)
            if m:=IN.search(body):
                entry = pending.pop(int(m[2]),None)
                if entry:
                    require(t>=entry.get('wake',entry['out'])>=entry['out'],'clock reversed')
                    waits.append(dict(**entry,resume=t))
        elif ev[4]=='sched_wakeup' and (m:=WAKE.match(body)):
            entry = pending.get(int(m[2]))
            if entry:
                require('wake' not in entry,'duplicate wake')
                entry['wake'] = t
    return waits


def analyze(path,report=None):
    with path.open() as stream:
        waits = split(stream)
    data = json.loads(report.read_text()) if report else None
    if data:
        require(data['summary']['name']==path.stem,'wrong report')
    return annotate(waits, data, path.stem)


def annotate(waits, data, name):
    spans = []
    if data:
        shift = data['summary']['clock']['offset_ms']
        for f in data['frames']:
            p = f['points']
            spans.append((f['submitter']['tid'],round((f['time']+shift+p['end'])*1000),
                          round((f['time']+shift+p['ioctl'])*1000),f))
            f['submitter']['waits'] = []
    sums = Counter()
    for w in waits:
        lo,hi = w['out'],w['resume']
        sums['off_us'] += hi-lo
        if 'wake' not in w:
            sums['unknown_us'] += hi-lo
            continue
        sums['sleep_us'] += w['wake']-lo
        sums['ready_us'] += hi-w['wake']
        for tid,l,r,frame in spans:
            if tid==w['tid'] and lo<r and hi>l:
                sleep = max(0,min(r,w['wake'])-max(l,lo))
                ready = max(0,min(r,hi)-max(l,w['wake']))
                frame['submitter']['waits'].append(dict(sleep=sleep,ready=ready))
                sums['before_ioctl_sleep_us'] += sleep
                sums['before_ioctl_ready_us'] += ready
    return dict(name=name,waits=waits,totals=sums,heads=len(spans))


if __name__=='__main__':
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('text',type=Path)
    p.add_argument('--report',type=Path)
    args = p.parse_args()
    print(json.dumps(analyze(args.text,args.report)))
