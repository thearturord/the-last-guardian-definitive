# SPDX-License-Identifier: GPL-2.0-or-later
"""Read-only /coord_trace adapter for the workspace gbuffer-own/run.sh driver."""
import json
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
    start = snapshot('before')
    end_window = passes_window('two')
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
    print(data, flush=True)


if __name__ == '__main__':
    main()
