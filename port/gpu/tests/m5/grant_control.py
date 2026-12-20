# SPDX-License-Identifier: GPL-2.0-or-later
"""Can the recorded order distinguish draw admission from ordinary grants?"""
from pathlib import Path
import argparse
import json
import admission
import imports
import receipts as s
import release_audit as r


def ordinary(events):
    # Reconstruct a normal grant at the first graphics decision after Hold.
    # No help from the witness, timestamps, Release, Add or callbacks.
    waiting=[]
    for event in events:
        t,a,b,c,i,k,w,p=event
        if k==s.ADMITTED:
            waiting.append(i)
            continue
        yield event
        if k==s.DECISION and a==0:
            for job in waiting:
                yield t,0,b,0,job,s.GRANT,w,p
            waiting.clear()


def run(raw):
    admission.verify(raw)
    actual=s.audit(r.EVENT.iter_unpack(raw),2)
    restored=s.audit(ordinary(r.EVENT.iter_unpack(raw)),2)
    # Give every admitted draw a false dependency handle. The queue
    # oracle cannot tell. The independent binding oracle must reject it.
    damage=bytearray(raw)
    count=0
    for j,(t,a,b,c,i,k,w,p) in enumerate(r.EVENT.iter_unpack(raw)):
        if k==s.ADMITTED:
            r.EVENT.pack_into(damage,j*r.EVENT.size,t,a,b,c^1,i,k,w,p)
            count+=1
    damaged=s.audit(r.EVENT.iter_unpack(damage),2)
    if not count or any(x['errors'] for x in (actual,restored,damaged)):
        raise ValueError('release or callback decisions disagree')
    try:
        admission.verify(damage)
    except ValueError as exc:
        if 'incorrect producer' not in str(exc):
            raise
    else:
        raise ValueError('binding oracle accepted a false witness')
    checks=('predicted','callbacks','delayed_callbacks','signal_edges')
    counts={k:actual['counts'][k] for k in checks}
    if not all(counts.values()) or any(x['counts'][k]!=counts[k]
        for x in (restored,damaged) for k in checks):
        raise ValueError('incomplete or different samples')
    return dict(counts,admissions=count,ordinary_same_order=True,
                bad_witness_same_order=True,bad_witness_rejected_by_bindings=True)


if __name__=='__main__':
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('folder',type=Path)
    print(json.dumps(run(imports.load(parser.parse_args().folder)[0])))
