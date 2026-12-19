# SPDX-License-Identifier: GPL-2.0-or-later
"""The live shape census (vkb.compute.m4_shapes, TLG_M4_PLAN=1) of every given launch as plain lines for rules.cpp.

    shapes.py STATS.json... > shapes.txt
One line a (launch, program, shape): launch program count kind gx gy gz | buffers... | images w h d fmt ... | samplers wb wi
kind is `groups` or `indirect` (then gx gy gz are 0). A whole-range buffer (bytes 2^64 - 1) is written as `whole`.
"""
import json
import re
import sys
from pathlib import Path

PATTERN = re.compile(r'^(?:groups (\d+)x(\d+)x(\d+)|indirect) buffers ?(.*?) images ?(.*?) samplers (\d+) writes (\d+)/(\d+)$')


def main(paths):
    for p in paths:
        stats = json.loads(Path(p).read_text())
        shapes = stats.get('vkb', {}).get('compute', {}).get('m4_shapes', {}).get('programs', {})
        launch = Path(p).parent.name if Path(p).name == 'stats.json' else Path(p).stem
        for program, entry in sorted(shapes.items()):
            for text, count in sorted(entry['shapes'].items()):
                m = PATTERN.match(text)
                if not m:
                    raise SystemExit(f'{p}: a shape this reader does not know: {text}')
                gx, gy, gz, buffers, images, samplers, wb, wi = m.groups()
                kind = 'groups' if gx else 'indirect'
                sizes = ['whole' if b == '18446744073709551615' else b for b in buffers.split()]
                pics = []
                for x in images.split():
                    size, fmt = x.split(':')
                    pics += size.split('x') + [fmt]
                print(launch, program, count, kind, gx or 0, gy or 0, gz or 0, '|', *sizes, '|', *pics, '|', samplers, wb, wi)


if __name__ == '__main__':
    main(sys.argv[1:])
