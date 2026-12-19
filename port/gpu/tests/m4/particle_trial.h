// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "frame_passes/particles.h"
#include "selectors.h"
#include "scene_replay/dispatch.h"
#include <bit>
#include <iostream>

namespace m4_test {
// Exercise the largest batch seen in the CPU sweeps. This is a synthetic
// workload, separate from comparisons to the game's actual GPU dispatches.
inline void ParticleTrial(const dataset::Set& set,dataset::Again& again,
        const dataset::Dispatch& recorded,frame_passes::u64 hash,
        std::span<const frame_passes::u64> sizes,frame_passes::u32 mask) {
    using namespace frame_passes;
    // Only the audited m4live2 modules. Each indexes the input record by
    // first+lane and uses its word 6 for the output position. No atomics.
    const std::map<u64,std::string> modules{
        {0x1171c360,"81fc587323a1b84fcc83ef85d017a9bf"},
        {0x7a83ef95,"ba60fbbae7b719b6725cae6d42c6946d"},
        {0xa4f2ed2d,"220bc6ec83c77287cbc71c98c582b04e"},
        {0x82c47ba4,"03b3936f60645f02ec052ab2f4d7d0fd"}};
    if(recorded.whole.at("module")!=modules.at(hash))
        throw std::runtime_error("particle trial needs the audited module");
    dataset::Change inputs;
    auto& constants=inputs.buffers[0]=set.Bytes(recorded.bindings.at(0).piece);
    auto& pool=inputs.buffers[1]=set.Bytes(recorded.bindings.at(1).piece);
    auto batch=ParticleBatch::Read(constants);
    constexpr u32 first=1,count=300,stride=240;
    if(!batch.count || pool.size()!=sizes[1] || !Particles(hash,sizes,constants,mask))
        throw std::runtime_error("invalid particle trial fixture");
    // Slot zero is a sentinel in the wait tracker. Use a live record.
    while(batch.count) {
        u32 slot{};
        std::memcpy(&slot,pool.data()+stride*batch.first+24,4);
        if(slot)break;
        ++batch.first;
        --batch.count;
    }
    if(!batch.count)throw std::runtime_error("particle trial lacks an active slot");
    std::array<std::uint8_t,stride> sample{};
    std::memcpy(sample.data(),pool.data()+stride*batch.first,stride);
    // Keep every original field except the slot. Include padding lanes.
    for(u32 slot=first;slot<first+320;++slot) {
        std::memcpy(sample.data()+24,&slot,4);
        std::memcpy(pool.data()+stride*slot,sample.data(),stride);
    }
    auto range=[&](u32 start,u32 n){
        std::memcpy(constants.data()+416,&n,4);
        std::memcpy(constants.data()+424,&start,4);
    };
    auto run=[&](const dataset::Dispatch& d){
        auto out=again.Run(d,inputs);
        if(!out.refused.empty() || !out.bytes_changed || out.wrote.size()!=std::size_t(std::popcount(mask)))
            throw std::runtime_error("particle trial empty or refused "+recorded.program+" "+out.refused);
        return std::move(out.wrote);
    };
    // Each run starts with exactly the same private copy of each output.
    // Union the disjoint changes from six single-group calls. The cuts at
    // 50, 100, ... deliberately do not follow the native group boundary.
    decltype(dataset::Again::Outcome::wrote) before;
    for(unsigned i=0;i<sizes.size();++i) if(mask&(1u<<i)) {
        before[i]=set.Bytes(dataset::Set::Of(recorded.whole.at("written_before").at(i)));
        if(before[i].size()!=sizes[i])throw std::runtime_error("particle trial short baseline");
    }
    auto expected=before;
    auto single=recorded;
    single.groups={1,1,1};
    for(u32 pos=0;pos<count;pos+=50) {
        range(first+pos,50);
        for(const auto& [i,bytes]:run(single)) {
            const auto& base=before.at(i);
            auto& target=expected.at(i);
            if(bytes.size()!=base.size())throw std::runtime_error("particle trial extent");
            for(std::size_t k=0;k<bytes.size();++k) if(bytes[k]!=base[k]) {
                if(target[k]!=base[k])throw std::runtime_error("particle trial overlapping writes");
                target[k]=bytes[k];
            }
        }
    }
    range(first,count);
    auto command=Particles(hash,sizes,constants,mask);
    const auto selected=selectWork(hash,sizes,{},ParticleBatch::Read(constants));
    if(!command || !selected || command->work!=*selected || selected->groups[0]!=5)
        throw std::runtime_error("particle trial grid");
    constants.assign(command->constants.begin(),command->constants.end());
    auto native=recorded;
    native.groups=selected->groups;
    if(run(native)!=expected)throw std::runtime_error("particle trial differs "+recorded.program);
    --native.groups[0];
    if(run(native)==expected)throw std::runtime_error("particle trial missed omitted group");
    std::cout<<"Particle trial "<<recorded.program<<" 300 records, six slices exact, dropped group caught\n";
}
} // namespace m4_test
