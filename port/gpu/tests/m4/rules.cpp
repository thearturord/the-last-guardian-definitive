// SPDX-License-Identifier: GPL-2.0-or-later
#include "frame_passes/declare.h"
#include <iostream>

using namespace frame_passes;

constexpr bool Cases() {
    // At 257 vertices the 128 full wetness words hide the final vertex.
    // The positions must still give two groups.
    std::array<u64,4> wet{257*32,512,16,64};
    auto p=Plan(0xcdb2ad36,wet,{});
    if(!p || p->groups[0]!=2 || p->writeBuffers!=2)return false;
    wet[0]-=32;
    if(Plan(0xcdb2ad36,wet,{})->groups[0]!=1)return false;
    wet[1]-=4;
    if(Plan(0xcdb2ad36,wet,{}))return false;
    if(Plan(0,{},{}))return false;
    for(auto hash:{0x1171c360u,0xa4f2ed2du,0x82c47ba4u,0x7a83ef95u,0xb5a91460u,0xbdcd8c92u,
                  0xeb218825u,0xa3c4525bu,0x1930bb5eu,0x572b61b9u,0x252f2091u,0x07d8296du,0x3cc5f11cu,0x08d09057u})
        if(Plan(hash,{},{}))return false;
    std::array<u64,7> skin{2080,384,2080,4194304,2080,2080,112};
    if(Plan(0xb5a91460,skin,{})->groups[0]!=2)return false;
    skin[4]-=32;
    if(Plan(0xb5a91460,skin,{}))return false;
    constexpr Image scene{320,180,122},area{160,560,16},search{64,16,9};
    if(!Smaa(2,scene,area,search,scene) || Smaa(3,scene,area,search,scene) ||
       Smaa(2,scene,search,area,scene) || Smaa(2,scene,area,search,{640,360,122}))return false;
    FinishInputs f{scene,area,search,scene,scene,{320,180,37},{1,2,3,4,5,6},
        {0x0ea3ec8b,0x0a449aef,0x0811cca2},{0x248ce988,0xf485cf34,0x9337244f}};
    auto finish=PlanFinish(2,f);
    if(!finish || ContextSlot(finish->draws[2],0)!=1 || ContextSlot(finish->draws[1],1)!=1)return false;
    for(unsigned i=0;i<6;++i) {
        auto wrong=f;
        wrong.storage[i]=0;
        if(PlanFinish(2,wrong))return false;
        wrong=f;
        wrong.storage[i]=wrong.storage[(i+1)%6];
        if(PlanFinish(2,wrong))return false;
        wrong=f;
        (i<3 ? wrong.vertex : wrong.fragment)[i%3]^=1;
        if(PlanFinish(2,wrong))return false;
    }
    f.weights.format=122;
    if(PlanFinish(2,f))return false;
    std::array<Image,2> post{scene,Image{16,16,100}};
    if(!Plan(0x252f2091,{},post))return false;
    post[0].depth=2;
    return !Plan(0x252f2091,{},post);
}
static_assert(Cases());
int main() {
    if(!Cases())return 1;
    // The only write here is an update. It needs the old version even if
    // nobody reads its result within this frame.
    std::array<render::Key,2> keys{{{1,0,1,render::Kind::Resource},{1,1,1,render::Kind::Resource}}};
    Work w{{1,1,1},2,0,0,2,0};
    if(Compute("missing",w,{},{}))return 1;
    auto pass=Compute("update",w,keys,{});
    if(!pass)return 1;
    const std::array seq{*pass};
    render::ResourceTable table({1,1,1});
    for(auto key:keys)table.Set({key,1,1,std::make_shared<render::Backing>(render::Backing{1+key.index,0,64,1}),
        key.index?render::Readiness::Pending:render::Readiness::Ready,key.index,false,render::Provenance::Fixture});
    if(render::ok(render::PlanFrame(seq,table)))return 1;
    auto supplied=*table.Find(keys[1]);
    supplied.ready=render::Readiness::Ready;
    supplied.writer=0;
    table.Set(supplied);
    if(!render::ok(render::PlanFrame(seq,table)))return 1;
    std::cout<<"PASS M4 dispatch boundaries, unsupported variants and persistent update readiness\n";
}
