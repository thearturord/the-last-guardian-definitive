// SPDX-License-Identifier: GPL-2.0-or-later
// Lightweight particle evidence. The GPU samples and CPU lists are separate
// observations. A memory sweep is not synchronous with any one dispatch.
#include "sweep.h"
#include "selectors.h"
#include <iostream>

namespace {
using namespace frame_passes;
using dataset::Set;

void check(const char* path) {
    Set set;
    if(auto error=set.Open(path);!error.empty())throw std::runtime_error(error);
    std::map<u64,std::vector<u64>> layouts;
    unsigned direct=0,large=0;
    for(const auto& d:set.whole) {
        const u64 program=std::stoull(d.program,nullptr,16);
        if(!IsParticle(program))continue;
        if(d.whole.at("indirect") || d.bindings.at(0).written)throw std::runtime_error("unexpected particle inputs");
        auto constants=set.Bytes(d.bindings[0].piece);
        std::vector<u64> sizes;
        for(auto& b:d.bindings)sizes.push_back(b.bytes);
        auto batch=ParticleBatch::Read(constants);
        auto plan=m4_test::selectWork(program,sizes,{},batch);
        if(!plan || constants.size()!=sizes[0] || plan->groups!=d.groups)throw std::runtime_error("recorded particle grid");
        for(unsigned i=0;i<d.bindings.size();++i)
            if(plan->WritesBuffer(i)!=d.bindings[i].written)throw std::runtime_error("particle access");
        if(!layouts.emplace(program,sizes).second && layouts.at(program)!=sizes)throw std::runtime_error("layout changed");
        // Change just the batch count, leaving the adjacent alive count,
        // starting record and allocations intact. A one-group stub must fail.
        const u32 changed=d.groups[0]==1 ? 65 : 1;
        std::memcpy(constants.data()+416,&changed,4);
        const auto control=m4_test::selectWork(program,sizes,{},ParticleBatch::Read(constants));
        if(!control || control->groups==plan->groups)throw std::runtime_error("constant change missed");
        ++direct;
        large+=d.groups[0]>1;
    }
    if(layouts.size()!=4)throw std::runtime_error("need all four SimParticle variants");
    // Both rotating holders in the base snapshot. TricoParticle_Prepare
    // switches between them. Compare against RenderScene 01c60b97..01c60baf
    // on those CPU inputs, never against a dispatch from a different instant.
    m4_test::SweepReader mem(set);
    const u64 holders=set.about.at("image_base").get<u64>()+0x069aeb00-0x01000000;
    constexpr u64 shader[]{0x82c47ba4,0x7a83ef95,0x1171c360,0xa4f2ed2d}; // shader-cache keys 08..0b
    unsigned skipped=0,other=0,checked=0,multi=0,maxCount=0;
    for(unsigned k=0;k<2;++k) {
        const auto holder=mem.read<u64>(holders+8*k),list=mem.read<u64>(holder);
        const auto length=mem.read<u32>(holder+8);
        if(length>20480)throw std::runtime_error("implausible particle list");
        for(unsigned i=0;i<length;++i) {
            const auto entry=list+24*i;
            const auto count=mem.read<u32>(entry+8),first=mem.read<u32>(entry+12);
            if(count==0 || count==~0u){++skipped;continue;}
            const auto emitter=mem.read<u64>(mem.read<u64>(entry)+0x5b0);
            const auto flags=mem.read<u32>(emitter+8);
            if(flags<8 || flags>11){++other;continue;}
            const auto id=shader[flags-8];
            const auto plan=m4_test::selectWork(id,layouts.at(id),{},{count,first});
            if(!plan || plan->groups!=std::array<u32,3>{(count+63u)>>6,1,1})
                throw std::runtime_error("particle list grid");
            ++checked;
            multi+=count>64;
            maxCount=std::max(maxCount,count);
        }
    }
    std::cout<<path<<" GPU samples "<<direct<<" (multi "<<large<<"), count controls "<<direct
             <<", CPU entries "<<checked<<" (multi "<<multi<<", max count "<<maxCount
             <<"), skipped "<<skipped<<", unsupported flags "<<other<<std::endl;
    if(!multi)throw std::runtime_error("missing multi-group coverage from CPU lists");
}
}
int main(int argc,char** argv) try {
    if(argc<2)throw std::runtime_error("expected M4 recordings");
    m4_test::LoadSelectors();
    for(int i=1;i<argc;++i)check(argv[i]);
    std::cout<<"PASS particle grids and controls\n";
} catch(const std::exception& e) {
    std::cerr<<"FAIL "<<e.what()<<'\n';
    return 1;
}
