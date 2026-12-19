# SPDX-License-Identifier: GPL-2.0-or-later
"""Extend the sampled skinning windows using the same recording's submitted commands.

Run in tlg-dev with layouts11, check-11/modules and optionally the original
skin_lifetime.py report as a population check. Compare
potential GPU overwrites and bound read ranges. Never infer a shader used
every byte, a complete write, a completion fence or safe retirement.
"""
import json
import sys
import tempfile
from collections import Counter, defaultdict
from bisect import bisect_right
from contextlib import redirect_stdout
from pathlib import Path

from camera_compute import physical
from host_access import allocations
from occlusion_lifetime import accesses, rights, set_references
from rows import require
from skin_lifetime import NORMAL, WRITES, Ranges, implicit, names, writes
from submitted import extract
from table_shaders import main as check_graphics


def windows(samples):
    result = []
    for row in samples:
        seq = row[0]
        if not result or seq > result[-1][1] + 1:
            result.append([seq, seq])
        else:
            require(seq == result[-1][1] + 1, 'sample order')
            result[-1][1] = seq
    require(result, 'no samples')
    return result


def expand(root, tmp, samples, meta, limit):
    # At most limit commands after each uninterrupted sample. Never bridge
    # the remaining gap. Each original row must match by sequence, submit,
    # call ID and operation, including the complete compute binding list.
    sections = windows(samples)
    original = {r[0]: r for r in samples}
    out = []
    matched = 0
    def observe(row):
        nonlocal matched
        seq = row[0]
        if seq in original:
            old = original[seq]
            require(old[:4] == row[:4], f'sample mismatch at {seq}')
            if old[3].startswith('Dispatch'):
                require(all(old[4][k] == row[4][k] for k in ('pipeline','descriptors','sets')),
                        f'binding mismatch at {seq}')
            matched += 1
            out.append(old)
        elif any(end < seq <= end + limit for _, end in sections):
            if isinstance(row[4], dict):
                row[4].pop('push', None)
            out.append(row)
    with redirect_stdout(sys.stderr):
        extract(root/'commands.jsonl', tmp/'sample', root/'states.jsonl', observe=observe)
    require(matched == len(samples), 'sample missing from submission replay')
    require(all(b[0] > a[0] for a, b in zip(out, out[1:])), 'duplicate or reordered commands')
    with (tmp/'sample').open() as f:
        for line in f:
            last = line
    actual = json.loads(last)
    require(len(meta['queues']) == 1 and actual['queues'] == meta['queues'], 'queue mismatch')
    require(actual['memory'] == meta['memory'], 'allocation map mismatch')
    return out


def first_after(events, seq, end):
    """Only search an uninterrupted portion of the submitted sequence."""
    i = bisect_right(events, seq, key=lambda event: event[0])
    return events[i] if i < len(events) and events[i][0] <= end else None


def audit(samples, rows, memory, programs, masks, host, resolve_sets):
    # Keep the original population fixed. New commands can supply the next
    # potential writer, but must never increase the number under investigation.
    original = {r[0] for r in samples}
    targets = Ranges()
    versions = []
    normal = []
    for i, (seq, sub, _, op, args) in enumerate(rows):
        if seq not in original or op != 'Dispatch':
            continue
        name = programs.get(args['pipeline'])
        if name not in WRITES and name != NORMAL[-1]:
            continue
        require(i in masks and not args['sets'], 'missing producer rights')
        buffers, mask = writes(args['descriptors'], masks[i])
        require(mask == WRITES.get(name, 2), f'changed write mask for {name}')
        for slot, (d, write) in enumerate(buffers):
            if write:
                span = physical(memory, d)
                require(span[0] not in host, 'mapped output needs host tracking')
                targets.add(span)
                pool = versions if name in WRITES else normal
                pool.append((seq, sub, name, slot, d[1], span))

    # A descriptor set that could have named an output at any point in the
    # trace is a possible reader, even if its actual index is unavailable.
    # Keep these bounds separate from actual resolved binding ranges.
    outs = sorted({v[-1] for v in versions})
    refs = resolve_sets(outs)
    events = defaultdict(list)
    readers, uncertain = defaultdict(list), defaultdict(list)
    for i, row in enumerate(rows):
        seq, sub, _, op, args = row
        name = op
        if op.startswith('Dispatch'):
            require(not args['sets'] and i in masks, f'unresolved compute at {seq}')
            name = programs.get(args['pipeline'], 'unknown')
        if op.startswith('Draw'):
            for key in args['sets']:
                for span in refs.get(key, ()):
                    uncertain[span].append((seq, sub))
        for span in implicit(row, memory):
            for hit in targets.hits(span):
                uncertain[hit].append((seq, sub))
        for m, lo, hi, write, read in accesses(memory, row, masks.get(i)):
            span = (m, lo, hi)
            if not write:
                if read:
                    for hit in targets.hits(span):
                        readers[hit].append((seq, sub, op))
                continue
            for hit in targets.hits(span):
                handles = []
                if op.startswith('Dispatch'):
                    handles = [d[1] for d, w in zip(args['descriptors'], masks[i], strict=True)
                               if w and physical(memory, d) == span]
                events[hit].append((seq, sub, name, span, handles))

    original_ends = {s: end for start, end in windows(samples) for s in range(start, end + 1)}
    extended_ends = {s: end for start, end in windows(rows) for s in range(start, end + 1)}
    def report(pool):
        observed, added, gaps = Counter(), Counter(), Counter()
        uses, late_examples, late_roles, wet = Counter(), [], Counter(), Counter()
        missing, examples = [], []
        for seq, sub, name, slot, handle, span in pool:
            require(any(e[0] == seq for e in events[span]), 'missing producer event')
            old = first_after(events[span], seq, original_ends[seq])
            new = first_after(events[span], seq, extended_ends[seq])
            if new:
                # Exclude the overwriting dispatch itself. A shader may also
                # read through its writable binding, especially normalize.
                cutoff = new[0] - 1
                possible = first_after(uncertain[span], seq, cutoff)
                if possible:
                    uses['unresolved_set_or_implicit_range'] += 1
                if first_after(readers[span], seq, cutoff):
                    at = bisect_right(readers[span], cutoff, key=lambda e: e[0]) - 1
                    last, last_sub, op = readers[span][at]
                    uses['resolved_read_range'] += 1
                    if last_sub != sub:
                        uses['resolved_read_in_later_submit'] += 1
                        reader_index = bisect_right(rows, last, key=lambda r: r[0]) - 1
                        reader = rows[reader_index]
                        role = programs.get(reader[4]['pipeline'], 'unknown') if op.startswith('Dispatch') else op
                        late_roles[role] += 1
                        if role in ('08d09057', '3cc5f11c'):
                            # The force variants read the vertex stream in the first
                            # buffer slot. A shared allocation alone proves nothing.
                            bindings = reader[4]['descriptors']
                            index = next(k for k, d in enumerate(bindings) if d[0].endswith('_BUFFER'))
                            flags = masks[reader_index]
                            require(not flags[index] and physical(memory, bindings[index]) == span,
                                    f'unexpected wetness vertex binding at {last}')
                            wet[role] += 1
                        if len(late_examples) < 3:
                            late_examples.append([seq, sub, name, slot, last, last_sub, op, new[0]])
            if old:
                require(old == new, 'extension changed known writer')
                observed[old[2]] += 1
            elif new:
                at, submit, writer, actual, handles = new
                exact = actual == span and len(handles) == 1
                kind = 'same handle' if handles == [handle] else 'alias'
                added[(writer + ' ' + kind) if exact else 'partial or ambiguous'] += 1
                gaps[submit - sub] += 1
                if len(examples) < 6:
                    examples.append([seq, name, slot, at, writer, handle, handles])
            else:
                missing.append([seq, name, slot, extended_ends[seq]])
        return dict(total=len(pool), original=observed, extended=added, submit_index_delta=gaps,
                    before_next_write=uses, later_reads=late_examples, last_later_binding=late_roles,
                    wet_force_first_buffer=wet,
                    still_open=len(missing), unresolved_examples=missing[:6], examples=examples)

    return dict(sample=windows(samples), expanded=windows(rows), skin=report(versions), normalized=report(normal))


def judge(root, modules, tmp, samples, meta, rows, masks):
    draws = [(seq, a['pipeline']) for seq, _, _, op, a in rows if op.startswith('Draw')]
    inventory = tmp/'graphics.txt'
    inventory.write_text(''.join(f'{seq} {pipe}\n' for seq, pipe in draws))
    with redirect_stdout(sys.stderr):
        check_graphics(root, modules, inventory)
    def resolve_sets(outs):
        refs, _ = set_references(root, meta['memory'], [(s, s) for s in outs], tmp/'views.json')
        return refs
    report = audit(samples, rows, meta['memory'], names(root, modules), masks,
                   allocations(root/'mappings.jsonl')[1], resolve_sets)
    require(report['skin']['total'] and report['normalized']['total'], 'missing skin or normal outputs')
    report.update(draws=len(draws), graphics_pipelines=len({p for _, p in draws}),
                  dispatches=len(masks), extra_rows=len(rows)-len(samples))
    return report


def compare_baseline(report, baseline):
    """Make sure that no original output disappeared from the new walk."""
    for key, total, unknown in (
            ('skin', baseline['output_bindings'], baseline['uses']['unbounded_end']),
            ('normalized', baseline['normal_handoffs'],
             baseline['after_followup']['gap'] + baseline['after_followup']['end'])):
        part = report[key]
        require(part['total'] == total and sum(part['original'].values()) == total - unknown,
                f'{key}: changed original population')
        require(sum(part['extended'].values()) + part['still_open'] == unknown,
                f'{key}: dropped unresolved interval')
    require(report['skin']['original'].get(NORMAL[-1]) == baseline['normal_handoffs'],
            'changed normal handoffs')


def main(root, modules, baseline=None):
    samples = list(map(json.loads, (root/'resolved.jsonl').open()))
    meta = samples.pop()
    with tempfile.TemporaryDirectory() as work:
        tmp = Path(work)
        rows = expand(root, tmp, samples, meta, 12000)
        masks = rights(root, modules, rows, tmp/'rights.json')
        report = judge(root, modules, tmp, samples, meta, rows, masks)
        if baseline:
            compare_baseline(report, json.loads(baseline.read_text()))
        print(json.dumps(report, indent=2))


if __name__ == '__main__':
    main(*map(Path, sys.argv[1:]))
