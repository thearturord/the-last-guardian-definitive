# SPDX-License-Identifier: GPL-2.0-or-later
"""Check a live size transition with shortened lists on both sides.
The pass log records the selected path. Timers only prove activity
between reports, never a particular frame or its final colour.
"""
import json
from pathlib import Path
import re
import sys


def require(condition, reason):
    if not condition:
        raise ValueError(reason)


def check(lines, samples):
    phase = 0
    held = 0
    game, resumed = [0, 0], [0, 0]
    start = end = pos = 0
    for line in lines:
        pos += len(line)
        if b'm4-resize' not in line:
            continue
        row = {k.decode(): int(v) for k, v in re.findall(rb'(\w+)=(\d+)', line)}
        short = row['shortened']
        if b'm4-resize-pass' in line:
            slot = row['slot']
            if slot >= 2:
                continue
            if phase == 1:
                require(row['size'] == 4096 and not short and row['batches'], 'incomplete large view')
                game[slot] += 1
            if phase == 2:
                require(row['size'] == 2048, 'unexpected size after return')
                resumed[slot] += int(bool(short))
            continue
        before, after = row['previous'], row['applied']
        if short:
            require(row['requested'] == 4096 and after == 2048 and not phase, 'bad deferred size')
            held += 1
        if before == 2048 and after == 4096:
            require(not phase and not short, 'second entry or short handoff')
            phase, start = 1, pos
        elif before == 4096 and after == 2048:
            require(phase == 1 and row['step'] == 24, 'bad return')
            phase, end = 2, pos
        elif phase:
            require(phase == 1 and before == after == 4096, 'unpaired rebuild')
    require(phase == 2 and all(game+resumed), 'two lights and a round trip required')
    rows = [s['more'] for s in samples if 'two' in s['more']]
    before = [r for r in rows if r['log_at'] < start]
    after = [r for r in rows if r['log_at'] > end]
    require(before and len(after) >= 2, 'need bracketing samples')
    windows = []
    for key, timer in [('one', 'gpu_game_slot0'), ('two', 'gpu_game')]:
        pre, post, final = (r[key] for r in (before[-1], after[0], after[-1]))
        require(pre['taken'] and pre['times']['gpu_ours_whole'], 'missing earlier native work')
        require(not final['lost_views'] and not final['recovery']['slots_cleared'], 'lost a shadow')
        old = final['times'][timer] - pre['times'][timer]
        new = final['times']['gpu_ours_whole'] - post['times']['gpu_ours_whole']
        require(old > 0 and new > 0 and final['taken'] > post['taken'], 'missing GPU or recovery evidence')
        windows.append(dict(game_gpu_since_before=old, native_gpu_after=new))
    return dict(deferred=held, large_full_lists=game, resumed_short_lists=resumed, receipts=windows)


if __name__ == '__main__':
    root = Path(sys.argv[1])
    rows = [json.loads(x) for x in (root/'samples.jsonl').read_text().splitlines()]
    with (root/(root.name+'.log')).open('rb') as log:
        print(json.dumps(check(log, rows)))
