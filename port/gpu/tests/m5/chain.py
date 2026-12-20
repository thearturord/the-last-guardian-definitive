# SPDX-License-Identifier: GPL-2.0-or-later
"""M5 camera and S11 dependencies in physical submission order.
This is a diagnostic of observed accesses, not an authorization source.
"""
import argparse
from bisect import bisect_left, bisect_right
from collections import Counter, defaultdict
import json
from pathlib import Path
import statistics

import boundaries as bb
import imports as imp
import receipts
import release_audit as r
import versions as v
from history import require, STAGES

POSE, MASK_USE, TARGETS, LANE = range(53,57)
SKIN = {0xb5a91460,0xbdcd8c92,0x46e97de8,0x54e22353,0xdca25e50,0x06b8f121,0xa2f5a6cc}
DEFERRED = tuple(int(x,16) for x in STAGES)
# gpu_shaders.family in the local database, also compute_extra/rules.h.
FAMILY = {0xee29a0b1:'fur',0x1d99a308:'grass',0x08d09057:'wetness',0x3cc5f11c:'wetness'}


def role_use(uses, key, write):
    return (('image',key),0,1,int(write)) in uses


def one_writer(state, span):
    jobs,missing = state.prior(*span)
    require(not missing and len(jobs)==1, 'partial or missing producer')
    return next(iter(jobs))


def check_pose(previous, epoch, shader, here):
    require(epoch[previous]==here-1 and shader.get(previous) in SKIN,
            f'wrong pose writer {previous} at interval {here}')


def check_order(times, stamp, submit):
    require(times[receipts.GRANT] <= times[r.RELEASE] <= times[r.ADD] <= submit[stamp],
            'camera submitted early')
    require(times[r.BEGIN] <= times[r.END] <= submit[stamp], 'unfinished recording')


def mask_chain(used, mask, targets, spots):
    target, depth, colour = targets
    require(all(targets) and len({*targets,*spots})==5 and len(spots)==2,'aliased mask targets')
    images = {(key[1],write) for key,_,_,write in used if key[0]=='image'}
    require(images=={(target,1),(depth,0),(depth,1),*((s,0) for s in spots)},'mask bindings')
    require(len(used)==7 and mask, 'missing private mask inputs')
    return target, colour


def last_reader(readers, lo, hi, start, stop):
    # Indices are in resolver Add order. CPU recording threads may run
    # backwards and two adjacent jobs may share one submission value.
    left=bisect_right(readers,start,key=lambda x:x[0])
    right=bisect_left(readers,stop,key=lambda x:x[0])
    return max((n for n,x,y in readers[left:right] if x<hi and y>lo),default=start)


def audit(raw, maps, completed, lane, manifest=None):
    uses = defaultdict(set)
    pose, masks, lanes = defaultdict(set), {}, set()
    scenes, native, kinds, tags, selected = {}, {}, {}, {}, {}
    admitted = {}
    stamp, epoch, submit = {}, {}, {}
    times = defaultdict(dict)
    counter, sources, delay, history = Counter(), Counter(), [], Counter()
    tick = last = 0
    for t,a,b,c,i,k,_,_ in r.EVENT.iter_unpack(raw):
        if k==r.ROUTE:
            raise ValueError('queue ownership outside scope')
        if k==r.FLIP:
            tick += 1
        if k in (r.SUBMIT,r.CHUNK):
            submit[a] = min(t,submit.get(a,t))
        if not i:
            continue
        if k==r.ENQ:
            kinds[i] = a&255
        elif k==r.ADD:
            require(i not in stamp and a>=last and a, 'invalid timeline')
            epoch[i],stamp[i],last = tick,a,a
        elif k==r.NATIVE:
            native[i] = a
        elif k==v.CHECKED and kinds.get(i)==v.DISPATCH and not (a>>25&1):
            tags[i] = c
        elif k==bb.CHOSEN:
            selected[i] = a
        elif k==receipts.ADMITTED:
            require(i not in admitted,'duplicate graph admission')
            admitted[i]=a
        elif k==LANE:
            require(i not in lanes, 'duplicated token')
            lanes.add(i)
        elif k==POSE:
            pose[i].add(v.decode(a,b,c,maps))
        elif k==TARGETS:
            require(i not in masks, 'duplicated mask')
            masks[i] = (a,b,c)
        elif k in (r.USE,bb.CHOSEN_USE,MASK_USE) and a:
            uses[i].add(v.decode(a,b,c,maps))
        if k in (r.ADD,r.BEGIN,r.END,r.RELEASE,receipts.GRANT):
            times[i][k] = t
    require(last and completed>=last, 'missing terminal timeline')
    require(masks and pose, 'incomplete camera or mask recording')
    require(not (set(masks)|set(pose)|lanes)-stamp.keys(), 'unjoined observations')
    require(lanes <= pose.keys() and bool(lanes)==lane, 'wrong lane')
    frontier, following = v.Frontier(),v.Frontier()
    # Find potential clobbers in reverse physical order, including aliases.
    future = {}
    ranges = {key for i in pose for key,_,_,w in uses[i] if not w and key[0]!='image'}
    ordered=list(stamp)
    rank={i:n for n,i in enumerate(ordered)}
    readers=defaultdict(list)
    for i in ordered:
        for key,x,y,w in uses[i]:
            if not w and key in ranges:
                readers[key].append((rank[i],x,y))
    for i in reversed(stamp):
        for key,x,y,w in pose.get(i,()):
            future[i,key,x,y] = following.prior(key,x,y)
        for key,x,y,w in uses[i]:
            if w and key in ranges:
                following.write(key,x,y,i)
    # The first interval is a prefix cut by arming. Its unobserved
    # writers can also supply the SECOND camera. Never infer them.
    first=min(epoch.values())
    pending = None
    spots = set()
    camera = None
    for i,value in stamp.items():
        here = epoch[i]
        u = uses[i]
        if native.get(i)==1:
            spot, = [key[1] for key,_,_,w in u if w and key[0]=='image']
            spots.add(spot)
        if native.get(i)==2:
            camera = i
            require(i in pose and pose[i] <= u, 'pose absent from camera accesses')
            if i in admitted:
                require(receipts.GRANT not in times[i],'duplicate camera publication')
                order={**times[i], receipts.GRANT: times[admitted[i]][receipts.GRANT]}
                counter['camera_graph']+=1
            else:
                order=times[i]
            check_order(order, value, submit)
            counter['camera'] += 1
            counter['isolated'] += i in lanes
            dt = (order[receipts.GRANT]-times[i][r.END])/1e6
            delay.append(dt)
            counter['recorded_before_grant'] += dt>0
            for key,x,y,w in u:
                if w or key[0]=='image':
                    continue
                prevs,gap = frontier.prior(key,x,y)
                if not any(epoch[j]<here for j in prevs):
                    continue
                require(not gap and len(prevs)==1, 'partial or mixed earlier producers')
                tag=tags.get(next(iter(prevs)))
                kind='pose' if tag in SKIN else FAMILY.get(tag,'unclassified')
                require((kind=='pose')==((key,x,y,w) in pose[i]), 'slot 88 and skin history disagree')
                history[kind]+=1
            for key,x,y,w in sorted(pose[i]):
                require(not w and key[0]!='image','invalid pose read')
                if here<=first+1 and not frontier.prior(key,x,y)[0]:
                    counter['imported_at_start'] += 1
                    continue
                prev = one_writer(frontier,(key,x,y))
                check_pose(prev,epoch,tags,here)
                sources['%08x'%tags[prev]] += 1
                nxt,missing = future[i,key,x,y]
                if nxt:
                    require(not missing and len(nxt)==1, 'partial overwrite')
                    later = next(iter(nxt))
                    require(epoch[later]==here+1 and tags.get(later) in SKIN, 'early or unexpected clobber')
                    require(stamp[prev]<value<stamp[later]<=completed, 'pose timeline')
                    counter['reused_next_interval'] += 1
                else:
                    require(here==max(epoch.values()), 'missing next overwrite')
                    later = None
                    counter['open_end'] += 1
                final=ordered[last_reader(readers[key],x,y,rank[i],rank.get(later,len(ordered)))]
                require(value<=stamp[final]<=completed,'incomplete pose use')
                counter['later_reader']+=final!=i
                counter['later_submission']+=stamp[final]>value
                counter['shared_clobber_submission']+=later is not None and stamp[final]==stamp[later]
                if manifest is not None:
                    print(json.dumps(dict(role='pose',storage=key,lo=x,hi=y,writer=prev,
                          camera=i,last_reader=final,through=stamp[final],overwrite=later,
                          last_sampled=completed)),file=manifest)
        if i in masks:
            require(camera and not pending, 'mask before camera or unconsumed mask')
            target,colour = mask_chain(u,i,masks[i],spots)
            for s in spots:
                require(native.get(one_writer(frontier,(('image',s),0,1)))==1,'stale shadow')
            require(role_use(uses[camera],masks[i][1],True),'wrong camera depth')
            pending = (i,target,colour,0)
            counter['masks'] += 1
            spots, camera = set(),None
        if selected.get(i) in DEFERRED:
            require(pending, 'lighting without mask')
            mask,target,colour,index = pending
            require(selected[i]==DEFERRED[index] and epoch[mask]==here,'wrong lighting sequence')
            require(all(role_use(u,colour,w) for w in (0,1)), 'partial colour lost')
            if index<2:
                require(role_use(u,target,0) and one_writer(frontier,(('image',target),0,1))==mask,
                        'mask replaced before light')
                counter['mask_reads'] += 1
            writer = one_writer(frontier,(('image',colour),0,1))
            if index==0:
                require(kinds[writer]==0 and epoch[writer]==here and writer not in native,
                        'wrong scene colour source')
                # S12 composite consumes the atmosphere image and writes
                # colour, surface 0, velocity, plus the depth attachment.
                inputs = [key for key,_,_,w in uses[writer] if not w and key[0]=='image']
                require(len(inputs)==1,'ambiguous sky input')
                sky = one_writer(frontier,(inputs[0],0,1))
                require(kinds[sky]==0 and epoch[sky]==here,'sky producer')
                scenes[mask] = (sky,writer)
            else:
                require(selected.get(writer)==DEFERRED[index-1], 'colour chain broken')
            if manifest is not None:
                print(json.dumps(dict(role='colour',mask=mask,sky=scenes[mask],colour=colour,
                                      stage=index,writer=writer,job=i,stamp=value)),file=manifest)
            counter['colour_links'] += 1
            pending = None if index==2 else (mask,target,colour,index+1)
        for key,x,y,w in u:
            if w and (key[0]=='image' or key in ranges):
                frontier.write(key,x,y,i)
    require(history['pose']==sum(sources.values()) and not history['unclassified'],
            'incomplete pose classification')
    require(not pending and counter['masks']==counter['camera']>=40 and
            counter['colour_links']==3*counter['masks'] and sources,'incomplete sample')
    return dict(counts=counter,pose_sources=sources,history=history,end_to_grant_ms=round(statistics.median(delay),4),
                grant_scope=('producer' if counter['camera_graph']==counter['camera'] else
                             'mixed' if counter['camera_graph'] else 'draw'),
                completed=completed,last=last)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('folder', type=Path)
    parser.add_argument('--lane', action='store_true')
    parser.add_argument('--manifest',type=Path)
    args = parser.parse_args()
    raw, maps = imp.load(args.folder)
    through = imp.report(args.folder,'after')['completed']
    if args.manifest:
        with args.manifest.open('x') as out:
            result = audit(raw,maps,through,args.lane,out)
    else:
        result = audit(raw,maps,through,args.lane)
    print(json.dumps(result,indent=2))
