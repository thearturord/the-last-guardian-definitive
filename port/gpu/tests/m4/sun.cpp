// SPDX-License-Identifier: GPL-2.0-or-later
// Search existing recordings before scheduling a new sunlight capture.
// The camera memory moment is later than S1. It identifies candidates,
// never cache residency, earlier depth, or proof of a draw.
#include "sweep.h"
#include <iostream>

namespace {
using namespace dataset;
struct Coverage {
    unsigned files{},frames{},active{},far{},noCamera{};
};
void check(const char* path,Coverage& total) {
    Set set;
    if(auto error=set.Open(path);!error.empty())throw std::runtime_error(error);
    std::map<u64,u64> cameras;
    for(auto& f:set.passes)if(f.line.at("pass")=="gbuffer") {
        if(!f.line.contains("memory_pass") || !f.line.contains("frame_view"))continue;
        if(!cameras.emplace(Set::Order(f.line,"memory_pass"),f.line.at("frame_view").get<u64>()).second)
            throw std::runtime_error("duplicate camera moment");
    }
    if(cameras.empty()){
        ++total.noCamera;
        std::cout<<path<<" unavailable (no camera memory moment)\n";
        return;
    }
    ++total.files;
    m4_test::SweepReader mem(set);
    unsigned seen=0,active=0,far=0;
    for(const auto& [order,runs]:set.memory) {
        mem.add(runs);
        auto it=cameras.find(order);
        if(it==cameras.end())continue;
        const auto view=it->second;
        if(!view)throw std::runtime_error("camera not published");
        ++seen;
        const unsigned n=mem.read<u8>(view+0xa49);
        if(!n)continue;
        active++;
        far+=n>2;
        std::cout<<path<<" order "<<order<<" cascade count "<<n<<" near "<<mem.read<u32>(view+0xa10);
        for(unsigned i=2;i<n && i<4;i++) {
            std::cout<<" far "<<i<<" refresh "<<mem.read<u32>(view+0xa1c+(i-2)*4)
                     <<" cached "<<mem.read<u32>(view+0xa14+(i-2)*4)
                     <<" texture present "<<(mem.read<u64>(view+0xa28+(i-2)*8)!=0);
        }
        std::cout<<'\n';
    }
    if(seen!=cameras.size())throw std::runtime_error("missing camera moment");
    total.frames+=seen;
    total.active+=active;
    total.far+=far;
    std::cout<<path<<" camera moments "<<seen<<" with cascades "<<active<<" with far cascades "<<far<<std::endl;
}
}
int main(int argc,char** argv) try {
    Coverage total;
    for(int i=1;i<argc;++i)check(argv[i],total);
    if(!total.frames)throw std::runtime_error("no camera moments");
    std::cout<<"Census "<<total.files<<" datasets, "<<total.frames<<" camera moments, "
             <<total.active<<" active, "<<total.far<<" far, "<<total.noCamera<<" datasets unavailable\n";
    return 0;
} catch(const std::exception& e) {
    std::cerr<<"FAIL "<<e.what()<<'\n';
    return 1;
}
