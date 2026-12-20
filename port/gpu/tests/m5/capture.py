# SPDX-License-Identifier: GPL-2.0-or-later
"""/coord_trace adapter. Optional late lighting refusal only in the test window."""
import json
import os
from pathlib import Path
import sys
import urllib.parse
import time

folder = Path(sys.argv[1]).resolve()
sys.path.insert(0,str(folder.parent))
from common import get, now, passes_window, proof, save_proof, _cave
import native_passes


def require(condition, reason):
    if not condition:
        proof['stopped'] = reason
        save_proof()
        raise RuntimeError(reason)


def snapshot(name):
    counters = native_passes.counters(get)
    reports = {k:get(k) for k in ('light_own','stats','coord','frame_events','m4_skin','m4_s21')}
    (folder/(name+'.json')).write_text(json.dumps(dict(passes=counters, **reports)))
    return counters


def flip():
    event = get('frame_events')
    require(event and 'signals' in event.get('flip_ready', {}), 'missing flip counter')
    return event['flip_ready']['signals']


def align():
    # Allocate the fixed trace ring before the measured interval. Let the
    # short warmup stop by itself, then retire its jobs before reusing IDs.
    warm = get('coord_trace?frames=1&events=3000000')
    require(warm and warm.get('armed'), 'cannot prime trace')
    deadline = now() + 1
    while now() < deadline:
        time.sleep(0.02)
        done = get('coord_trace')
        if done and not done.get('armed'):
            break
    else:
        require(False, 'trace warmup incomplete')
    first = flip()
    while now() < deadline and flip() < first + 8:
        time.sleep(0.01)
    require(flip() >= first + 8, 'no interval after warmup')
    (folder/'warmup.json').write_text(json.dumps(done))


def main():
    save_proof()
    require(_cave(48), 'camera never reached cave')
    a = native_passes.counters(get)
    while now() < 51:
        time.sleep(0.75)
        b = native_passes.counters(get)
        probe = native_passes.verdict(a,b)
        if native_passes.right(probe,'two'):
            proof['gate'] = probe
            save_proof()
            break
        a = b
    require(proof['gate'], 'missing two-light takeover')
    windows = get('query_lane?windows=1')
    (folder/'buffers-before.json').write_text(json.dumps((windows or {}).get('windows')))
    recovery=os.environ.get('TLG_M5_CHECK_LATE')=='1'
    if recovery:
        late=get('light_own?mode=late')
        require(late and late.get('mode')=='late','cannot inject late lighting refusal')
        time.sleep(0.35)
    aligned = os.environ.get('TLG_M5_ALIGN') == '1'
    if aligned:
        align()
    start = snapshot('before')
    end_window = passes_window('two')
    if aligned:
        last = flip()
        deadline = now() + 0.3
        while flip() == last:
            require(now() < deadline, 'no flip before trace')
    arm = get('coord_trace?frames=40&events=3000000')
    require(arm and arm.get('armed'), 'could not arm')
    while now() < 56:
        time.sleep(0.15)
        status = get('coord_trace')
        if status and not status.get('armed'):
            break
    else:
        require(False,'trace incomplete')
    time.sleep(0.2)
    end_window()
    end = snapshot('after')
    require(native_passes.right(native_passes.verdict(start,end),'two'), 'changed arms')
    data = get('coord_trace?dump=1&name='+folder.name)
    (folder/'capture.json').write_text(json.dumps(dict(arm=arm,status=status,dump=data)))
    require(data and data.get('written') and data['events'] == status['events'] and
            data['events'] and data['dropped']==0 and status['frames_left']==0 and
            status['event_bytes']==40, 'missing, truncated or dropped trace')
    windows = get('query_lane?windows=1')
    (folder/'windows.json').write_text(json.dumps((windows or {}).get('windows')))
    (folder/'queries.json').write_text(json.dumps(get('query_trace')))
    get('gbuffer_own?shot='+urllib.parse.quote(str(folder/'output.png')))
    if recovery:
        restored=get('light_own?mode=own')
        require(restored and restored.get('mode')=='own','cannot restore lighting')
        time.sleep(0.5)
        resumed=get('light_own')
        (folder/'lighting-resume.json').write_text(json.dumps([restored,resumed]))
        require(resumed and all(x['native']['gpu']>y['native']['gpu']
                                for x,y in [(resumed,restored),(resumed['tiles'],restored['tiles'])]),
                'both lighting stages must resume on GPU')
    print(data, flush=True)


if __name__ == '__main__':
    main()
