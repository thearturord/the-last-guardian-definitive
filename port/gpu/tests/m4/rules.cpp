// SPDX-License-Identifier: GPL-2.0-or-later
#include "frame_passes/declare.h"
#include "frame_passes/shapes.h"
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
    // A live binding has a half for every vertex, a descriptor whole words of them: 257 vertices are 514 or 512 bytes.
    wet={257*32,514,16,64};
    if(!Plan(0xcdb2ad36,wet,{}) || Plan(0xcdb2ad36,wet,{})->groups[0]!=2)return false;
    wet[1]=516;
    if(Plan(0xcdb2ad36,wet,{}))return false;
    // The skinning with thirteen buffers: binding 10 has a byte a vertex, by the same two counts. 50 vertices.
    std::array<u64,13> wide{384,800,256,3200,1798912,4194304,1600,1600,1200,1600,50,1600,208};
    if(!Plan(0xbdcd8c92,wide,{}) || Plan(0xbdcd8c92,wide,{})->groups[0]!=1 || Plan(0xbdcd8c92,wide,{})->writeBuffers!=0xcc0)return false;
    wide[10]=48;
    if(!Plan(0xbdcd8c92,wide,{}))return false;
    wide[10]=52;
    if(Plan(0xbdcd8c92,wide,{}))return false;
    // The wetness step that reads an image: seen at 4x4 and at 128x128, no other; the grid is of the vertices.
    std::array<u64,4> blown{831808,192,51988,112};
    constexpr Image small{4,4,100},large{128,128,100},other{64,64,100};
    std::array<Image,1> read{large};
    if(!Plan(0x07d8296d,blown,read) || Plan(0x07d8296d,blown,read)->groups[0]!=102)return false;
    read[0]=small;
    if(!Plan(0x07d8296d,blown,read))return false;
    read[0]=other;
    if(Plan(0x07d8296d,blown,read))return false;
    if(Plan(0,{},{}))return false;
    for(auto hash:{0x1171c360u,0xa4f2ed2du,0x82c47ba4u,0x7a83ef95u,0xb5a91460u,0xbdcd8c92u,
                  0xeb218825u,0xa3c4525bu,0x1930bb5eu,0x572b61b9u,0x252f2091u,0x07d8296du,0x3cc5f11cu,0x08d09057u,0xb3400085u})
        if(Plan(hash,{},{}))return false;
    {   // the occlusion's tile cull: 5x3 groups, writes the 480-byte list only
        std::array<u64,3> blocks{4416,480,128};
        std::array<Image,2> views{Image{160,90,9},Image{160,90,130}};
        const auto cull=Plan(0xb3400085,blocks,views);
        if(!cull || cull->groups!=std::array<u32,3>{5,3,1} || !cull->WritesBuffer(1) || cull->WritesBuffer(0) || cull->WritesBuffer(2) ||
           cull->WritesImage(0) || cull->WritesImage(1) || cull->samplers!=1)return false;
        blocks[1]=472;
        if(Plan(0xb3400085,blocks,views))return false;
        blocks[1]=480;
        std::swap(views[0],views[1]);
        if(Plan(0xb3400085,blocks,views))return false;
    }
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
    {   // the census of shapes: one line a shape, counted; a shape or a program beyond the caps is counted and not kept
        using namespace frame_passes;
        const std::array<u64,2> blocks{384,2080};
        const std::array<Image,1> views{Image{160,90,9}};
        const auto one=ShapeText({2,1,1},blocks,views,1,2,0,false,true);
        if(one!="groups 2x1x1 buffers 384 2080 images 160x90x1:9 samplers 1 writes 2/0")return 1;
        if(ShapeText({0,0,0},blocks,{},0,0,0,true,false)!="indirect buffers 384 2080 images samplers 0 writes 0/0 (not every binding has a shape)")return 1;
        ShapeCensus census{2,2};
        census.Add(7,one);
        census.Add(7,one);
        census.Add(7,ShapeText({3,1,1},blocks,views,1,2,0,false,true));
        census.Add(7,ShapeText({4,1,1},blocks,views,1,2,0,false,true));
        census.Add(8,one);
        census.Add(9,one);
        const auto seen=census.Programs();
        if(seen.size()!=2 || census.LeftOut()!=1 || seen.at(7).dispatches!=4 || seen.at(7).shapes.size()!=2 ||
           seen.at(7).shapes.at(one)!=2 || seen.at(7).beyond!=1 || seen.at(8).dispatches!=1)return 1;
    }
    std::cout<<"PASS M4 dispatch boundaries, unsupported variants, persistent update readiness and the census of shapes\n";
}
