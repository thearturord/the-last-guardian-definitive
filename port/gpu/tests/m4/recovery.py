# SPDX-License-Identifier: GPL-2.0-or-later
"""Check only completed, same-output rollback samples. Unknown commands cannot pass."""
import argparse
import json
from pathlib import Path

def check(compute):
    post = compute["m4_post"]
    pictures = post["pictures"]["by_view"]
    missing, wrong, insensitive, counts = [], [], [], {}
    for family, base, n in [('post',400,16), ('fog',432,3), ('s21',448,3)]:
        for index in range(n):
            key = family + str(index)
            v = pictures.get(str(base+index))
            if not v:
                missing.append(key)
                continue
            if (v["different"] or v["control_caught"] or v["control_missed_original_changed"]
                    or v["control_missed_original_unchanged"]):
                wrong.append(key)
            changed, unchanged = v["equal_changed"], v["equal_unchanged"]
            counts[key] = [changed,unchanged]
            if not changed:
                insensitive.append(key)
            if not (changed+unchanged):
                missing.append(key)
    return dict(counts=counts, missing=missing, wrong=wrong, no_change_seen=insensitive)

if __name__=="__main__":
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('stats',type=Path)
    result=check(json.loads(p.parse_args().stats.read_text())['vkb']['compute'])
    print(json.dumps(result))
    raise SystemExit(int(any(result[k] for k in ('wrong','missing','no_change_seen'))))
