// SPDX-License-Identifier: GPL-2.0-or-later
// Diagnose the cave's HDR route using the sweep nearest to the camera pass
// and the independently recorded target IDs. No final-picture verdict here.
#include "sweep.h"
#include <iostream>

namespace {
using namespace dataset;
void check(const char* path) {
    Set set;
    if(auto error=set.Open(path);!error.empty())throw std::runtime_error(error);
    m4_test::SweepReader mem(set);
    auto ptr=[&](u64 a){return mem.read<u64>(a);};
    std::map<u64,const Frame*> cameras;
    for(auto& f:set.passes)if(f.line.at("pass")=="gbuffer") {
        if(!f.line.contains("memory_pass") || !cameras.emplace(Set::Order(f.line,"memory_pass"),&f).second)
            throw std::runtime_error("missing or duplicate camera moment");
    }
    const auto& frames=set.about.at("whole_frames");
    unsigned seen=0,cascades=0,after25=0,changed=0,sameUI=0;
    for(auto& [order,runs]:set.memory) {
        mem.add(runs);
        if(!cameras.contains(order))continue;
        const auto& f=*cameras.at(order);
        const auto& late=frames.at(f.Number()).at("late");
        const u64 view=f.line.at("frame_view");
        if(!view || late.contains("error") || late.at("n")!=f.Number() || late.at("view")!=view)
            throw std::runtime_error("unpaired camera");
        const u64 device=ptr(set.about.at("image_base").get<u64>()+0x0689eed8-0x01000000);
        if(!mem.read<u8>(device+0x18a51) || ptr(device+0x8930) || late.at("modes").at("after24")!=2)
            throw std::runtime_error("outside HDR non-Pro mode 2");
        // Existing environment only. The game can allocate on a miss (01c58e50).
        const auto key=ptr(ptr(view+0x290)+0x38);
        if(key!=0x110)throw std::runtime_error("unverified environment slot");
        const auto env=device+0x3e10;
        if(mem.read<u8>(env+0x59)&1)throw std::runtime_error("alternate S24 target");
        const auto slot=mem.read<u32>(view+0xa4c);
        if(slot!=~0u && slot>=8)throw std::runtime_error("view slot out of range");
        const auto input=ptr(env+0x48),output=ptr(env+0x18);
        auto picture=[&](const char* name,u64 at) {
            const auto& sample=late.at("snapshots").at(name).at(0);
            const auto object=ptr(at),id=ptr(object+0x10);
            if(!id || id!=sample.at("view") || id!=late.at("targets").at(name))
                throw std::runtime_error(std::string("wrong view at ")+name);
            auto piece=Set::Of(sample.at("piece"));
            if(!piece.valid() || !set.pieces.Has(piece))throw std::runtime_error("missing picture");
            return piece;
        };
        picture("before24",input+0x1510);
        const auto aa=picture("after24",output+0x50+8*(slot==~0u ? 0u:slot));
        const auto overlay=picture("before26",input+0x1520);
        const auto ui=picture("ui28",input+0x1520);
        cascades+=mem.read<u8>(view+0xa49)!=0;
        after25+=late.at("targets").contains("after25");
        changed+=aa!=overlay;
        sameUI+=overlay==ui;
        ++seen;
    }
    if(!seen || seen!=cameras.size() || seen!=frames.size())throw std::runtime_error("incomplete coverage");
    std::cout<<path<<" matched views "<<seen<<", active cascades "<<cascades<<", after25 present "<<after25
             <<", distinct S24/overlay contents "<<changed<<", unchanged overlay through UI "<<sameUI<<'\n';
}
}
int main(int argc,char** argv) try {
    if(argc<2)throw std::runtime_error("expected M4 recordings");
    for(int i=1;i<argc;++i)check(argv[i]);
} catch(const std::exception& e) {
    std::cerr<<"FAIL "<<e.what()<<'\n';
    return 1;
}
