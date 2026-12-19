// SPDX-License-Identifier: GPL-2.0-or-later
// Submitted descriptors and grids are the reference, never arguments to
// the selector. No image bytes are available in an assisted GFXR stream.
#include "frame_passes/declare.h"
#include "selectors.h"
#include "post_links.h"
#include <fstream>
#include <nlohmann/json.hpp>

namespace {
using namespace frame_passes;
using json=nlohmann::json;
void require(bool v,const char* s){if(!v)throw std::runtime_error(s);}
// Exercise the compiled recorder's actual selection policy in a fresh
// process with a private folder. No requests for GPU work are made.
void taps(const std::string& path,bool enabled) {
    const auto* libpath=std::getenv("M4_LIBRARY");
    require(libpath && *libpath && !path.empty(),"expected private library and folder");
    setenv("TLG_SCENE_CAPTURE",path.c_str(),1);
    setenv("TLG_SCENE_CAPTURE_WHOLE","1",1);
    setenv("TLG_SCENE_CAPTURE_GROUPS","1",1);
    setenv("TLG_SCENE_CAPTURE_POST",enabled?"1":"0",1);
    auto* lib=dlopen(libpath,RTLD_LAZY|RTLD_LOCAL);
    if(!lib)throw std::runtime_error(dlerror());
    auto recorder=reinterpret_cast<void*(*)()>(dlsym(lib,"_ZN4Core12SceneCapture8Recorder8InstanceEv"));
    auto wants=reinterpret_cast<bool(*)(u64,u32)>(dlsym(lib,"_ZN4Core12SceneCapture10WantsWholeEmj"));
    auto lit=reinterpret_cast<void(*)(void*,std::optional<u64>)>(dlsym(lib,"_ZN4Core12SceneCapture8Recorder8FrameLitESt8optionalImE"));
    auto whole=reinterpret_cast<void(*)(void*,std::span<const u64>)>(dlsym(lib,"_ZN4Core12SceneCapture8Recorder8TapWholeESt4spanIKmLm18446744073709551615EE"));
    require(recorder && wants && lit && whole,"recorder symbols");
    auto* r=recorder();
    const u64 ao=0x1930bb5e;
    whole(r,{&ao,1});
    require(!wants(Bright,10),"post captured outside interval");
    for(unsigned n=0;n<2;++n){
        lit(r,n);
        unsigned kept=0;
        for(auto h:PostPrograms){
            for(unsigned k=0;k<6;++k){
                const bool accepted=wants(h,10);
                require(accepted==(enabled && k<PostCount(h)),"wrong post cap");
                kept+=accepted;
            }
        }
        require(kept==(enabled?18:0) && wants(ao,1),"recorder sampling");
    }
    whole(r,{});
    lit(r,std::nullopt);
    require(!wants(Bright,10),"post after last interval");
    std::cout<<"PASS compiled post capture enabled="<<enabled<<" two intervals and caps\n";
}
const std::map<std::string,u32> formats{
    {"VK_FORMAT_B10G11R11_UFLOAT_PACK32",122},{"VK_FORMAT_B8G8R8A8_UNORM",44},
    {"VK_FORMAT_D32_SFLOAT_S8_UINT",130},{"VK_FORMAT_R32_SFLOAT",100},
    {"VK_FORMAT_R16G16_SFLOAT",83},{"VK_FORMAT_R8G8B8A8_UNORM",37},{"VK_FORMAT_R8_UNORM",9}};
constexpr u64 Exposure=0x252f2091;
constexpr std::array chain{Exposure,Bright,BloomX,BloomY,BloomAdd,BloomX,BloomY,BloomAdd,
                           BloomX,BloomY,BloomAdd,BloomX,BloomY,DofY,DofX,Post1,BilateralX,BilateralY,Post2};
struct Window {
    m4_test::PostLinks trial;
    render::ResourceTable table{{1,1,1}};
    std::map<std::pair<bool,u64>,render::Key> names;
    std::vector<render::PassDecl> passes;
    std::vector<u64> programs;
    std::vector<std::vector<PostView>> views;
    render::Key key(u64 id,bool image) {
        require(id!=0,"unbound");
        auto [it,added]=names.try_emplace({image,id},render::Key{1,u32(names.size()),1,render::Kind::Resource});
        // All buffers here are read-only. Track each whole buffer. No claim
        // about aliases between distinct Vulkan allocations in this trace.
        if(added)table.Set({it->second,1,1,std::make_shared<render::Backing>(render::Backing{1+it->second.index,0,1,1}),
            render::Readiness::Ready,0,image,render::Provenance::Fixture});
        return it->second;
    }
    void add(const json& row) {
        auto name=row.at("shader").get<std::string>();
        u64 h=std::stoull(name,nullptr,16);
        std::vector<render::Key> buffers,images;
        std::vector<u64> bytes;
        std::vector<Image> shapes;
        auto& v=views.emplace_back();
        u32 mask=0;
        for(auto& b:row.at("buffers")){
            require(!b.at(3).get<bool>(),"writable buffer");
            bytes.push_back(b.at(2));
            buffers.push_back(key(b.at(0),false));
        }
        for(auto& a:row.at("images")){
            require(a.size()==11 && a.at(3)==0 && a.at(4)==1 && a.at(5)==a.at(6) && v.size()<7,"bad image view");
            shapes.push_back({a.at(7),a.at(8),formats.at(a.at(6).get<std::string>()),a.at(9)});
            if(a.at(10).get<bool>())mask|=1u<<v.size();
            v.push_back({shapes.back(),a.at(0),a.at(1),a.at(2)});
            images.push_back(key(v.back().texture,true));
        }
        if(h==Exposure)for(auto& x:v)require(!x.mip && x.levels==1,"exposure view");
        auto plan=h==Exposure?m4_test::selectWork(h,bytes,shapes,{}):m4_test::selectPost(h,bytes,v);
        require(plan && *plan==Work{row.at("grid").get<std::array<u32,3>>(),u32(bytes.size()),u32(v.size()),
                u32(row.at("samplers").size()),0,mask},"dispatch disagreement");
        auto pass=DeclarePost(name,*plan,buffers,images,v);
        require(pass.has_value(),"declaration refused");
        for(unsigned i=0;i<v.size();++i) {
            const auto& use=pass->uses.at(bytes.size()+i);
            require(use.resource==images[i] && use.write==bool(mask&(1u<<i)) && use.keeps==use.write &&
                use.part.mip==v[i].mip && use.part.mip_end==v[i].mip+v[i].levels &&
                use.part.layer==0 && use.part.layer_end==1,"bad mip declaration");
        }
        if(h!=Exposure) {
            // Exercise the same connectors as the GPU replay, on artificial
            // bytes. One sentinel per mip, with padding between levels.
            json targets=json::array();
            for(unsigned i=0;i<v.size();++i) {
                auto& view=v[i];
                targets.push_back({{"texture",view.texture},{"base_mip",view.mip},{"size",{0,0,view.levels}},
                                   {"view",i+1},{"written",plan->WritesImage(i)}});
                const auto block=view.size.format==9?1u:4u;
                if(plan->WritesImage(i)) {
                    trial.put(h,view,std::vector<std::uint8_t>(view.size.width*view.size.height*block,11+view.mip));
                    continue;
                }
                if(view.size.depth!=1)continue;
                json parts=json::array();
                std::vector<std::uint8_t> data;
                for(unsigned j=0;j<view.levels;j++){
                    unsigned w=view.size.width>>j,y=view.size.height>>j;
                    parts.push_back({data.size(),1,j,0,w,y,1});
                    data.insert(data.end(),w*y*block,11+j);
                    data.resize((data.size()+15)&~std::size_t(15),0xee);
                }
                auto before=data;
                // The trace starts during an interval and has another
                // Post2 without a recorded bloom chain. Shape checks only.
                if(h==Post2 && (programs.empty() || programs.front()!=Exposure))continue;
                if(trial.supply(h,i,v.back().mip,view,parts,data)) {
                    require(data==before,"mip padding changed");
                    for(auto& b:data)b^=1;
                    bool caught=false;
                    try{trial.supply(h,i,v.back().mip,view,parts,data);}
                    catch(const std::runtime_error&){caught=true;}
                    require(caught,"spoiled mip accepted");
                }
            }
            if(h==Bright){
                m4_test::PostLinks::splitBright(targets);
                std::set<u64> names;
                for(auto& t:targets)require(names.insert(t.at("texture").get<u64>()).second,"bright scratch alias");
            }
            auto bad=v;
            bad.back().size.height++;
            require(!m4_test::selectPost(h,bytes,bad),"wrong extent accepted");
            bad=v;
            bad.front().levels=2;
            require(!m4_test::selectPost(h,bytes,bad),"wrong level count accepted");
            auto larger=bytes;
            larger.push_back(4);
            require(!m4_test::selectPost(h,larger,v),"extra block accepted");
            if(h==Bright){
                bad=v;
                bad[5].texture=v[0].texture;
                require(!m4_test::selectPost(h,bytes,bad),"split bright outputs");
                auto keys=images;
                keys.back()=images.front();
                require(!DeclarePost(name,*plan,buffers,keys,v),"forgotten texture identity");
            }
        }
        passes.push_back(std::move(*pass));
        programs.push_back(h);
    }
    bool finish() {
        const auto n=programs.size();
        require((n==1 || n==3 || n==chain.size()) &&
                std::equal(programs.begin(),programs.end(),chain.end()-n),"incomplete post sequence");
        auto result=render::PlanFrame(passes,table);
        require(render::ok(result),"graph refused");
        auto& p=std::get<render::FramePlan>(result);
        auto edge=[&](unsigned from,unsigned to){
            const auto& after=p.needs.at(to).after;
            require(std::find(after.begin(),after.end(),from+1)!=after.end(),"missing graph edge");
        };
        if(n>=3) {
            require(views[n-3][1].texture==views[n-2][0].texture &&
                    views[n-3][0].texture==views[n-2][1].texture,"bilateral ping-pong");
            edge(n-3,n-2);
        }
        if(n!=chain.size())return false;
        require(trial.connected==18,"post byte connectors");
        for(unsigned i=2;i<=12;++i) {
            unsigned producer=i==2?3:programs[i-1]==BloomAdd?2:1;
            require(views[i-1][producer].texture==views[i][0].texture,"broken bloom link");
            edge(i-1,i);
            if(programs[i]==BloomAdd)require(views[i][1].texture==views[1][3].texture,"bright input");
        }
        require(views[13][2].texture==views[14][0].texture && views[14][2].texture==views[15][1].texture &&
                views[12][1].texture==views[18][2].texture && views[15][0].texture!=views[18][1].texture,"wrong post input");
        edge(13,14); edge(14,15); edge(12,18);
        if(views[15][0].texture==views[18][0].texture)edge(15,18);
        // Mip four was never initialized by the four bright writes. Even
        // granting full coverage on those writes, a five-level read needs it.
        auto missing=*table.Find(passes[1].uses.back().resource);
        missing.ready=render::Readiness::Pending;
        missing.writer=2;
        missing.mips=5;
        missing.layers=1;
        table.Set(missing);
        for(auto& use:passes[1].uses)if(use.write)use.keeps=false;
        require(!render::ok(render::PlanFrame(passes,table)),"unpublished fifth mip accepted");
        for(auto& pass:passes)for(auto& u:pass.uses)if(u.resource==missing.resource && !u.write)u.part.mip_end=4;
        require(render::ok(render::PlanFrame(passes,table)),"four produced mips refused");
        return true;
    }
};
}
int main(int argc,char** argv)try {
    if(argc==3 && (std::string_view(argv[1])=="--on" || std::string_view(argv[1])=="--off")){
        taps(argv[2],std::string_view(argv[1])=="--on");
        return 0;
    }
    require(argc==2,"--post TRACE.jsonl");
    m4_test::LoadSelectors();
    std::ifstream src(argv[1]);
    Window w;
    unsigned complete=0,pairs=0,rows=0;
    u64 last=0;
    for(std::string line;std::getline(src,line);){
        const auto row=json::parse(line);
        auto seq=row.at("seq").get<u64>();
        require(seq>last,"order");
        last=seq;
        w.add(row);
        ++rows;
        if(w.programs.back()==Post2) {
            pairs+=w.programs.size()>=3;
            complete+=w.finish();
            w=Window{};
        }
    }
    require(src.eof() && complete && w.programs.empty(),"no full post sequence or truncated input");
    std::cout<<"PASS post trace "<<rows<<" dispatches, "<<complete<<" complete sequences, "<<pairs
             <<" bilateral pairs. Layout, grid, access, links and mip controls only. No picture bytes.\n";
}catch(const std::exception& e){std::cerr<<e.what()<<"\n";return 1;}
