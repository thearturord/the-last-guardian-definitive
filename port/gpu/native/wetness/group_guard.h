// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstdint>
#include <initializer_list>
#include <vector>

namespace Core::WetRule {
// The two supported translations read the same force flags (SSBO 2, record
// stride 16 words, flags word 15). All 256 lanes reach the loop header, even
// at the tail. Vote once per workgroup on the GPU's own data. Keep the loop
// and its final writes intact, selecting a trip count of zero only when every
// iteration would take the inactive branch. Unknown translations stay intact.
inline bool GuardLoop(std::vector<std::uint32_t>& code, bool defer_positions = false) {
    using U = std::uint32_t;
    const bool paint = code.size() == 11752 / 4;
    if (!paint && code.size() != 8196 / 4) return false;
    std::uint64_t hash = 14695981039346656037ull;
    for (U w : code)
        for (int i=0; i<32; i+=8) hash = (hash ^ ((w >> i) & 255u)) * 1099511628211ull;
    if (hash != (paint ? 0x219c4c0e49cae7d5ull : 0x9f05beb26b4d27e5ull)) return false;

    const U lane = paint ? 110 : 96, count = paint ? 165 : 153;
    const U entry = paint ? 81 : 77, condition = paint ? 207 : 193;
    constexpr U ui=10, boolean=3, zero=30, one=29;
    U next = code[3];
    std::vector<U> out(code.begin(),code.begin()+5);
    auto emit = [&](U op, std::initializer_list<U> args) {
        out.push_back(U(args.size()+1) << 16 | op);
        out.insert(out.end(),args);
    };
    auto binary = [&](U op, U type, U a, U b) {
        const U dst=next++;
        emit(op,{type,dst,a,b});
        return dst;
    };
    const U ptr=next++, shared=next++, team=next++, fence=next++, limit=next++, stride=next++, flags=next++;
    const U merge=next++, trips=next++;
    // With no acting force, the loop cannot use a transformed position.
    // Move the position loads and transform behind the vote. The count
    // load stays before the vote. Both paths retain the final clamp/store.
    const U first_position = paint ? 117 : 103;
    const U first_coord = paint ? 192 : 180;
    const U compute = next, joined = next+1, coords = next+2;
    if (defer_positions) next += 5;
    unsigned coord_reads = 0, count_ops = 0;
    std::vector<U> transform;
    unsigned entries=0, functions=0, guards=0, incoming=0, tests=0;
    for (std::size_t i=5; i<code.size();) {
        const U n=code[i]>>16, op=code[i]&65535;
        if (!n || i+n>code.size()) return false;
        if (op==15) { // OpEntryPoint, include the new workgroup variable
            ++entries;
            out.push_back(code[i]+65536);
            out.insert(out.end(),code.begin()+i+1,code.begin()+i+n);
            out.push_back(shared);
            i+=n;
            continue;
        }
        if (op==54) { // before OpFunction
            ++functions;
            emit(32,{ptr,4,ui});
            emit(43,{ui,team,2}); emit(43,{ui,fence,264}); // AcquireRelease | WorkgroupMemory
            emit(43,{ui,limit,128}); emit(43,{ui,stride,16}); emit(43,{ui,flags,15});
            emit(59,{ptr,shared,4});
        }
        if (defer_positions && op==196 && n==5 && code[i+2]==first_position) {
            // The input translations are pinned above. Save the straight-line
            // preamble except for the two instructions loading the force count.
            for (; i<code.size();) {
                const U len=code[i]>>16, kind=code[i]&65535;
                if (!len || i+len>code.size()) return false;
                if (kind==249) break;
                const bool keep=(kind==65 && len==6 && code[i+2]==count-1) ||
                                (kind==61 && len==4 && code[i+2]==count);
                if (keep) ++count_ops;
                auto& dest=keep ? out : transform;
                dest.insert(dest.end(),code.begin()+i,code.begin()+i+len);
                i+=len;
            }
            continue;
        }
        if (op==249 && n==2 && code[i+1]==entry+1) {
            ++guards;
            const U init=next++, ready=next++, vote=next++;
            const U leader=binary(170,boolean,lane,zero);
            emit(247,{ready,0}); emit(250,{leader,init,ready});
            emit(248,{init}); emit(62,{shared,zero}); emit(249,{ready});
            emit(248,{ready}); emit(224,{team,team,fence});
            const U valid=binary(176,boolean,lane,count), bounded=binary(176,boolean,lane,limit);
            const U reads=binary(167,boolean,valid,bounded);
            emit(247,{merge,0}); emit(250,{reads,vote,merge});
            emit(248,{vote});
            const U at=binary(128,ui,binary(132,ui,lane,stride),flags);
            const U address=next++, bits=next++;
            emit(65,{54,address,57,zero,at}); emit(61,{ui,bits,address});
            const U a=binary(199,ui,bits,paint?222u:205u), b=binary(199,ui,bits,paint?224u:207u);
            const U hasA=binary(171,boolean,a,zero), hasB=binary(171,boolean,b,zero);
            const U acts=binary(167,boolean,hasA,hasB), yes=next++, done=next++;
            emit(247,{done,0}); emit(250,{acts,yes,done});
            emit(248,{yes});
            emit(241,{ui,next++,shared,team,zero,one}); // OpAtomicOr, relaxed
            emit(249,{done}); emit(248,{done});
            emit(249,{merge}); emit(248,{merge}); emit(224,{team,team,fence});
            const U active=next++;
            emit(61,{ui,active,shared});
            const U any=binary(171,boolean,active,zero), unknown=binary(172,boolean,count,limit);
            const U run=binary(166,boolean,any,unknown);
            emit(169,{ui,trips,run,count,zero});
            if (defer_positions) {
                if (transform.empty() || count_ops!=2) return false;
                emit(247,{joined,2}); // DontFlatten
                emit(250,{run,compute,joined});
                emit(248,{compute});
                out.insert(out.end(),transform.begin(),transform.end());
                emit(249,{joined});
                emit(248,{joined});
                // Phi values for x,y,z. The zero side skips the loop entirely.
                constexpr U f32=8, fzero=32;
                for (U j=0;j<3;++j) emit(245,{f32,coords+j,first_coord+3*j,compute,fzero,merge});
            }
        }
        out.insert(out.end(),code.begin()+i,code.begin()+i+n);
        if (op==245 && n==7 && code[i+4]==entry) {
            out[out.size()-3]=defer_positions ? joined : merge;
            ++incoming;
        }
        if (defer_positions && op==131 && n==5) { // OpFSub using a transformed component
            for (U j=0;j<3;++j) if (code[i+3]==first_coord+3*j) {
                out[out.size()-2]=coords+j;
                coord_reads |= 1u << j;
            }
        }
        if (op==176 && n==5 && code[i+2]==condition && code[i+4]==count) {
            out.back()=trips;
            ++tests;
        }
        i+=n;
    }
    if (defer_positions && coord_reads!=7) return false;
    if (entries!=1 || functions!=1 || guards!=1 || tests!=1 || incoming!=(paint?5u:3u)) return false;
    out[3]=next;
    code.swap(out);
    return true;
}
} // namespace Core::WetRule
