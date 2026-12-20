# SPDX-License-Identifier: GPL-2.0-or-later
"""Check that the recorded display pairs are adjacent. Inventory gaps without
counting output snapshots as a way to replay the draws that produced them."""
import argparse
import collections
import json
from pathlib import Path


def forward_links(s16, n, view):
    # The DSV is rebound. Check its bytes, including stencil, independently
    # of its handle. Colour must stay on the original six targets.
    if (s16.get('error') or s16['n']!=n or s16['view']!=view or
            s16['steps']!=['before700','after700','before760','after760']):
        raise ValueError('incomplete forward interval')
    for role, name in [('leading_inputs','700'),('inputs','760')]:
        ctx=s16[role]
        if (ctx.get('error') or ctx['n']!=n or ctx['view']!=view or ctx['list']!=name
                or not ctx['reference']['draws']):
            raise ValueError('mixed forward inputs')
    snaps=s16['snapshots']
    left,right=snaps['after700'],snaps['before760']
    if len(left)!=7 or len(right)!=7:
        raise ValueError('incomplete forward targets')
    for i,(a,b) in enumerate(zip(left,right)):
        if (not a['piece'] or any(a[k]!=b[k] for k in ('piece','size','format','parts','depth','stencil'))
                or (i<6 and a['view']!=b['view']) or a['depth']!=(i==6) or a['stencil']!=(i==6)):
            raise ValueError('changed forward target')


def fog_links(late, source):
    keys=['before18a','after18a','before18b','after18b']
    if late['steps'][:4]!=keys:
        raise ValueError('incomplete fog interval')
    def target(key):
        x,=late['snapshots'][key]
        if (x['format']!=122 or x['size']!=[320,180,1,1] or not x['piece'] or
                not x['view'] or x['view']!=late['targets'][key]):
            raise ValueError('wrong fog target')
        return x['view'],x['piece']
    start,fog,decals,end=map(target,keys)
    if (start!=(source['view'],source['piece']) or fog!=decals or fog[0]==start[0] or
            end[0]!=fog[0] or end!=target('before19')):
        raise ValueError('unaccounted colour change')
    for key in ('after18a','after18b'):
        x=late['inputs'][key]
        if (x.get('error') or x['n']!=late['n'] or x['view']!=late['view'] or
                x['reference']['unread']):
            raise ValueError('missing or mixed fog inputs')
    if len(late['inputs']['after18a']['reference']['draws'])!=1:
        raise ValueError('missing fog triangle')
    return fog!=end


def box_shadows(late,rows):
    # Frame lines may be flushed in either order. The channel determines
    # which light is sampled, not the physical order of the JSON lines.
    ref=late['inputs']['after18b']
    by_view={x['view']:x for x in ref['device']['textures']}
    by_role={r.get('pass'):r['reference'] for r in rows if r.get('pass')!='gbuffer'}
    for k,role in enumerate((None,'second_light')):
        cmd=ref['reference']['draws'][k]
        x=by_view[cmd['ps']['images'][1][1]]
        if (x['format']!=126 or x['size']!=[2048,2048,1,1] or
                not x['piece'] or x['piece']!=by_role[role]['piece']):
            raise ValueError('wrong shadow version for late mask')


def inventory(folder,required=6):
    data=json.loads((folder/'dataset.json').read_text())
    with (folder/'frames.jsonl').open() as f:
        rows=[json.loads(line) for line in f]
    frames=data['whole_frames']
    width=data['frames_a_burst']
    if (data.get('failed') or data['bursts']<1 or width<2 or len(frames)!=required or
            width*data['bursts']!=required or data['given_up'] or data['dispatches']['left_out'] or
            data['dispatches']['whole_missing_something']):
        raise ValueError('incomplete burst')
    colour={}
    with (folder/'dispatches.jsonl').open() as f:
        seen=collections.defaultdict(collections.Counter)
        total=0
        for line in f:
            draw=json.loads(line)
            total+=1
            if 'whole' in draw:
                w=draw['whole']
                if not 0<=w['frame']<len(frames) or w.get('missing'):
                    raise ValueError('incomplete or orphan dispatch')
                seen[w['frame']][draw['program']]+=1
                if draw['program']=='00000000775d0654':
                    target,=[x for x in w['images'] if x['written']]
                    if w['frame'] in colour or not target['after']:
                        raise ValueError('ambiguous lighting output')
                    colour[w['frame']]=target['after']
    if (total!=data['dispatches']['kept'] or
            sum(x.total() for x in seen.values())!=data['dispatches']['whole'] or
            any(seen[i]!=collections.Counter(frame['came_by']) for i,frame in enumerate(frames))):
        raise ValueError('missing or misplaced dispatch')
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
        items=[r for r in rows if r.get('n')==i and r['burst']==i//width]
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
        if i%width and len({piece(late,k) for k in ('before26','ui28','hdrRead','hdrScene')})!=1:
            raise ValueError('intervening UI producer')
        for role in ('inputs','leading_inputs'):
            if role not in record.get('s16',{}):
                gaps['S16 '+role]+=1
        if required==12 and not gaps:
            forward_links(record['s16'],i,late['view'])
            counts['forward_attachments']+=7
            snaps=record['s16']['snapshots']
            if snaps['before700'][0]['piece']!=colour.get(i):
                raise ValueError('different source from lighting')
            counts['lighting_to_forward']+=1
            if piece(late,'before19')!=piece(late,'after19') or piece(late,'after19')!=piece(late,'before20'):
                raise ValueError('later producer before temporal')
            if any(k in inputs or k in late['snapshots'] for k in ('before18a','after18a','before18b','after18b')):
                changed=fog_links(late,snaps['after760'][0])
                box_shadows(late,items)
                counts['late_shadow_links']+=2
                counts['fog_boundaries']+=1
                counts['decal_changes']+=int(changed)
            elif snaps['after760'][0]['piece']!=piece(late,'before19'):
                counts['imported_scene_changes_after_forward']+=1
        if piece(late,'fullscreen21')!=piece(late,'transparent21'):
            counts['changed_by_transparency']+=1
            if 'transparent21' not in inputs:
                gaps['S21 changed without recorded draw inputs']+=1
        counts['same_camera']+=1
    if counts['fog_boundaries'] not in (0,len(frames)):
        raise ValueError('partial fog coverage')
    return dict(intervals=len(frames),pairs=len(frames)-data["bursts"],counts=counts,
                missing_upstream=gaps,scope='recording inventory, no execution proof')


if __name__=='__main__':
    args=argparse.ArgumentParser(description=__doc__)
    args.add_argument('folder',type=Path)
    args.add_argument('--layers',action='store_true')
    a=args.parse_args()
    verdict=inventory(a.folder,12 if a.layers else 6)
    print(json.dumps(verdict,indent=2))
    if a.layers and (verdict['missing_upstream'] or verdict['counts']['changed_by_transparency']!=12):
        raise SystemExit('missing same-burst forward and transparency inputs')
