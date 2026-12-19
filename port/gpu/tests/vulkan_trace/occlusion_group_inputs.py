# SPDX-License-Identifier: GPL-2.0-or-later
"""What the three draws and the two blurs of the occlusion group read, and from when.

occlusion_lifetime.py follows what the two occlusion dispatches bind. This follows
the rest of the group of seven: for every bound range of the half-depth draw, the
screen occlusion draw, both blur dispatches and the draw that joins the results it
names the last writer before the command, how many submissions earlier that was,
whether that writer is a member of the same group, and whether two bindings of one
command or a binding and a target share memory. Nothing is run.

    occlusion_group_inputs.py INDEXED_CAPTURE_DIR MODULES OUT_DIR

PASS: no command of a group reads memory one of its targets occupies, no two targets
of a group share memory, and every range a group member reads was last written
either by an earlier member of the same group or before the group began.
"""
from collections import Counter, defaultdict
import json
from pathlib import Path
import sys
from camera_compute import physical
from occlusion_lifetime import accesses, group, rights, study, touch, who
from rows import require

NAMES = ('half depth draw', 'tile cull', 'occlusion', 'screen occlusion draw', 'blur x', 'blur y', 'joining draw')


def spans(memory, row, may_write):
    """(label, span, written) of one command: bindings in order, then targets."""
    out = []
    a = row[4]
    for k, d in enumerate(a['descriptors']):
        span = physical(memory, d) if str(d[1]) in memory else (-d[1], 0, 1)
        size = d[3] if d[0].endswith('_BUFFER') else None
        write = bool(may_write[k]) if may_write is not None else False
        out.append((f'{"buffer" if size is not None else "image"} {k}' + (f' ({span[2] - span[1]} bytes)' if size is not None else ''), span, write))
    seen = set()
    for t in a.get('targets') or ():
        if t and t[0] not in seen:  # (one image attached as depth and as stencil is one target)
            seen.add(t[0])
            mem, start, n = memory.get(str(t[0]), (-t[0], 0, 1))
            out.append(('target', (mem, start, start + n), True))
    return out


def overlap(a, b):
    return a[0] == b[0] and a[1] < b[2] and b[1] < a[2]


def main(root, modules, out):
    with (root / 'resolved.jsonl').open() as f:
        rows = list(map(json.loads, f))
    memory = rows.pop()['memory']
    may_write = rights(root, modules, rows, out / 'rights2.json')
    found, _, _, _ = study(rows, memory, may_write)
    touched, _ = touch(rows, memory, may_write)
    summary = defaultdict(Counter)
    ages = defaultdict(Counter)
    bad = []
    groups = 0
    previous_end = None  # (the last command of the group before: what was written after it was written since the last frame's occlusion)
    for f in found:
        c, a = f['cull'], f['occlusion']
        group(rows, f)  # (requires the seven in one submission, in the expected order)
        work = [j for j in range(a + 1, min(len(rows), a + 60)) if rows[j][3].startswith(('Draw', 'Dispatch'))][:4]
        before = next(j for j in range(c - 1, -1, -1) if rows[j][3].startswith(('Draw', 'Dispatch')))
        members = (before, c, a, *work)
        groups += 1
        written = []  # (member, span) of every target of the group so far
        for n, j in enumerate(members):
            s = spans(memory, rows[j], may_write.get(j) if rows[j][3].startswith('Dispatch') else None)
            reads = [(label, span) for label, span, w in s if not w]
            writes = [(label, span) for label, span, w in s if w]
            for label, span in reads:
                for wl, ws in writes:
                    if overlap(span, ws):
                        bad.append(f'{NAMES[n]} at row {j}: {label} shares memory with its own {wl}')
            for i, (_, x) in enumerate(writes):
                for _, y in writes[i + 1:]:
                    if overlap(x, y):
                        bad.append(f'{NAMES[n]} at row {j}: two targets share memory')
            for label, span in reads:
                producer = next((p for p in range(j - 1, -1, -1)
                                 if any(m == span[0] and st < span[2] and span[1] < e and w for m, st, e, w, _ in touched[p])), None)
                key = NAMES[n] + ': ' + label
                if producer is None:
                    summary[key]['no writer in the capture'] += 1
                elif producer in members:
                    summary[key]['this group\'s ' + NAMES[members.index(producer)]] += 1
                else:
                    when = 'first group of the capture' if previous_end is None else \
                        'after the group before ended' if producer > previous_end else 'BEFORE the group before ended'
                    summary[key][f'{who(rows, producer)}, {when}'] += 1
                    ages[key][rows[j][1] - rows[producer][1]] += 1
                    if members[0] < producer < j:
                        # (a writer inside the group's span that is not a member)
                        if not rows[producer][3].startswith('Copy'):
                            bad.append(f'{NAMES[n]} at row {j}: {label} written inside the group by row {producer} ({who(rows, producer)})')
            for _, span in writes:
                for m, other in written:
                    if overlap(span, other) and (m, n) not in ((1, 2), (3, 5), (2, 2), (0, 0)):
                        # allowed: the occlusion writes the target the cull bound; blur y writes back what the screen draw drew
                        if not (m == 1 and n == 2) and not (m == 3 and n == 5):
                            bad.append(f'{NAMES[n]} at row {j}: its target shares memory with the target of {NAMES[m]}')
                written.append((n, span))
        previous_end = members[-1]
    for key in sorted(summary, key=lambda k: (NAMES.index(k.split(':')[0]), k)):
        print(key)
        for what, count in sorted(summary[key].items(), key=lambda t: -t[1]):
            print(f'    last written by: {what} ({count})')
        if ages[key]:
            print('    submissions earlier:', ', '.join(f'{a} ({b})' for a, b in sorted(ages[key].items())))
    stale = sorted(k for k, v in summary.items() if any('BEFORE' in what for what in v))
    print('groups:', groups, '; submissions from one group to the next:', dict(Counter(
        rows[b['cull']][1] - rows[a['cull']][1] for a, b in zip(found, found[1:]))))
    print('inputs last written before the previous group ended (older than one frame):', stale or 'none')
    (out / 'group-inputs.json').write_text(json.dumps({k: dict(v) for k, v in summary.items()}, indent=1))
    for b in bad[:20]:
        print('FAIL', b)
    print('PASS: no member reads a target of its own, targets are distinct, and nothing outside the group writes a member\'s input inside the group'
          if not bad else f'FAIL: {len(bad)}')
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main(Path(sys.argv[1]), Path(sys.argv[2]), Path(sys.argv[3])))
