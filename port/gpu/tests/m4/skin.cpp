// SPDX-License-Identifier: GPL-2.0-or-later
#include "native/frame_passes/skin.h"
#include <cassert>
#include <cstdio>
#include <random>
using namespace frame_passes::skin;
int main() {
    std::vector<Command> cmds;
    std::array<Mesh,4> nodes{{
        {8,65,387,1,true,true,{11,101,102,103}},
        {7,32,0,3,true,false,{14}},
        {6,1,6,0,false,true,{0,101,102,103}},{}
    }};
    assert(Schedule(nodes,256,cmds));
    const Command expected[]={{8,11,Phase::Pose,2,0,0},{7,14,Phase::Pose,1,1,0},
        {8,101,Phase::Clear,2,0,1},{8,102,Phase::Accumulate,3,0,1},{8,103,Phase::Normalize,2,0,1},
        {6,101,Phase::Clear,1,0,2},{6,102,Phase::Accumulate,1,0,2},{6,103,Phase::Normalize,1,0,2}};
    assert(cmds.size()==std::size(expected));
    unsigned i=0;
    for(const auto& e:expected) {
        const auto& c=cmds[i++];
        assert(c.shader==e.shader && c.key==e.key && c.phase==e.phase && c.groups==e.groups &&
               c.matrix==e.matrix && c.scratch==e.scratch);
    }
    assert(!Schedule(nodes,255,cmds) && cmds.empty());
    for(unsigned j=0;j<9;++j) {
        auto wrong=nodes;
        if(j<4)wrong[0].shaders[j]=0;
        if(j==4)wrong[2].vertices=0;
        if(j==5)wrong[1].vertices=4194241;
        if(j==6)wrong[0].indices=385;
        if(j==7)wrong[0].indices=0;
        if(j==8)wrong[0].key=0;
        assert(!Schedule(wrong,256,cmds) && cmds.empty());
    }
    for(auto l:layouts) {
        assert(Match(l.hash,l.phase,l.buffers,l.writes,l.images,l.images)<count);
        for(unsigned bit=0;bit<16;++bit)
            assert(Match(l.hash,l.phase,l.buffers,l.writes^(1u<<bit),l.images,l.images)==count);
        assert(Match(l.hash,l.phase,l.buffers+1,l.writes,l.images,l.images)==count);
        assert(Match(l.hash,l.phase,l.buffers,l.writes,l.images,2)==count);
        assert(Match(l.hash,Phase((unsigned(l.phase)+1)%4),l.buffers,l.writes,l.images,l.images)==count);
    }
    std::mt19937 rnd{20261219};
    for(unsigned n=0;n<4096;++n) {
        nodes[0].vertices=1+rnd()%4194240;
        nodes[0].indices=3*(1+rnd()%4194240);
        assert(Schedule(nodes,256,cmds));
        for(auto j:{0,2,3,4}) {
            auto items=j==3?nodes[0].indices/3:nodes[0].vertices;
            assert(cmds[j].groups*64>=items && (cmds[j].groups-1)*64<items);
        }
    }
    puts("PASS skin schedule, offsets, scratch order, 10 interfaces, 4096 mesh pairs");
}
