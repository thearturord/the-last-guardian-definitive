# SPDX-License-Identifier: GPL-2.0-or-later
"""Conditional dispatch declarations and unqueued CPU publications.

Only preparation events enter the prediction. Selected paths, recorded uses,
payload tags and the timeline are evidence for the independent checks below.
"""
from collections import Counter, defaultdict
import json
import release_audit as r

BASE, EXTRA, CONTRACT, CHOSEN_USE, CHOSEN = range(42,47)
SOURCE, FROZEN, INLINE, STREAM, CANDIDATE = range(47,52)
PREPARED_USE, PREPARED = 40,41
COMBINE=0x252f2091
LIGHTS={0x9c667237,0xd3bcee20,0x63375a84,0xc7bc26c4,0xf3d1253d,0x775d0654}
UPLOAD=10
SIZES={448,1920}
PREFIX_SIZES={6400,65536,491520}
EARLY=(r.ENQ,r.HOLD,PREPARED_USE,PREPARED,BASE,EXTRA,CONTRACT,SOURCE,FROZEN)


def recipes(directory):
    """Cave-specific independent binding lengths from the game's published
    shader captures. Keep multiplicity for repeated descriptors. These are
    shape checks, never handle identities or hints to the predictor.
    """
    refs={}
    for dataset,required,n in [('light11',LIGHTS,12),('m4ref1',{COMBINE},6)]:
        frames=defaultdict(set)
        with (directory/dataset/'dispatches.jsonl').open() as f:
            for d in map(json.loads,f):
                h=int(d['program'],16)
                if h not in required or not d.get('whole'):
                    continue
                section=d['whole']
                if section.get('missing') or section['frame'] in frames[h]:
                    raise ValueError('bad reference dispatch')
                frames[h].add(section['frame'])
                spans=[(int(w),size) for _,size,w,_ in d['bindings']]
                if section['indirect']:
                    spans.append((0,12))
                if h==COMBINE:
                    # No device tables. One input and one distinct output.
                    spans.extend((int(x['written']),0) for x in section['images'])
                elif h==0xd3bcee20:
                    spans.append((0,24))  # arguments read and updated
                elif h==0x63375a84:
                    # Copy the four tables used by the list builder.
                    spans.extend((w,spans[i][1]) for i in (2,4,5,7) for w in (0,1))
                if h in (0xc7bc26c4,0xf3d1253d,0x775d0654):
                    spans.append((0,0))  # preserve scene colour
                if h==0xc7bc26c4:
                    # CPU snapshots and four device copies at stage 0.
                    spans.extend([(1,688),(1,192)])
                    spans.extend((w,size) for size in (94208,32768,16384,16384) for w in (0,1))
                result=Counter(spans)
                if refs.setdefault(h,result)!=result:
                    raise ValueError('varying reference layout')
        if any(len(frames[h])!=n for h in required):
            raise ValueError('incomplete reference')
    return refs


def shape(layout):
    return Counter((w,0 if key[0]=='image' else b-a) for key,a,b,w in layout)


def prepared(events):
    """Expand only a complete composite. Keep both possible paths.
    The ordinary job itself must have stayed opaque to legacy pre-recording.
    """
    base,extra=Counter(),Counter()
    contracts={}
    enq={}
    issued=set()
    sources=set()
    for row in events:
        t,a,b,c,i,k,w,p=row
        if not i or k not in EARLY:
            continue
        if k==r.ENQ:
            enq[i]=a
        if k==SOURCE:
            if i in sources or not a or not b or c not in (0,1) or enq.get(i,0)&0xffffff != (255<<8|UPLOAD):
                raise ValueError('invalid CPU source')
            sources.add(i)
            continue
        if k==FROZEN:
            if i not in sources or not a or b not in SIZES|PREFIX_SIZES:
                raise ValueError('invalid snapshot')
            sources.remove(i)
            yield row
            continue
        if k in (BASE,EXTRA,CONTRACT):
            if i not in enq or i in contracts or i in issued or enq[i]&255!=1:
                raise ValueError('unordered composite')
            if k!=CONTRACT:
                (base if k==BASE else extra)[i]+=1
                yield t,a,b,c,i,PREPARED_USE,w,p
                continue
            if (a not in LIGHTS|{COMBINE} or not b or b!=base[i] or
                    c!=extra[i] or (a==COMBINE and c)):
                raise ValueError('invalid composite')
            contracts[i]=b+c
            continue
        if k==PREPARED:
            issued.add(i)
            if i in contracts:
                if a or b or c:
                    raise ValueError('unexpected unconditional publication')
                yield t,0,contracts[i],1,i,k,w,p
                continue
        yield row


def verify(raw,maps,observed,programs,values,positions,prepared_source,edges,decode,reference=None):
    """Check branch choice separately from the conservative early union.
    Never infer a CPU producer from a shader label or size.
    """
    ends,started,added,origin,frozen,inline,contracts,chosen={},{},{},{},{},{},{},{}
    kinds,thread_tag,inherited={},{},set()
    selected,extra,base=defaultdict(list),defaultdict(list),defaultdict(list)
    streams,regular=defaultdict(set),defaultdict(set)
    stats,counts,paths,fail,candidates=Counter(),Counter(),Counter(),Counter(),Counter()
    per_program=defaultdict(Counter)
    samples=[]
    def error(job,why):
        fail[why]+=1
        if len(samples)<10:
            samples.append([job,why])
    for n,(_,a,b,c,i,k,thread,_) in enumerate(r.EVENT.iter_unpack(raw)):
        if k==CANDIDATE:
            candidates[f'kind={b} flags={c}']+=1
        if not i:
            continue
        if k==r.ENQ:
            kinds[i]=a&255
        elif k==25 and not (a>>25&1): # Checked, excluding command buffer resets
            previous=thread_tag.get(thread)
            if (kinds.get(i)==4 and previous and previous[0]==1 and
                    previous[1]==c and (a>>16&255)==7):
                inherited.add((i,c))
            thread_tag[thread]=(kinds.get(i),c)
        elif k==r.ADD:
            added[i]=n
        elif k==r.BEGIN:
            started[i]=n
        elif k==r.END:
            ends[i]=n
        elif k==r.USE and a and i in contracts:
            regular[i].add(decode(a,b,c,maps))
        elif k==STREAM:
            streams[i,a].add((b,c))
        elif k in (SOURCE,FROZEN,INLINE,CONTRACT,CHOSEN):
            table={SOURCE:origin,FROZEN:frozen,INLINE:inline,CONTRACT:contracts,CHOSEN:chosen}[k]
            if i in table:
                error(i,'repeated_marker')
            table[i]=(n,a,b,c)
        elif k in (BASE,EXTRA,CHOSEN_USE):
            table={BASE:base,EXTRA:extra,CHOSEN_USE:selected}[k]
            table[i].append((n,decode(a,b,c,maps)))
    for i in values:
        hashes=programs.get(i,set())
        if i not in contracts:
            # Checked carries a thread-local hazard tag. A later Work::Other
            # copy can inherit the preceding dispatch's shader. It remains
            # in the all-writer audit, outside the dispatch contract.
            tagged=hashes & (LIGHTS|{COMBINE}) if i in positions else set()
            if tagged and all((i,h) in inherited for h in tagged):
                stats['other_with_shader_tag']+=1
            if i in chosen or i in selected or any((i,h) not in inherited for h in tagged):
                error(i,'missing_program_contract')
            continue
        when,h,b,c=contracts[i]
        counts[f'{h:08x}']+=1
        if hashes!={h} or not when<positions.get(i,-1)<added[i]:
            error(i,'wrong_program_or_order')
        if i not in chosen:
            error(i,'unconfirmed_branch')
            continue
        decision,recorded,path,size=chosen[i]
        if (recorded!=h or (path!=3 if h==COMBINE else path not in (0,1,2))
                or not started.get(i,decision)<decision<ends.get(i,decision)):
            error(i,'branch_changed')
            continue
        choice=('fallback','native','comparison','plain_combine')[path]
        paths[choice]+=1
        per_program[f'{h:08x}'][choice]+=1
        requested=Counter(x for _,x in extra[i])
        actual=Counter(x for _,x in selected[i])
        if (len(selected[i])!=size or any(not started[i]<p<decision for p,_ in selected[i])
                or (path in (1,2) and (actual!=requested or not size))
                or (path in (0,3) and size)):
            error(i,'wrong_extra_uses')
        if set(x for _,x in base[i])!=regular[i]:
            error(i,'ordinary_uses_changed')
        if len(base[i])!=b or len(extra[i])!=c:
            error(i,'wrong_contract_length')
        if reference is not None and (path or requested):
            expected=reference[h].copy()
            if path==2:
                expected.update([(1,0),(0,0),(1,320*180*4*2)])
            layout=[x for _,x in (base[i] if h==COMBINE else selected[i] if path else extra[i])]
            if shape(layout)!=expected:
                error(i,'reference_layout')
            if h==COMBINE and len({x[0] for x in layout})!=2:
                error(i,'combine_alias')
            if h in (0xc7bc26c4,0xf3d1253d,0x775d0654):
                colour={key for key,_,_,w in regular[i] if key[0]=='image' and w}
                if len(colour)!=1 or not any(key in colour and not w for key,_,_,w in layout):
                    error(i,'missing_scene_colour')
            stats['reference_checked']+=1
        stats['possible_uses']+=c
        stats['selected_uses']+=size
    for h in LIGHTS|{COMBINE}:
        if not counts[f'{h:08x}']:
            error(0,f'absent_{h:08x}')
    for i in (frozen.keys()|inline.keys()) & values.keys():
        if i not in origin or i not in frozen or i not in inline:
            error(i,'missing_snapshot')
            continue
        pub,handle,size,tag=frozen[i]
        rec,*payload=inline[i]
        if not origin[i][0]<pub<added[i]<started.get(i,rec)<rec<ends.get(i,rec):
            error(i,'upload_order')
        if payload!=[handle,size,tag]:
            error(i,'changed_snapshot')
        if observed.uses.get(i,set())!={(('buffer',handle),0,size,1)}:
            error(i,'upload_reads_borrowed_storage')
        stats['snapshots']+=1
    owners,identities=defaultdict(set),defaultdict(set)
    owner_by_job=defaultdict(list)
    upload_ids=prepared_source.uploads
    unique=defaultdict(set)
    for i,parents in edges.items():
        if i not in positions:
            error(i,'missing_consumer')
            continue
        reads=Counter()
        for j in parents:
            if j not in frozen:
                continue
            pub,handle,size,_=frozen[j]
            if size in SIZES:
                reads[size]+=1
            if j not in origin or pub>=positions[i] or j not in upload_ids:
                error(i,'late_snapshot')
                continue
            if values[j]>values[i]:
                error(i,'future_upload')
            if size in PREFIX_SIZES:
                stats['prefix_pairs']+=1
                continue
            stats['frozen_pairs']+=1
            stats['recorded_later']+=ends.get(j,0)>positions[i]
            unique[size].add(j)
            identities[size].add((origin[j][1],origin[j][2],handle))
            owner_by_job[j].append(observed.draws[i])
            if observed.draws[i]==1:
                found=streams[i,handle]
                if len(found)!=1 or next(iter(found))[0]!=origin[j][1]:
                    error(i,'unmatched_stream')
                    continue
                owner=next(iter(found))[1]
                # A draw set can have multiple instances of one packed
                # mesh. Its upload key is the source and backing, not the
                # first object. 0 means no packed binding was observed.
                if not owner:
                    error(i,'unresolved_packed_owner')
                elif owner==0xffffffff:
                    stats['shared_packed_streams']+=1
                else:
                    owners[size].add(owner)
        if reads!=Counter({448:1,1920:1}):
            error(i,'shared_uploads_missing')
    stats['complete_upload_groups']=sum(sorted(x)==[1,1,2] for x in owner_by_job.values())
    if not stats['complete_upload_groups']:
        error(0,'no_two_light_camera_group')
    if not edges:
        error(0,'no_consumers')
    return dict(programs=counts,paths=paths,branch_counts=dict(per_program),stats=stats,candidates=candidates,
                distinct_storage={k:len(v) for k,v in identities.items()},
                packed_instances={k:sorted(v) for k,v in owners.items()},
                unique_uploads={k:len(v) for k,v in unique.items()},
                errors=fail,examples=samples)
