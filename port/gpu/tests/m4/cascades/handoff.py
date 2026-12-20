# SPDX-License-Identifier: GPL-2.0-or-later
"""Report actual resolver choices separately from asynchronous GPU receipts."""
from collections import Counter
import argparse
import json
from pathlib import Path


def report(rows, fault=False):
    activity = [Counter() for _ in range(4)]
    reasons = Counter()
    seen, tickets = set(), set()
    for row in rows:
        layer = row["layer"]
        if type(layer) is not int or not 0 <= layer < 4:
            raise ValueError("invalid layer")
        c = activity[layer]
        event = row.get("event")
        if event == "gpu":
            if row["ns"] <= 0:
                raise ValueError("bad GPU receipt")
            c["gpu"] += 1
            continue
        if event is None and (row.get("result") == "not compared" or "refused" in row):
            c["refused"] += 1
            reasons[row.get("why", row.get("refused"))] += 1
            continue
        if row["n"] in seen or row["draw_count"] <= 0:
            raise ValueError("duplicate or empty draw decision")
        seen.add(row["n"])
        if event == "record":
            if row["missing"] or not row["ticket"] or row["ticket"] in tickets:
                raise ValueError("lost draws or bad timer")
            tickets.add(row["ticket"])
            c["record"] += 1
            if c["injected"]:
                c["resumed"] += 1
        elif event == "fallback":
            if row["why"] == "injected" and fault:
                c["injected"] += 1
            else:
                reasons[row["why"]] += 1
                c["fallback"] += 1
        else:
            raise ValueError("unknown event")
    for a in activity:
        if a["gpu"] > a["record"]:
            raise ValueError("unmatched GPU receipts")
    ok = all(a["gpu"] and (not fault or a["resumed"]) for a in activity[:2])
    return dict(layers=activity, reasons=reasons, near_active=bool(ok))


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("log", type=Path)
    ap.add_argument("--fault", action="store_true")
    args = ap.parse_args()
    verdict = report(map(json.loads, args.log.read_text().splitlines()), args.fault)
    print(json.dumps(verdict))
    if not verdict["near_active"]:
        raise SystemExit(1)
