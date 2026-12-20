# SPDX-License-Identifier: GPL-2.0-or-later
"""Offline replay of issue 74 release boundaries in /coord_trace dumps.

Use the 40-byte event layout of native_coord_trace.cpp and the same job
identity as coord_check.py. Model queue-only authorization from Hold and
GameSubmitReach, never from Release. Score against Release afterwards.
A coincident cut does not prove dependencies or permission to submit.
"""
import argparse
from bisect import bisect_right
from collections import Counter, defaultdict
from dataclasses import dataclass
import json
from pathlib import Path
import struct

EVENT = struct.Struct('<QQQQIBBH')
ENQ, HOLD, RELEASE, ADD, BEGIN, END = 1, 4, 5, 6, 7, 8
SUBMIT, CALL, REACH, GPU, FLIP, CHUNK, NATIVE = 10, 11, 12, 16, 17, 19, 24
USE, ROUTE = 9, 21
GRAPHICS, SIGNAL, WAIT = 0, 1, 2


@dataclass
class Job:
    queue: int
    mark: int
    held: int = -2
    released: int = -2
    value: int = -1
    begin: int = -1
    end: int = -1
    native: int = 0
    release_ns: int = -1


def audit(events):
    jobs, submits, gpu = {}, {}, set()
    cuts, cut_indices, held = [], defaultdict(list), []
    counts, bad, queues, routes = Counter(), Counter(), defaultdict(Counter), Counter()
    for t, a, b, c, i, kind, _, _ in events:
        # A successful frame seal publishes graphics only. The separate
        # receipt checker verifies the typed pair and callback boundary.
        if kind==65 and b==0:
            counts['renderer_publications']+=1
            cut_indices[GRAPHICS].append(len(cuts))
            cuts.append((GRAPHICS,t))
        elif kind == REACH:
            if a <= 64:  # an internal cut on NoQueue cannot authorize work
                cut_indices[a].append(len(cuts))
                cuts.append((a,t))
            else:
                counts['internal_cuts'] += 1
        elif kind == CALL:
            counts['submit_calls'] += 1
        elif kind == FLIP:
            counts['flips'] += 1
        elif kind == GPU:
            gpu.add(a)
        elif kind in (SUBMIT,CHUNK):
            # A split can reach the driver before the final timeline signal.
            submits[a] = min(t, submits.get(a,t))
            if kind == CHUNK:
                counts['chunks'] += 1
        elif kind in (ENQ,HOLD,RELEASE,ADD,BEGIN,END,NATIVE):
            if not i or (kind != ENQ and i not in jobs):
                counts['unidentified_'+str(kind)] += 1
                continue
            if kind == ENQ:
                if i in jobs:
                    bad['duplicate_enqueue'] += 1
                jobs[i] = Job((a >> 8) & 255, (a >> 16) & 255)
                continue
            j = jobs[i]
            if kind == HOLD:
                if j.held != -2:
                    bad['duplicate_hold'] += 1
                j.held = len(cuts)-1
                held.append(j)
            elif kind == RELEASE:
                if j.released != -2:
                    bad['duplicate_release'] += 1
                if j.held < 0:
                    counts['partial_start_releases'] += 1
                if j.held == -2:
                    bad['release_without_hold'] += 1
                j.release_ns = t
                j.released = len(cuts)-1
            elif kind == ADD:
                if j.value >= 0:
                    bad['duplicate_add'] += 1
                j.value = a
            elif kind == BEGIN:
                if j.begin >= 0:
                    bad['duplicate_record'] += 1
                j.begin = t
            elif kind == END:
                if j.end >= 0:
                    bad['duplicate_record_end'] += 1
                j.end = t
            elif kind == NATIVE:
                j.native = a

    counts['cuts'] = len(cuts)
    # Predict from the resolver's actual Hold order, not Enq order.
    # No label IDs exist in this format. A wait conservatively inherits
    # every earlier visible signal's cut, including waits on other queues.
    # The per-queue prefix propagates it to later jobs. A missing submit
    # leaves the prediction pending. Never grant the two-cut escape.
    prefix = Counter()
    signals = -1
    for j in held:
        q = j.queue
        own = cut_indices[q]
        idx = bisect_right(own, j.held)
        first = own[idx] if idx < len(own) else len(cuts)
        predicted = max(first, prefix[q])
        if j.mark == WAIT:
            predicted = max(predicted, signals)
            counts['wait_marks'] += 1
            if signals <= j.held:
                counts['unresolved_wait_origin'] += 1
        prefix[q] = predicted
        if j.mark:
            if j.mark == SIGNAL:
                counts['signal_marks'] += 1
                signals = max(signals,predicted)
            elif j.mark != WAIT:
                bad['bad_mark'] += 1
            continue
        if j.held < 0:
            counts['partial_start_holds'] += 1
            continue
        stats = queues[q]
        stats['held'] += 1
        graphics = cut_indices[GRAPHICS]
        g = bisect_right(graphics,j.held)
        escape = graphics[g+1] if g+1 < len(graphics) else len(cuts)
        actual = j.released
        if actual < 0:
            if j.value >= 0:
                bad['added_without_release'] += 1
            if predicted < len(cuts)-1:
                stats['missing_after_predicted_cut'] += 1
            stats['pending_at_end'] += 1
            continue
        if actual <= j.held:
            bad['no_new_cut'] += 1
            continue
        if escape < first and escape <= actual:
            stats['two_graphics_exception'] += 1
        elif actual < first:
            bad['before_authorization'] += 1
            continue
        elif first == actual:
            stats['first_cut'] += 1
        else:
            stats['later_cut'] += 1
            routes[f'{q}->{cuts[actual][0]}'] += 1
        if predicted == actual:
            stats['prefix_match'] += 1
        elif predicted < actual:
            stats['prefix_early'] += 1
        else:
            stats['prefix_late'] += 1
        if j.value not in submits:
            if actual < len(cuts)-1:
                stats['missing_submit_before_tail'] += 1
            stats['no_submit_observed'] += 1
            continue
        stats['submitted'] += 1
        if j.end < j.begin or j.begin < 0:
            bad['missing_record'] += 1
        if submits[j.value] < j.release_ns:
            bad['submit_before_release'] += 1
        if j.value not in gpu:
            stats['no_gpu_interval'] += 1
        if 0 <= j.end < cuts[actual][1]:
            stats['recorded_before_release_cut'] += 1
        if j.native:
            stats['native_tag_'+str(j.native)] += 1
    total = sum(queues.values(), Counter())
    reproduced = bool(total['submitted'] and not bad and not any(total[k] for k in (
        'prefix_early', 'prefix_late', 'two_graphics_exception',
        'missing_after_predicted_cut', 'missing_submit_before_tail')))
    return dict(observed=counts, queues=dict(queues), delayed_routes=routes,
                totals=total, violations=bad, reproduced=reproduced)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('paths',nargs='+',type=Path)
    args = parser.parse_args()
    failed = False
    for path in args.paths:
        evidence = audit(EVENT.iter_unpack(path.read_bytes()))
        if not evidence['reproduced']:
            failed = True
        print(json.dumps(dict(path=path.name, **evidence)),flush=True)
    return int(failed)


if __name__ == '__main__':
    raise SystemExit(main())
