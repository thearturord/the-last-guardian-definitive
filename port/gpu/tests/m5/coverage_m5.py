# SPDX-License-Identifier: GPL-2.0-or-later
"""Check that the recorded display pairs are adjacent. Inventory gaps without
counting output snapshots as a way to replay the draws that produced them."""
import argparse
import collections
import json
from pathlib import Path


def inventory(folder):
    data=json.loads((folder/'dataset.json').read_text())
    with (folder/'frames.jsonl').open() as f:
        rows=[json.loads(line) for line in f]
    frames=data['whole_frames']
    if (data.get('failed') or data['bursts']!=1 or len(frames)!=6 or
            data['frames_a_burst']!=6 or data['dispatches']['whole_missing_something']):
        raise ValueError('incomplete burst')
    gaps=collections.Counter()
    counts=collections.Counter()
    def piece(late,name):
        entry,=late['snapshots'][name]
        if entry['size']!=[320,180,1,1] or not entry['piece']:
            raise ValueError('missing or resized image')
        return entry['piece']
    for i,record in enumerate(frames):
        late=record['late']
        if (record['n']!=i or not record['seen_to_the_end'] or late['n']!=i or
                'error' in late or not late['view']):
            raise ValueError('unpaired interval')
        items=[r for r in rows if r.get('n')==i and r['burst']==0]
        if collections.Counter(r.get('pass') for r in items)!=collections.Counter([None,'second_light','gbuffer']):
            raise ValueError('incomplete shadow or geometry records')
        cam,=[r for r in items if r.get('pass')=='gbuffer']
        if cam['frame_view']!=late['view'] or record['s11']['view']!=late['view']:
            raise ValueError('mixed cameras')
        inputs=late['inputs']
        for k in ('after24','hdrAfter'):
            if (inputs[k]['view']!=late['view'] or inputs[k]['n']!=i or
                    'error' in inputs[k] or not inputs[k]['reference']['draws']):
                raise ValueError('unpaired display inputs')
        if piece(late,'after21')!=piece(late,'before23'):
            raise ValueError('intervening colour producer')
        if i and len({piece(late,k) for k in ('before26','ui28','hdrRead','hdrScene')})!=1:
            raise ValueError('intervening UI producer')
        for role in ('inputs','leading_inputs'):
            if role not in record.get('s16',{}):
                gaps['S16 '+role]+=1
        if piece(late,'fullscreen21')!=piece(late,'transparent21'):
            counts['changed_by_transparency']+=1
            if 'transparent21' not in inputs:
                gaps['S21 changed without recorded draw inputs']+=1
        counts['same_camera']+=1
    return dict(intervals=len(frames),pairs=len(frames)-1,counts=counts,
                missing_upstream=gaps,scope='recorded S21 output through HDR only')


if __name__=='__main__':
    args=argparse.ArgumentParser(description=__doc__)
    args.add_argument('folder',type=Path)
    print(json.dumps(inventory(args.parse_args().folder),indent=2))
