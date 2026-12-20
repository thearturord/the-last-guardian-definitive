// SPDX-License-Identifier: GPL-2.0-or-later
// Independent check against the two pose programs with saved constants.
// Other dispatches were not recorded here. Split at every gap in the
// matrix table. Never infer a version across one of those gaps.
#include <cassert>
#include <cstdio>
#include "../scene_replay/dataset.h"
#include "native/frame_passes/skin.h"

int main(int argc,char** argv) {
    using namespace frame_passes;
    assert(argc==2);
    dataset::Set set;
    if(const auto error=set.Open(argv[1]);!error.empty()) {
        std::fprintf(stderr,"%s\n",error.c_str());
        return 2;
    }
    unsigned covered[2][2]{},linked=0;
    for(bool async:{false,true}) {
        std::vector<skin::Mesh> meshes;
        std::vector<skin::Command> cmds;
        u64 end=0;
        for(auto& d:set.dispatches) {
            if(d.async!=async)continue;
            const auto shader=std::stoull(d.program,nullptr,16);
            const bool wide=shader==0xbdcd8c92;
            if(!wide && shader!=0xb5a91460)continue;
            std::vector<u64> sizes;
            u32 mask=0;
            for(auto& b:d.bindings) {
                if(b.written)mask|=1u<<sizes.size();
                sizes.push_back(b.bytes);
            }
            const auto work=Plan(shader,sizes,{});
            assert(work && work->groups==d.groups && work->writeBuffers==mask);
            assert(skin::Match(shader,skin::Phase::Pose,sizes.size(),mask,0,0)<skin::count);
            auto cb=set.Bytes(d.bindings[wide?0:1].piece);
            assert(cb.size()==384);
            u32 bones,first;
            std::memcpy(&bones,cb.data()+4,4);
            std::memcpy(&first,cb.data()+8,4);
            const auto ring=sizes[wide?5:3];
            assert(64ull*(u64(first)+bones)<=ring);
            if(first!=end || !first) {
                meshes.clear();
                // Reserve the unseen prefix, never count it as a tested draw.
                if(first)meshes.push_back({1,1,0,first,true,false,{1}});
            } else if(!meshes.empty())++linked;
            end=u64(first)+bones;
            meshes.push_back({d.order,u32(sizes[wide?6:4]/32),0,bones,true,false,{shader}});
            assert(skin::Schedule(meshes,ring,cmds));
            const auto& c=cmds.back();
            assert(c.key==d.order && c.matrix==first && c.groups==d.groups[0] && c.shader==shader);
            ++covered[async][wide];
        }
    }
    for(auto& row:covered)assert(row[0] && row[1]);
    assert(linked);
    std::printf("PASS recorded poses b5a91460 and bdcd8c92 graphics %u + %u async %u + %u, %u adjacent offsets\n",
        covered[0][0],covered[0][1],covered[1][0],covered[1][1],linked);
}
