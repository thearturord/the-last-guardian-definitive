# SPDX-License-Identifier: GPL-2.0-or-later
"""Check M5 joins independently from the solver. Work on one capture only."""
import argparse
from collections import Counter, defaultdict
import json
from pathlib import Path
import release_audit as r

(NEEDS, GRANT, CALLBACK, PACKET, UNIT, COMPLETE, TABLE, READ_UNIT,
 READ_TABLE, DROP_TABLE, DISPLAY, DECISION, RETURN_TABLE) = range(27,40)


ADMITTED = 57
PUBLISH, VERDICT, CLOSED, LEGACY, ACK, PIXELS, RING_COMPARE = range(64,71)


def audit(events, mode):
    consumer, kinds, seen_hold = {}, {}, set()
    counts, bad = Counter(), Counter()
    held, enq, grant, releases, timeline, end, packet = [], {}, {}, {}, {}, {}, {}
    deps, decisions, called, required = defaultdict(list), {}, {}, {}
    ticks, frames, seen, completed = {}, {}, set(), {}
    units, readers, tables, drops, returns = {}, {}, {}, set(), set()
    actual,expected=defaultdict(list),defaultdict(list)
    prior,previous={},{}
    native={}
    cut = -1
    seal_at={}
    covered={}
    pending_graphics=[]
    own={}
    waiting_ack=None
    offers=set()
    def check(ok, name):
        if not ok:
            bad[name] += 1
        return ok

    for _,a,b,c,i,k,w,_ in events:
        if k == r.ENQ and i:
            enq[i] = (a>>8 & 255, a>>16 & 255)
            kinds[i] = a&255
        elif k == r.HOLD and i in enq:
            held.append((i,cut))
            seen_hold.add(i)
            if enq[i][0]==0:
                pending_graphics.append(i)
        elif k==PUBLISH and c&1 and b:
            offers.add(a)
        elif k==VERDICT and b==0:
            check(a in offers and mode==2 and waiting_ack is None, 'missing_end_of_frame')
            cut+=1
            waiting_ack=(0,-a)
            decisions[waiting_ack]=cut
            seal_at[cut]=a
            for j in pending_graphics:
                check(j not in grant and j not in consumer,'duplicate_authority')
                own[j]=waiting_ack
            pending_graphics.clear()
            counts['renderer_decisions']+=1
        elif k==ADMITTED and i:
            check(mode==2 and i in seen_hold and i not in consumer and
                  enq.get(i)==(0,0) and kinds.get(i)==0 and b in (1,2) and c,
                  'consumer_shape')
            check(a in seen_hold and enq.get(a)==(0,0) and kinds.get(a)==1 and
                  a not in grant and i!=a, 'consumer_parent')
            consumer[i]=(a,b)
        elif k == r.REACH and a<=64:
            cut += 1
        elif k == DECISION:
            check(c == mode, 'wrong_mode')
            check((a,b) not in decisions, 'duplicate_publication')
            decisions[a,b] = cut
            if a==0:
                pending_graphics.clear()
                if waiting_ack:
                    covered[waiting_ack]=(a,b)
                    waiting_ack=None
        elif k == GRANT and i in enq:
            check(not c, 'emergency')
            check(i not in grant and i not in own and decisions.get((a,b)) == cut and enq[i][0] == a, 'grant')
            grant[i] = (a,b)
        elif k == NEEDS and i:
            deps[i].append(a)
        elif k == r.RELEASE and i in enq:
            check(i not in releases,'duplicate_release')
            releases[i] = cut
            actual[cut].append(i)
        elif k == r.ADD and i in enq:
            timeline[i] = a
            end[a] = i
        elif k == r.NATIVE and i:
            native[i]=a
        elif k == PACKET:
            check(i not in packet and b in (1,2), 'native_boundary')
            packet[i] = (a,b)
        elif k == CALLBACK:
            check((a,b) not in called, 'duplicate_callback')
            called[a,b] = (cut,c)
        elif k == UNIT and i:
            check(a not in units, 'duplicate_unit')
            units[a] = i
        elif k == COMPLETE:
            seen.add(a)
            if i:
                completed[i] = a
        elif k == TABLE:
            check((a,b) not in tables, 'duplicate_table')
            tables[a,b] = (i,c)
        elif k == READ_UNIT:
            readers[w] = (units.get(a),b)
            if a in units:
                check(units[a] in completed, 'reader_before_gpu')
                counts['waited_units'] += 1
        elif k in (READ_TABLE,RETURN_TABLE):
            if (a,b) not in tables:
                counts['outside_table'] += 1
                continue
            check((a,b) not in drops, 'retired_table_read')
            check(tables[a,b][0]==i and i!=0, 'wrong_table')
            if k == RETURN_TABLE:
                check(c==0,'bad_index')
                returns.add((a,b))
                continue
            if c:
                unit,latest = readers.get(w,(None,0))
                check(unit==i and latest==a and i in completed, 'stale_table')
                counts['family_'+str(b)] += 1
                counts['lookups'] += c
        elif k == DROP_TABLE:
            check((a,b) not in drops, 'duplicate_drop')
            drops.add((a,b))
            if (a,b) in returns:
                counts['retired_after_read'] += 1
        elif k == DISPLAY:
            if c==1:
                check(a not in ticks and b not in frames, 'reuse_before_fence')
                frames[b] = a
                ticks[a] = {1}
                counts['prepared'] += 1
            elif a in ticks:
                t = ticks[a]
                check(c not in t, 'duplicate_display_step')
                if c!=2:
                    check(frames.get(b)==a, 'changed_frame')
                if c==2:
                    counts['sampled'] += 1
                elif c==3:
                    counts['sent'] += 1
                elif c==4:
                    check(3 in t,'present_before_send')
                    counts['present_ok'] += 1
                elif c==5:
                    check(4 in t, 'early_fence')
                    frames.pop(b,None)
                    counts['fenced'] += 1
                else:
                    bad['skipped_or_failed'] += 1
                t.add(c)

    # Independent prediction. Each grant admits work to the graph, never
    # directly to the GPU. The later of (queue tail, all named signal
    # predecessors, own publication) is its exact release point.
    prefix, ready = {}, {}
    for i,created in held:
        q,m = enq[i]
        # At Hold, suppose the tagged job alone had immutable inputs.
        # Would the previous untagged job still block it? Repeat this
        # counterfactual at every native job, resetting at each actual
        # publication. An untagged job need not be a game draw.
        if i in native:
            counts['tagged'] += 1
            if q in prior and prior[q]>created:
                counts['behind_untagged'] += 1
                counts['still_unpublished'] += decisions.get(grant.get(previous[q]),cut+1)>created
        pub = own.get(i,grant.get(i))
        if i in consumer:
            parent,tag=consumer[i]
            check(pub is None, 'duplicate_authority')
            if i in releases:
                check(native.get(i)==tag and parent in ready and parent in grant and
                      ready[parent]>created and ready[parent]<=prefix.get(q,-1),
                      'consumer_without_producer')
                counts['consumer_'+str(tag)]+=1
            # This publication is only used to check the callback. Predict
            # consumer eligibility below solely from the preceding prefix.
            pub=grant.get(parent)
        if pub is None:
            if i in releases:
                bad['unpublished'] += 1
            counts['not_published_in_trace'] += 1
            prefix[q] = cut+1
            ready[i] = cut+1
            continue
        at = decisions.get(pub,-1)
        check(at>created, 'grant_before_hold')
        when = prefix.get(q,-1) if i in consumer else max(at,prefix.get(q,-1))
        if m==r.WAIT:
            check(bool(deps[i]), 'no_signal')
            for producer in deps[i]:
                if producer not in ready:
                    if created>=0:
                        bad['missing_producer'] += 1
                    continue
                check(enq[producer][1]==r.SIGNAL and ready[producer]>created, 'invalid_signal')
                when = max(when,ready[producer])
                counts['signal_edges'] += 1
        ready[i]=prefix[q]=when
        if not m and i not in native:
            prior[q],previous[q]=when,i
        # A seal consumes no callbacks. Even an already published compute
        # queue unblocked by a graphics signal waits for the next real cut.
        if when in seal_at:
            when+=1
        latest,stamp = required.get(covered.get(pub,pub),(-1,0))
        required[covered.get(pub,pub)] = (max(when,latest),max(stamp,timeline.get(i,0)))
        when=ready[i]
        if not m and when<cut:
            expected[when].append(i)
        if not m and created>=0 and when<cut:
            check(releases.get(i)==when,'wrong_release')
            check(bool(timeline.get(i)), 'missing_submission')
            counts['predicted'] += 1
            counts['delayed'] += when>at
    for index in range(cut):
        check(actual[index]==expected[index],'wrong_order')
    for pub,(when,stamp) in required.items():
        if when>=cut:
            continue
        if check(pub in called,'no_callback'):
            fired,value=called[pub]
            check(fired==when and value>=stamp,'wrong_callback')
            counts['callbacks'] += 1
            counts['delayed_callbacks'] += when>decisions[pub]
            counts['timeline_wait_seen'] += value in seen
    for i,(value,tag) in packet.items():
        check(mode==2 and native.get(i)==tag,'not_native')
        check(end.get(value)==i and timeline.get(i)==value, 'packet_end')
    counts['packets']=len(packet)
    counts['matched_submissions']=len(set(timeline.values()) & seen)
    counts['complete_displays']=sum({1,2,3,4,5}==t for t in ticks.values())
    counts['tables']=len(tables)
    counts['completed_query_units']=len(completed)
    return dict(counts=counts,errors=bad)


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('capture',type=Path)
    parser.add_argument('--mode',choices=('check','1'),required=True)
    opt=parser.parse_args()
    mode={'check':1,'1':2}[opt.mode]
    data=opt.capture.read_bytes()
    result=audit(r.EVENT.iter_unpack(data),mode)
    for k in ('signal_edges','predicted','delayed','callbacks','delayed_callbacks',
              'waited_units','lookups','retired_after_read','complete_displays'):
        if not result['counts'][k]:
            result['errors']['no_'+k]+=1
    if bool(result['counts']['packets']) != (mode==2):
        result['errors']['packet_mode']+=1
    print(json.dumps(result,sort_keys=True))
    return int(bool(result['errors']))

if __name__=='__main__':
    raise SystemExit(main())
