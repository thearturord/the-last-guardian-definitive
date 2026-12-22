// SPDX-License-Identifier: GPL-2.0-or-later
#include "frame_passes/declare.h"
#include "frame_passes/initial.h"
#include "frame_passes/shadow_extent.h"
#include "frame_passes/depth_stage.h"
#include "frame_passes/temporal.h"
#include "frame_passes/shapes.h"
#include "frame_passes/cascades.h"
#include "frame_passes/particles.h"
#include "frame_passes/hdr.h"
#include "frame_passes/occlusion.h"
#include "occlusion_live/stage.h"
#include "frame_passes/fog.h"
#include <iostream>
#include <string_view>

using namespace frame_passes;

constexpr bool CascadeCases() {
    using enum Cascade::Start;
    using enum CascadeInputs::Cache;
    CascadeInputs in{};
    if(PlanCascades(in)!=Cascades{})return false;
    in.count=1;
    if(PlanCascades(in))return false;
    in.count=5;
    if(PlanCascades(in))return false;
    in.count=2;
    in.far[1]={true,true,false,Pending}; // outside the active range
    Cascades expected{{{ClearZero},{ClearZero}}};
    if(PlanCascades(in)!=expected)return false;
    in.nearEnabled=true;
    expected[0]={ClearOne};
    expected[1]={ClearOne,true};
    if(PlanCascades(in)!=expected)return false;
    in.firstInRange=true;
    expected[0]={ClearOne,true};
    in.count=3;
    if(PlanCascades(in))return false; // no retained version
    expected[2]={Preserve};
    if(CascadeRequests(in)!=expected)return false;
    in.far[0]={false,true,true,Pending};
    if(PlanCascades(in)!=expected)return false;
    in.count=4;
    if(PlanCascades(in))return false; // pending cache now needed
    expected[3]={RestoreDepth};
    if(CascadeRequests(in)!=expected)return false;
    in.far[1].texture=Ready;
    if(PlanCascades(in)!=expected)return false;
    in.far[0].refresh=true;
    if(PlanCascades(in))return false; // old depth cannot replace a refresh
    in.far[0].texture=Absent;
    expected[2]={ClearOne,true,true};
    if(PlanCascades(in)!=expected)return false;
    in.far[0].texture=Ready;
    in.far[1].useCache=false;
    expected[2]={RestoreDepth};
    expected[3]={ClearOne,true,false};
    return PlanCascades(in)==expected;
}
static_assert(CascadeCases());

constexpr bool ParticleCases() {
    // The four recorded layouts and their independently recorded UAV masks.
    constexpr std::array<u64,12> a{496,4915200,96,144,5242880,2621440,1310720,1966080,80,288,6881280,176};
    constexpr std::array<u64,16> b{496,4915200,96,144,5242880,655360,1310720,48,8192,2621440,1310720,1966080,80,288,6881280,240};
    constexpr std::array<u64,10> c{496,4915200,96,144,5242880,1966080,80,288,6881280,144};
    constexpr std::array<u64,14> d{496,4915200,96,144,5242880,655360,1310720,48,8192,1966080,80,288,6881280,208};
    auto check=[](u64 hash,auto sizes,u32 writes) {
        if(!IsParticle(hash) || Plan(hash,sizes,{}))return false;
        // Same capacities, same first index, different counts. Compute the
        // expected group by walking the boundaries, not by calling Plan.
        for(u32 groups=1;groups<=5;++groups) {
            for(u32 count:{64*(groups-1)+1,64*groups}) {
                const Work expected{{groups,1,1},u32(sizes.size()),0,0,writes,0};
                if(Plan(hash,sizes,{}, {count,37})!=expected)return false;
            }
        }
        if(!Plan(hash,sizes,{}, {1,20479}) || Plan(hash,sizes,{}, {2,20479}) ||
           Plan(hash,sizes,{}, {0,1}) || Plan(hash,sizes,{}, {~0u,1}) ||
           Plan(hash,sizes,{}, {1,~0u}))return false;
        sizes[0]-=4;
        return !Plan(hash,sizes,{}, {65,0});
    };
    return check(0x1171c360,a,0x4d0) && check(0xa4f2ed2d,b,0x4c50) &&
           check(0x82c47ba4,c,0x130) && check(0x7a83ef95,d,0x1250);
}
static_assert(ParticleCases());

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
    {   // The five other skinning variants, each with a shape the cave gave it (m4ref1) and with one binding wrong.
        const std::array<Image,1> volume{Image{64,64,44,64}},flat{Image{64,64,44,1}};
        const auto is=[](std::optional<Work> w,u32 groups,u32 buffers,u32 images,u32 samplers,u32 writes){
            return w && *w==Work{{groups,1,1},buffers,images,samplers,writes,0};
        };
        std::array<u64,7> eight{4864,384,2432,4194304,2432,2432,112};
        if(!is(Plan(0x54e22353,eight,{}),2,7,0,0,0x30))return false;
        eight[0]=2432;
        if(Plan(0x54e22353,eight,{}))return false;
        std::array<u64,7> plain{72256,384,1265664,4194304,72256,72256,112};
        if(!is(Plan(0x46e97de8,plain,{}),36,7,0,0,0x30))return false;
        plain[3]=4194300;
        if(Plan(0x46e97de8,plain,{}))return false;
        for(u64 hash:{0xdca25e50ull,0x06b8f121ull}) {
            std::array<u64,8> blown{98432,384,632832,1265664,4194304,98432,98432,176};
            if(!is(Plan(hash,blown,volume),49,8,1,1,0x60) || Plan(hash,blown,{}) || Plan(hash,blown,flat))return false;
            blown[0]=blown[5]=blown[6]=1120;
            if(!is(Plan(hash,blown,volume),1,8,1,1,0x60))return false;
            blown[6]=1152;
            if(Plan(hash,blown,volume))return false;
            blown[6]=1120;blown[2]=632800;
            if(Plan(hash,blown,volume))return false;
        }
        std::array<u64,12> twelve{96800,6050,384,48400,1265664,632832,4194304,96800,12100,96800,96800,240};
        if(!is(Plan(0xa2f5a6cc,twelve,volume),48,12,1,1,0x700))return false;
        twelve[1]=6048;
        if(!is(Plan(0xa2f5a6cc,twelve,volume),48,12,1,1,0x700))return false;
        twelve[1]=6052;
        if(Plan(0xa2f5a6cc,twelve,volume))return false;
        twelve[1]=6050;twelve[8]=12096;
        if(Plan(0xa2f5a6cc,twelve,volume) || Plan(0xa2f5a6cc,eight,volume) || Plan(0xdca25e50,twelve,volume))return false;
    }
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
static_assert([] {
    DepthStage stage;
    if(stage.Add(false,true,false,false,true,false) || stage.draws)return false;
    if(stage.Add(false,false,true,true,true,true) || !stage.draws)return false;
    if(stage.Add(false,false,true,true,false,true))return false;
    return stage.Add(true,false,true,true,false,true) &&
           stage.Add(false,true,false,false,false,false) &&
           stage.Add(false,false,false,true,false,true) &&
           stage.Add(false,false,true,false,false,true) &&
           stage.Add(false,false,true,true,true,true) &&
           stage.Add(false,false,true,true,false,false);
}());
static_assert([] {
    Temporal::Request r{{10,20},10,{30,40},0};
    auto p=Temporal::Plan(r);
    if(!p || p->colour!=20 || p->history!=40 || p->next!=1)return false;
    r.current=1; r.lit=20;
    p=Temporal::Plan(r);
    if(!p || p->colour!=10 || p->history!=30 || p->next!=0)return false;
    r.current=2;
    if(Temporal::Plan(r))return false;
    r.current=0; r.history[1]=30;
    if(Temporal::Plan(r))return false;
    std::array<Temporal::Image,10> inputs;
    constexpr unsigned formats[]{122,130,64,76,97,97,130,122,122,37};
    for(unsigned i=0;i<10;++i)inputs[i]={i+1,320,180,formats[i]};
    Temporal::Image c{42,320,180,122},h{43,320,180,122};
    if(!Temporal::Roles(c,h,inputs) || Temporal::Roles(c,c,inputs))return false;
    for(auto& image:inputs) {
        const auto copy=image;
        image.storage=43;
        if(Temporal::Roles(c,h,inputs))return false;
        image=copy; ++image.format;
        if(Temporal::Roles(c,h,inputs))return false;
        image=copy;
    }
    inputs[7].height=181;
    return !Temporal::Roles(c,h,inputs);
}());

int main() {
    {
        using namespace shadow_extent;
        static_assert(!igpu::Parse("", "1024", "1").small && !igpu::Parse("0", "1024", "1").visible_groups);
        static_assert(!igpu::Parse("1", "1024x", "true").small && !igpu::Parse("1", "1024", "true").visible_groups);
        static_assert(igpu::Parse("1", "1024", "1").small && igpu::Parse("1", "1024", "1").visible_groups);
        constexpr auto low=igpu::Parse("low", "", "");
        static_assert(low.small && low.visible_groups && low.deferred_positions && low.share && !low.audit);
        static_assert(low.feather_forces && !igpu::Parse("low","","","","","","","0").feather_forces);
        static_assert(!igpu::Parse("1","","").feather_forces && igpu::Parse("1","","","","","","","1").feather_forces);
        static_assert(!igpu::Parse("0","","","","","","","1").feather_forces);
        static_assert(low.sphere_ballot && !igpu::Parse("low","","","","","","0").sphere_ballot);
        static_assert(!igpu::Parse("1","","").sphere_ballot && igpu::Parse("1","","","","","","1").sphere_ballot);
        static_assert(!igpu::Parse("0","","","","","","1").sphere_ballot);
        static_assert(low.dry_alpha && !igpu::Parse("low","","","","","0").dry_alpha);
        static_assert(!igpu::Parse("1","","").dry_alpha && igpu::Parse("1","","","","","1").dry_alpha);
        static_assert(!igpu::Parse("0","","","","","1").dry_alpha && !igpu::Parse("low","","","","","true").dry_alpha);
        constexpr auto manual=igpu::Parse("low", "2048", "0", "0", "check");
        static_assert(!manual.small && !manual.visible_groups && !manual.deferred_positions && manual.audit && !manual.share);
        static_assert(!igpu::Parse("1","","").deferred_positions && igpu::Parse("1","","","1").deferred_positions);
        static_assert(!igpu::Parse("0","","","1").deferred_positions && !igpu::Parse("lowx","","","1","1").share);
        static_assert(CanShorten(1024,1024) && !CanShorten(2048,1024) && !CanShorten(1024));
        static_assert(ForFrame(2048,true,1024)==1024 && ForFrame(2048,false,1024)==2048);
        static_assert(CanShorten(2048) && !CanShorten(0) && !CanShorten(4096));
        static_assert(ForFrame(4096,true)==2048 && ForFrame(4096,false)==4096);
        static_assert(InFrame(0x1a60,0x1000,2) && !InFrame(0x1a60,0x1000,1));
        static_assert(!InFrame(0xfff,0x1000,4) && !InFrame(0x1001,0x1000,4));
        shortened[0]=50;
        if(ResizeStep())return 1;
        shortened[1]=50;
        for(unsigned i=0;i<24;++i)if(!ResizeStep())return 1;
        if(ResizeStep())return 1;
    }
    {
        const Initial init{65536,0,0,0,true};
        unsigned n=0, value=42;
        auto good=init.capture([&](auto* out,auto size){out[size/4-1]=value; return true;});
        value=1;
        if(good.size()!=16384 || good.back()!=42)return 1;
        if(!init.capture([&](auto* out,auto size){out[size/4-1]=++n; return true;}).empty())return 1;
        if(!init.capture([](auto*,auto){return false;}).empty())return 1;
        for(auto bad : {Initial{0,0,0,0,true},Initial{3,0,0,0,true},Initial{65540,0,0,0,true},
                        Initial{4,3,0,0,true},Initial{4,0,0x20000,0,true},Initial{4,0,0,0x80000,true},
                        Initial{4,2,0,0,false}})
            if(bad.eligible())return 1;
    }
    if(!Cases() || !ParticleCases())return 1;
    const HdrInputs hdr{{320,180,122},{320,180,64},2,3,300,false};
    auto conversion=PlanHdr(hdr);
    if(!conversion || conversion->draw.linear || conversion->constants[0]!=300 ||
       conversion->draw.target!=Surface::Display || conversion->draw.read[0]!=Surface::Scene)return 1;
    for(unsigned i=0;i<8;i++){
        auto bad=hdr;
        switch(i){
            case 0:bad.sceneStorage=bad.displayStorage;break;
            case 1:bad.displayStorage=0;break;
            case 2:bad.scene.format=64;break;
            case 3:bad.display.format=122;break;
            case 4:bad.display.width++;break;
            case 5:bad.upscaling=true;break;
            case 6:bad.white=0;break;
            case 7:bad.white=std::numeric_limits<float>::quiet_NaN();break;
        }
        if(PlanHdr(bad))return 1;
    }
    std::array<std::uint8_t,496> constants{};
    constants[416]=65; constants[420]=4; constants[424]=30;
    const auto batch=ParticleBatch::Read(constants);
    if(batch.count!=65 || batch.first!=30 || ParticleBatch::Read(std::span(constants).first(427)).count)return 1;
    for(unsigned i=0;i<ParticlePrograms.size();++i) {
        auto p=ParticlePrograms[i];
        if(!IsParticle(p) || !ExtraParticleSample(i+1,p,2,false) || ExtraParticleSample(i+1,p,2,true) ||
           ExtraParticleSample(i+1,p,1,false) || ExtraParticleSample(0,p,2,false) ||
           ExtraParticleSample(5,p,2,false) || ExtraParticleSample(i+2,p,2,false))return 1;
    }
    constexpr std::array<u64,10> layout{496,4915200,96,144,5242880,1966080,80,288,6881280,144};
    constexpr u64 shader=0x82c47ba4;
    const auto packet=Particles(shader,layout,constants,0x130);
    if(!packet || packet->work.groups[0]!=2 || Particles(shader,layout,constants,0x131) ||
       Particles(shader,layout,std::span(constants).first(495),0x130) ||
       Particles(0,layout,constants,0x130))return 1;
    const auto first=constants;
    constants.fill(0xff);
    if(packet->constants!=first || Particles(shader,layout,constants,0x130))return 1;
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
    {   // the two programs behind the fog volume: one observed shape each
        const std::array<u64,3> blocks{16,688,608};
        std::array<Image,3> views{Image{160,90,122},Image{320,180,130},Image{128,72,97,128}};
        const auto drawn=Plan(0x8bcef68b,blocks,views);
        if(!drawn || *drawn!=Work{{20,12,1},3,3,1,0,1})return 1;
        views[2].depth=1;
        if(Plan(0x8bcef68b,blocks,views))return 1;
        views[2].depth=128;views[1]=Image{160,90,130};
        if(Plan(0x8bcef68b,blocks,views))return 1;
        const std::array<u64,1> one{608};
        std::array<Image,2> pair{Image{160,90,122},Image{160,90,122}};
        const auto bent=Plan(0x8d146043,one,pair);
        if(!bent || *bent!=Work{{20,12,1},1,2,1,0,1})return 1;
        pair[1]=Image{320,180,122};
        if(Plan(0x8d146043,one,pair) || Plan(0x8d146043,blocks,pair))return 1;
        views={Image{320,180,122},Image{640,360,130},Image{128,72,97,128}};pair={Image{320,180,122},Image{320,180,122}};
        const auto wide=Plan(0x8bcef68b,blocks,views),bend=Plan(0x8d146043,one,pair);
        if(!wide || *wide!=Work{{40,23,1},3,3,1,0,1} || !bend || *bend!=Work{{40,23,1},1,2,1,0,1})return 1;
        views[2]=Image{64,36,97,128};
        if(!Plan(0x8bcef68b,blocks,views))return 1; // (our smaller fog grid)
        views[2]=Image{64,72,97,128};
        if(Plan(0x8bcef68b,blocks,views))return 1;
    }
    {   // The occlusion as one stage of seven commands: planned in the game's order, its transients made by itself.
        using namespace render;
        const auto key=[](u32 i){return Key{1,i,1,Kind::Resource};};
        const OcclusionKeys k{key(0),key(1),key(2),key(3),key(4),key(5),{key(6),key(7)},key(8),key(9),key(10),key(11),{key(12),key(13)}};
        const std::array<PassUse,2> lighting{PassUse{key(14),Stage::Pixel},PassUse{key(15),Stage::Pixel}};
        const auto stage=DeclareOcclusion({},k,lighting);
        if(!stage || stage->compute[0].groups!=std::array<u32,3>{5,3,1} || stage->compute[1].groups!=std::array<u32,3>{10,6,1} ||
           stage->compute[2].groups!=std::array<u32,3>{20,12,1} || stage->compute[3]!=stage->compute[2])return 1;
        const auto larger=DeclareOcclusion({{640,360,130},{640,360,64}},k,lighting); // (another screen size: the same stage, its own groups)
        if(!larger || larger->compute[0].groups!=std::array<u32,3>{10,6,1} || larger->compute[1].groups!=std::array<u32,3>{20,12,1} ||
           larger->compute[2].groups!=std::array<u32,3>{40,23,1} || larger->compute[3]!=larger->compute[2])return 1;
        if(DeclareOcclusion({{640,360,130},{320,180,64}},k,lighting) || DeclareOcclusion({{0,0,130},{0,0,64}},k,lighting) ||
           DeclareOcclusion({{320,180,130},{320,180,122}},k,lighting) ||
           DeclareOcclusion({},k,{}))return 1;
        const std::array<PassUse,1> taken{PassUse{k.capsules,Stage::Pixel,true}};
        if(DeclareOcclusion({},k,taken))return 1;
        for(const auto& use:stage->passes[1].uses)if(use.resource==k.capsules)return 1;
        // What the stage makes for itself is not ready before it: 10 the tile list, 11 the capsule target, 13 the second blur target.
        const auto table=[&](u32 tilesBy,u32 capsulesBy,u32 blurBy){
            ResourceTable t({1,1,1});
            for(u32 i=0;i<16;i++){
                const bool image=i<3 || (i>=6 && i!=8 && i!=10 && i<14);
                const u32 by=i==10?tilesBy:i==11?capsulesBy:i==13?blurBy:0;
                const bool made=i==10 || i==11 || i==13;
                t.Set({key(i),1,1,std::make_shared<Backing>(Backing{i+1,0,4096,1}),made?Readiness::Pending:Readiness::Ready,by,image,
                       Provenance::Fixture,made?Owner::Scratch:Owner::Borrowed,image?160u:0u,image?90u:0u,image?9u:0u,image?1u:0u,image?1u:0u});
            }
            return t;
        };
        const std::vector<PassDecl> passes(stage->passes.begin(),stage->passes.end());
        const auto plan=PlanFrame(passes,table(2,3,5));
        if(!ok(plan))return 1;
        const auto& steps=std::get<FramePlan>(plan).steps;
        if(steps.size()!=7)return 1;
        for(u32 i=0;i<7;i++)if(steps[i].pass!=i || steps[i].lane!=Lane::Graphics)return 1;
        // a transient nobody in the list makes
        if(ok(PlanFrame(passes,table(0,3,5))) || ok(PlanFrame(passes,table(2,0,5))) || ok(PlanFrame(passes,table(2,3,0))))return 1;
        // the capsule occlusion in front of its tile cull
        auto swapped=passes;
        std::swap(swapped[1],swapped[2]);
        if(ok(PlanFrame(swapped,table(3,2,5))))return 1;
        // the first blur left out: the second has nothing to read
        auto shorter=passes;
        shorter.erase(shorter.begin()+4);
        if(ok(PlanFrame(shorter,table(2,3,0))))return 1;
        // a tile cull said to read the capsule target would need last frame's occlusion
        auto asking=passes;
        asking[1].uses.push_back({k.capsules,Stage::Compute});
        if(ok(PlanFrame(asking,table(2,3,5))))return 1;
    }
    {   // The occlusion planned from one frame's facts (what native/occlusion_live does before it issues anything), and what it must refuse.
        using namespace frame_passes;
        const auto facts=[]{
            OcclusionFacts f;
            f.depth={{320,180,130},1};f.normals={{320,180,64},2};
            f.halfDepth={{160,90,130},3};f.capsules={{160,90,9},4};f.lit={{320,180,122},5};
            f.blur={{{{160,90,9},6},{{160,90,9},7}}};
            f.tables={{{{90,1,103},8},{{128,1,103},9}}};
            f.constantBytes=4416;f.tileBytes=480;f.tiles=10;f.occluders=true;
            f.lighting={11,12,13,14,15};
            return f;
        };
        const char* why=nullptr;
        const auto plan=PlanOcclusion(facts(),why);
        if(!plan || plan->stage.compute[0].groups!=std::array<u32,3>{5,3,1} || plan->stage.compute[1].groups!=std::array<u32,3>{10,6,1} ||
           plan->stage.compute[2].groups!=std::array<u32,3>{20,12,1} || plan->stage.compute[3].groups!=std::array<u32,3>{20,12,1})return 1;
        // the two colour draws write their targets whole; the half-depth draw keeps (its stencil plane)
        if(!plan->stage.passes[0].uses[2].write || !plan->stage.passes[0].uses[2].keeps || !plan->stage.passes[3].uses[4].write ||
           plan->stage.passes[3].uses[4].keeps || !plan->stage.passes[6].uses[6].write || plan->stage.passes[6].uses[6].keeps ||
           plan->stage.passes[6].uses.back().write)return 1; // (the last use of the last pass is a caller's read)
        const auto refused=[&](auto change,const char* expected){
            auto f=facts();
            change(f);
            const char* text=nullptr;
            return !PlanOcclusion(f,text) && text && std::string_view{text}==expected;
        };
        auto plain=facts();
        plain.occluders=false;
        plain.screenOnlyAllowed=true;
        const auto noTile=PlanOcclusion(plain,why);
        if(!noTile || !noTile->stage.passes[1].uses.empty() || !noTile->stage.passes[2].uses.empty() ||
           noTile->stage.passes[6].uses.empty())return 1;
        {
            namespace ao=Core::OcclusionOwn;
            constexpr u32 sequence[]{ao::HalfDepthDraw,ao::Screen,ao::BlurX,ao::BlurY,ao::Lighting};
            auto five=ao::StageFor(plain,why);
            if(!five || five->count!=5)return 1;
            for(u32 i=0;i<5;++i)if(five->commands[i].step!=sequence[i])return 1;
            if(five->commands[4].reads[7]!=ao::Role::BlurA ||
               five->commands[2].program!=0xa78f138eu || five->commands[3].program!=0x3face583u ||
               ao::StageFor(plain,why,ao::Fault::ShortCapsules))return 1;
            auto cut=ao::StageFor(plain,why,ao::Fault::NoBlurY);
            if(!cut || cut->count!=4 || cut->commands[3].step!=ao::Lighting)return 1;
        }
        plain.capsules.storage=plain.blur[1].storage;
        if(PlanOcclusion(plain,why) || std::string_view{why}!="targets_share_storage")return 1;
        if(!refused([](OcclusionFacts& f){f.occluders=false;},"no_capsule_samples") ||
           !refused([](OcclusionFacts& f){f.depth.shape={640,360,130};f.normals.shape={640,360,64};f.lit.shape={640,360,122};
                                          f.halfDepth.shape={320,180,130};f.capsules.shape=f.blur[0].shape=f.blur[1].shape={320,180,9};},"block_size") || // (the small tile list)
           !refused([](OcclusionFacts& f){f.blur[1].shape={80,45,9};},"target_shape") ||
           !refused([](OcclusionFacts& f){f.capsules.shape.format=37;},"target_shape") ||
           !refused([](OcclusionFacts& f){f.tables[1].shape={256,1,103};},"table_shape") ||
           !refused([](OcclusionFacts& f){f.lit.shape={160,90,122};},"picture_shape") ||
           !refused([](OcclusionFacts& f){f.constantBytes=4400;},"block_size") ||
           !refused([](OcclusionFacts& f){f.tileBytes=960;},"block_size") ||
           !refused([](OcclusionFacts& f){f.lighting.clear();},"lighting_inputs") ||
           !refused([](OcclusionFacts& f){f.blur[1].storage=0;},"storage_unknown") ||
           !refused([](OcclusionFacts& f){f.lighting[2]=0;},"storage_unknown") ||
           // both blur targets one picture: the second blur would read what it writes
           !refused([](OcclusionFacts& f){f.blur[1].storage=f.blur[0].storage;},"targets_share_storage") ||
           // the capsule target and the picture one image
           !refused([](OcclusionFacts& f){f.lit.storage=f.capsules.storage;},"targets_share_storage") ||
           // a target that is also what the stage reads: the half depth drawn into the view's own depth, the picture one of the last draw's inputs
           !refused([](OcclusionFacts& f){f.halfDepth.storage=f.depth.storage;},"target_is_an_input") ||
           !refused([](OcclusionFacts& f){f.lit.storage=f.lighting[4];},"target_is_an_input") ||
           !refused([](OcclusionFacts& f){f.constants=f.tiles;},"target_is_an_input"))return 1;
        // inputs may be one picture (two views of it): that is not refused
        auto shared=facts();
        shared.lighting[0]=shared.lighting[1];
        if(!PlanOcclusion(shared,why))return 1;
    }
    {   // the fog as one stage (frame_passes/fog.h): the cave's shapes plan; each deliberately broken version is refused for its reason
        using namespace frame_passes;
        const auto facts=[]{
            FogFacts f;
            for(unsigned k=0;k<4;k++)f.shadows[k]={{2048,2048,126},100+k};
            f.shafts={FogFacts::Picture{{8,8,44},200},{{8,8,44},200},{{8,8,44},200},{{512,512,139},201}}; // (three slots, one texture)
            f.history={{128,72,97,128},300};
            f.volume={{128,72,97,128},301};
            f.depth={{320,180,130},400};
            f.raster={{160,90,122},500};
            f.aberrated={{160,90,122},501};
            f.viewBytes=688,f.lightBytes=192,f.postBytes=608,f.constantBytes=16,f.spotBytes=1472,f.goboBytes=94208;
            f.spots=600,f.gobos=601,f.shadowed=true;
            return f;
        };
        const char* why=nullptr;
        auto small=facts();
        for(auto& shadow:small.shadows) shadow.shape={1024,1024,126};
        if(bool(PlanFog(small,why)) != igpu::Get().small)return 1;
        small.shadows[0].shape.height=2048;
        if(PlanFog(small,why))return 1;
        const auto plan=PlanFog(facts(),why);
        if(!plan || plan->stage.compute[0].groups!=std::array<u32,3>{16,9,1} || plan->stage.compute[1].groups!=std::array<u32,3>{20,12,1} ||
           plan->stage.compute[2].groups!=std::array<u32,3>{20,12,1})return 1;
        // the products are written whole; the history is read, never written
        const auto writes=[&](unsigned pass){unsigned n=0;for(const auto& u:plan->stage.passes[pass].uses)n+=u.write?1:0;return n;};
        if(writes(0)!=1 || writes(1)!=1 || writes(2)!=1)return 1;
        const auto refused=[&](auto change,std::string_view expected){
            auto f=facts();
            change(f);
            const char* text=nullptr;
            return !PlanFog(f,text) && text && std::string_view{text}==expected;
        };
        // which slot holds the large shaft texture is the scene's: any slot plans; two large ones are not the census's shape
        auto moved=facts();
        std::swap(moved.shafts[0],moved.shafts[3]);
        if(!PlanFog(moved,why))return 1;
        // four default shaft textures (no projector light in the frame: seen live) plan too; a shaft of another shape does not
        auto plain=facts();
        plain.shafts[3]=plain.shafts[0];
        if(!PlanFog(plain,why))return 1;
        if(!refused([](FogFacts& f){f.shafts[1].shape={256,256,139};},"shape_without_a_rule"))return 1;
        if(!refused([](FogFacts& f){f.shadowed=false;},"not_shadowed") ||
           !refused([](FogFacts& f){f.followers=false;},"pixel_branch") ||
           !refused([](FogFacts& f){f.lightBytes=208;},"block_size") ||
           !refused([](FogFacts& f){f.volume.shape.depth=64;},"volume_shape") ||
           !refused([](FogFacts& f){f.history.shape.format=96;},"volume_shape") ||
           !refused([](FogFacts& f){f.raster.shape.height=96;},"picture_shape") ||
           !refused([](FogFacts& f){f.depth.shape={640,360,130};},"depth_shape") ||
           !refused([](FogFacts& f){f.shadows[1].shape={1024,1024,126};},"shape_without_a_rule") ||
           !refused([](FogFacts& f){f.history.storage=f.volume.storage;},"history_is_the_volume") ||
           !refused([](FogFacts& f){f.volume.storage=f.shafts[3].storage;},"target_is_an_input") ||
           !refused([](FogFacts& f){f.aberrated.storage=f.history.storage;},"target_is_an_input") ||
           !refused([](FogFacts& f){f.raster.storage=f.volume.storage;},"targets_share_storage") ||
           !refused([](FogFacts& f){f.gobos=0;},"storage_unknown"))return 1;
    }
    {   // the census of shapes: one line a shape, counted; a shape or a program beyond the caps is counted and not kept
        using namespace frame_passes;
        const std::array<u64,2> blocks{384,2080};
        const std::array<Image,1> views{Image{160,90,9}};
        const auto one=ShapeText({2,1,1},blocks,views,1,2,0,false,true);
        if(one!="groups 2x1x1 buffers 384 2080 images 160x90x1:9 samplers 1 writes 2/0")return 1;
        if(ShapeText({0,0,0},blocks,{},0,0,0,true,false)!="indirect buffers 384 2080 images samplers 0 writes 0/0 (not every binding has a shape)")return 1;
        // written bindings beyond the 32nd keep their bit
        if(ShapeText({1,1,1},{},{},0,1ull<<39,1ull<<63,false,true)!="groups 1x1x1 buffers images samplers 0 writes 549755813888/9223372036854775808")return 1;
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
