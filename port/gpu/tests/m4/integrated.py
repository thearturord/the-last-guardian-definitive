# SPDX-License-Identifier: GPL-2.0-or-later
"""Cross-check M4 activity in five runs. This is not a final-image or timing test."""
import argparse
import json
from pathlib import Path
import re

from cascades import handoff
from retirement import audit, require, verify
from shadow_resize import check as resize
from temporal_report import report as temporal


def read(folder):
    digest = (folder/'lib.sha256').read_text().split()[0]
    require(re.fullmatch('[a-f0-9]{64}', digest), 'missing library hash')
    log = (folder/(folder.name+'.log')).read_bytes()
    require(not any(s in log.lower() for s in (b'fault: exception', b'assertion failed',
                b'device lost', b'devicelost', b'gpu reset', b'vuid-')), 'fault in '+folder.name)
    return digest, log, [json.loads(s) for s in (folder/'samples.jsonl').read_text().splitlines()]


def paired(log, recovery=False):
    r = temporal(log.decode(errors='replace').splitlines(), recovery)
    c = r['evidence']
    require(r['supported'] and c['seeded'] == sum(c[k] for k in
            ('exact', 'unchanged', 'control', 'recovery', 'blind')), 'unproved or unfinished pair')
    if recovery:
        require(c['discard'] == c['next_native'] == c['seeded'] and
                c['recovery_backings'] >= 2, 'missing return from discard')
    else:
        require(c['exact_backings'] >= 2 and c['control_backings'] >= 2,
                'only one history destination tested')
    return r


def after_restart(log, samples):
    # The driver records the file position at its poll, before the next
    # sample. Late callbacks from an earlier plan cannot count as new work.
    i = next(i for i, s in enumerate(samples) if 'loaded' in s['events'])
    first, last = samples[i+1]['more'], samples[-1]['more']
    start = first['log_at']
    prefix = log[:start]
    for event in (b'Lua: warp jump s02_TricosCave s02_01_Care_Step1_001',
                  b'blocking overlay started', b'blocking overlay ended',
                  b'Lua: warp stat stage=s02_TricosCave scene=s02_01_Care_Step1_001'):
        _, found, prefix = prefix.partition(event)
        require(found, 'no verified restart')
    for key in ('one','two'):
        require(last[key]['taken'] > first[key]['taken'] and not last[key]['lost_views'],
                'no takeover after restart')
    tail = log[start:]
    n = int(re.search(rb'm4-temporal seq=([0-9]+) read=', tail)[1])
    lines = []
    for line in tail.splitlines(keepends=True):
        k = re.search(rb'(?:seq|seeded|aborted)=([0-9]+)', line)
        if not k or int(k[1]) >= n:
            lines.append(line)
    return paired(b''.join(lines))


def integrated(log, samples):
    def replaced(v):
        return v['drew']=='native' and v['ours'] and v['ours_gpu'] and not v['game'] and not v['game_gpu']

    intervals = sum(all(replaced(r['more']['verdict'][k]) for k in ('geometry','shadow','second'))
                    for r in samples if 'verdict' in r['more'] and
                    all(k in r['more']['verdict'] for k in ('geometry','shadow','second')))
    require(intervals, 'no joint camera and spot interval')
    # Other receipts are asynchronous. They prove activity in this run
    # only. Do not equate timer counts or infer a matched final frame.
    r = samples[-1]
    m, jobs = r['more'], r['others']
    for k in ('one','two'):
        require(not m[k]['lost_views'] and not m[k]['recovery']['draws_left_out'], k)
    skin = m['m4_skin']
    require(skin['programs'] and not skin['diverged'] and not skin['split'] and
            all(x['gpu'] and x['taken'] and not x['wrong'] for x in skin['programs'].values()), 'skin')
    for k in ('m4_sphere','m4_facing'):
        require(jobs[k]['gpu']['ours_n'], k)
    particles = jobs['m4_particles']
    require(particles['recorded'] and not particles['disagreed'] and not particles['unpublished'], 'particles')
    for k in ('m4_ao','m4_fog'):
        require(jobs[k]['ours_whole'] and jobs[k]['gpu'] and all(x['ours_n'] for x in jobs[k]['gpu'].values()), k)
    for k in ('full','reduced','chain'):
        s = m['m4_s21'][k]
        require(s['gpu'] and s['taken'] and not s['wrong'] and not s['split'], 'S21 '+k)
    light = m['light_own']
    require(light['mask']['native_gpu'] and light['tiles']['native']['gpu'] and light['native']['gpu']
            and not light['mask']['wrong'] and not light['raced'], 'lighting')
    require(len(light['camera_clears'])==4 and not light['camera_depth']['invalid'], 'camera')
    for t in light['camera_clears']+[light['camera_depth']]:
        require(t['native'] and t['submitted'] and t['recorded'], 'missing image command')
    for k in ('forward_depth','leading_colour','forward_colour'):
        x = m['gbuffer_own'][k]
        require(x['issued'] and x['recorded'] and not x['wrong'], k)
        if k != 'forward_depth':
            require(x['native_gpu']['n'], k)
    p = r['post']
    require(len(p['gpu'])==8 and all(x['ours_n'] for x in p['gpu'].values()), 'post')
    require(len(p['triangles']['gpu'])==4 and all(p['triangles']['gpu']), 'display')
    t = temporal(log.decode(errors='replace').splitlines(), False)
    c = t['evidence']
    # This arm requests native execution with neither comparison nor fault injection.
    require(c['gpu'] and c['issued']==t['plans']==c['linked']+1 and
            not (c['discard'] or c['seeded'] or c['aborted']), 'incomplete temporal execution')
    return dict(intervals=intervals, temporal_receipts=c['gpu'], presenter=verify(samples),
                imports=audit(samples), partial={k:jobs[k]['ours_part'] for k in ('m4_ao','m4_fog')})


def review(check, fault, own, reload, extent):
    data = [read(folder) for folder in (check, fault, own, reload, extent)]
    require(len({x[0] for x in data})==1, 'different builds')
    result = dict(library=data[0][0], check=paired(data[0][1]), fault=paired(data[1][1], True),
                  own=integrated(*data[2][1:]), restart=after_restart(*data[3][1:]),
                  resized=resize(data[4][1].splitlines(keepends=True), data[4][2]),
                  resized_pairs=paired(data[4][1]))
    for name, folder in [('fault', fault), ('own', own)]:
        records = (folder/'private/comparisons.jsonl').read_text().splitlines()
        receipt = handoff.report(map(json.loads, records), name=='fault')
        require(receipt['near_active'], 'missing directional work')
        result['sun_'+name] = receipt
    return result


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('check','fault','own','reload','extent'):
        parser.add_argument(name, type=Path)
    print(json.dumps(review(**vars(parser.parse_args())), indent=2))
