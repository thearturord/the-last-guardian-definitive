// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstdint>
#include <initializer_list>
#include <vector>

namespace igpu {
// ee29a0b1 has a 64-thread workgroup. Before the tail threads exit, form
// the ordered list of force records with bit 8 of word 15 set. At the
// original loop merge, a clear bit forwards *all* accumulator phis unchanged.
// Preserve the record ordinal used by the math, the history and every store.
// Call only with a fixed or requested 64-lane subgroup.
inline bool CompactFeatherForces(std::vector<std::uint32_t>& code) {
    using U = std::uint32_t;
    if (code.size() != 144836/4) return false;
    std::uint64_t hash = 14695981039346656037ull;
    for (U w : code)
        for (int i=0; i<32; i+=8) hash = (hash ^ ((w >> i) & 255u)) * 1099511628211ull;
    if (hash != 0x8b0257408fbb32fdull) return false;

    // IDs below belong only to that exact SPIR-V, including its layout.
    constexpr U boolean=3, u32=10, mask=22, yes=24, zero=30, laneInput=48, ptr=55;
    constexpr U params=77, records=92, entry=96, body=151, tail=229, width=241;
    constexpr U stride=258, group=266, wave=271, limit=391, flagWord=635, bit=3548;
    constexpr U ordinal=3493, test=3503, step=3748;
    U next=code[3];
    const U array=next++, sharedArray=next++, sharedWord=next++, ids=next++, fence=next++, index=next++;
    std::vector<U> out(code.begin(),code.begin()+5);
    out.reserve(code.size()+360);
    auto emit=[&](U op, std::initializer_list<U> args) {
        out.push_back((U(args.size()+1)<<16) | op);
        out.insert(out.end(),args);
    };
    auto value=[&](U op,U type,auto... args) {
        const U id=next++;
        emit(op,{type,id,U(args)...});
        return id;
    };
    U fast{}, bound{}, join{}, phis{};
    for (std::size_t i=5; i<code.size();) {
        const U n=code[i]>>16, op=code[i]&65535;
        if (!n || i+n>code.size()) return false;
        if (op==54) { // before OpFunction
            emit(28,{array,u32,limit});
            emit(32,{sharedArray,4,array});
            emit(32,{sharedWord,4,u32});
            emit(43,{u32,fence,264}); // AcquireRelease | WorkgroupMemory
            emit(59,{sharedArray,ids,4});
        }
        if (op==247 && code[i+1]==tail) {
            const U lane=value(61,u32,laneInput);
            const U count=value(61,u32,value(65,ptr,params,zero,zero));
            const U alive=value(342,u32,wave,0,value(339,mask,wave,yes));
            const U full=value(170,boolean,alive,width);
            const U small=value(178,boolean,count,limit);
            const U valid=value(167,boolean,small,value(171,boolean,count,zero));
            const U length=value(68,u32,records,0);
            const U fits=value(174,boolean,length,value(132,u32,count,stride));
            fast=value(167,boolean,full,value(167,boolean,valid,fits));
            const U build=next++, ready=next++;
            emit(247,{ready,0});
            emit(250,{fast,build,ready});
            emit(248,{build});
            U base=zero, done{};
            for (U offset : {zero,width}) {
                const U item=value(128,u32,lane,offset);
                const U inRange=value(176,boolean,item,count);
                // Invalid lanes read record zero only when count is positive.
                const U at=value(169,u32,inRange,item,zero);
                const U flag=value(128,u32,value(132,u32,at,stride),flagWord);
                const U word=value(61,u32,value(65,ptr,records,zero,flag));
                const U set=value(171,boolean,value(199,u32,word,bit),zero);
                const U keep=value(167,boolean,inRange,set);
                const U ballot=value(339,mask,wave,keep);
                const U rank=value(342,u32,wave,2,ballot); // exclusive prefix
                const U slot=value(128,u32,base,rank);
                base=value(128,u32,base,value(342,u32,wave,0,ballot));
                const U put=next++;
                done=next++;
                emit(247,{done,0});
                emit(250,{keep,put,done});
                emit(248,{put});
                emit(62,{value(65,sharedWord,ids,slot),item});
                emit(249,{done});
                emit(248,{done});
            }
            emit(249,{ready});
            emit(248,{ready});
            bound=value(245,u32,base,done,count,entry);
            emit(224,{group,group,fence}); // unconditional workgroup barrier
        }
        const auto start=out.size();
        out.insert(out.end(),code.begin()+i,code.begin()+i+n);
        if (op==15) { // OpEntryPoint interface
            out[start]+=1u<<16;
            out.push_back(ids);
        } else if (op==245 && out[start+2]==ordinal) {
            out[start+2]=index;
        } else if (op==176 && out[start+2]==test) {
            out[start+3]=index;
            out[start+4]=bound;
        } else if (op==248 && out[start+1]==body) {
            // Outside the compact layout, walk the original records as before.
            const U read=next++;
            join=next++;
            emit(247,{join,0});
            emit(250,{fast,read,join});
            emit(248,{read});
            const U item=value(61,u32,value(65,sharedWord,ids,index));
            emit(249,{join});
            emit(248,{join});
            emit(245,{u32,ordinal,item,read,index,body});
        } else if (op==245 && out[start+2]>=3739 && out[start+2]<=3747) {
            if (n!=7 || out[start+6]!=body) return false;
            out[start+6]=join;
            ++phis;
        } else if (op==128 && out[start+2]==step) {
            out[start+3]=index;
        }
        i+=n;
    }
    if (!bound || !join || phis!=9) return false;
    out[3]=next;
    code.swap(out);
    return true;
}
} // namespace igpu
