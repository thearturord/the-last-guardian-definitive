// SPDX-License-Identifier: GPL-2.0-or-later
// Private S21 experiment. Import only the published camera and world objects.
// Open the batch lists separately, after the plan is sealed.
#include "frame_passes/particle_scene.h"
#include "frame_passes/particle_trial.h"
namespace trial=frame_passes::transparency;
static_assert(trial::TrialEnabled("low","1",true,false));
static_assert(!trial::TrialEnabled("","1",true,false) && !trial::TrialEnabled("low","",true,false));
static_assert(!trial::TrialEnabled("low","1",false,false) && !trial::TrialEnabled("low","1",true,true));
static_assert(trial::TrialArm("3",1)==3 && trial::TrialArm("4",1)==1 && trial::TrialArm("01",2)==2);
static_assert(trial::PublishArm(3,true,true)==3 && !trial::PublishArm(3,true,false) && !trial::PublishArm(3,false,true));
#include "geometry_live/facts.h"
#include "shadow_live/reader.h"
#include "scene_replay/dataset.h"
#include "scene_replay/guest.h"
#include <iostream>
#include <dlfcn.h>
extern "C" { __thread void* runtime_fault_recover = nullptr; }
#include <limits>
#include <string_view>

namespace {
using Core::NativeGuest::R;
using namespace frame_passes::transparency;
using dataset::json;
void need(bool good,const char* why) {
    if(!good)throw std::runtime_error(why);
}

// A dynamic run must reach the built library, including the refusal path.
// No executable-side renderer symbols are exported (see transparency.sh).
using ReadFn=const char*(*)(Publication*,u64,u64,u64,Values*);
ReadFn readPublished;
auto checkLayer=&CheckLayer;
void linkLibrary(const char* path) {
    auto* lib=dlopen(path,RTLD_NOW|RTLD_LOCAL);
    if(!lib)throw std::runtime_error(dlerror());
    readPublished=reinterpret_cast<ReadFn>(dlsym(lib,"_ZN12frame_passes12transparency11Publication4ReadEmmmPNS0_6ValuesE"));
    checkLayer=reinterpret_cast<decltype(checkLayer)>(dlsym(lib,
        "_ZN12frame_passes12transparency10CheckLayerEmjRKSt6vectorINS0_5BatchESaIS2_EE"));
    need(readPublished && checkLayer && checkLayer!=&CheckLayer,"missing library S21 functions");
}

std::vector<Emitter> readScene(u64 scene,u64 camera) {
    geometry::live::Facts facts;
    facts.camera.cull_clip=R<render::Mat44>(camera+0x10);
    facts.camera.cull_eye=R<render::Vec3>(camera+0x150);
    facts.camera.occluders=Core::ShadowLive::ReadOccluders(camera);
    std::vector<u32> categories;
    for(u32 c=9;c<=11;++c) {
        const auto array=scene+0x88+24*c;
        const auto n=R<u32>(array+8);
        need(n<=65536,"scene size");
        for(u32 i=0;i<n;++i) {
            const auto o=R<u64>(R<u64>(array)+8*i);
            need(o!=0,"missing emitter");
            Core::ShadowLive::ReadObjectHead(o,facts.bodies.emplace_back().object);
            categories.push_back(c);
        }
    }
    u32 seen=0;
    need(!geometry::live::MarkSeen(facts,seen),"visibility");
    std::vector<Emitter> emitters;
    for(std::size_t i=0;i<facts.bodies.size();++i) {
        auto& o=facts.bodies[i].object;
        if(!o.detailed)continue;
        Emitter e{o.id,o.model,categories[i],R<float>(o.id+0xfc),o.flags,
                  o.source || o.group!=0 || o.detail_lists,{}};
        need(o.section_count<=4096,"section limit");
        Core::ShadowLive::ReadSections(o.id,o);
        for(auto part:o.sections) {
            const auto d=part.material,sub=R<u64>(part.id+0x50);
            need(d!=0,"missing material");
            // For these non-indexed strips the generic reader's 'triangles'
            // field is the instance count, and 'first' is a shader constant.
            e.parts.push_back({part.id,d,part.first,part.triangles,R<u32>(d+0xd4),R<u32>(d+0x15c),
                               R<u32>(d+0x2b4),R<u32>(d+0x2c0),R<u32>(d+0x2c4)!=0,
                               sub ? R<u8>(sub+0x78) : u8{}});
        }
        emitters.push_back(std::move(e));
    }
    need(seen==emitters.size(),"selection count");
    return emitters;
}

std::vector<Batch> reference(u64 v,u32 c) {
    std::vector<Batch> out;
    const auto list=v+0x478+24*c;
    const auto n=R<u32>(list+8);
    need(n<=65536,"batch limit");
    for(u32 i=0;i<n;++i) {
        const auto b=R<u64>(R<u64>(list)+8*i);
        Batch batch{R<u64>(b+0x70),R<u64>(b+0x20),{}};
        for(u32 j=0;j<R<u16>(b+100);++j) {
            const auto rec=R<u64>(b+0x58)+j*56,d=R<u64>(rec+24);
            const auto count=R<u32>(rec+20);
            if(!count || !d)continue;
            const auto flags=R<u8>(rec+33);
            using enum Factor;
            // Independent table for the two observed states on each target.
            need(flags&3,"unknown recorded blend");
            const auto blend=c==10 ?
                ((flags&1)?Blend{Alpha,InverseAlpha,One,Zero}:Blend{Alpha,One,One,Zero}):
                ((flags&1)?Blend{Alpha,InverseAlpha,Zero,InverseAlpha}:Blend{Alpha,One,Zero,One});
            const auto vertices=R<u32>(d+(R<s32>(d+0x2c4)?0x2c0:0x2b4));
            batch.draws.push_back({R<u64>(rec+40),d,vertices,count,R<u32>(rec+16),blend,j,flags});
        }
        out.push_back(std::move(batch));
    }
    return out;
}

void examples() {
    Part a{5,7,13,16,0,0,4,7,false,1};
    Part b{6,8,2,9,0,0,4,7,true,6};
    std::array<Emitter,3> input{Emitter{2,12,9,1,0,false,{a,b}},
                                Emitter{1,13,10,1,0,false,{b}},
                                Emitter{3,14,9,3,0,false,{a}}};
    using enum Factor;
    const Blend over{Alpha,InverseAlpha,Zero,InverseAlpha},add{Alpha,One,Zero,One};
    const Plan expected{
        {{1,13,{{6,8,7,9,2,{Alpha,One,One,Zero},0,6}}}},
        {{3,14,{{5,7,4,16,13,over,0,1}}},{2,12,{{5,7,4,16,13,over,0,1},{6,8,7,9,2,add,1,6}}}},
        {Step::FullDraws,Step::ReduceDepth,Step::ClearReduced,Step::ReducedDraws,Step::ClearSmall,Step::Composite}};
    need(Schedule({},input)==expected,"packet fields or order");
    need(!Schedule({.swapped=true},input) && !Schedule({.fur=true},input),"unsupported camera");
    need(Schedule({},{})==Plan{},"empty");
    auto bad=[&](auto change){
        auto copy=input;
        change(copy[0]);
        need(!Schedule({},copy),"partial submission");
    };
    bad([](Emitter& e){e.category=11;});
    bad([](Emitter& e){e.special=true;});
    bad([](Emitter& e){e.priority=std::numeric_limits<float>::quiet_NaN();});
    bad([](Emitter& e){e.parts.back().polygon=0;});
    bad([](Emitter& e){e.parts.back().start=~0u;});
    bad([](Emitter& e){e.parts.front().count=0x80000000u;});
    bad([](Emitter& e){e.parts.front().material=0;});
    bad([](Emitter& e){e.parts.front().materialKind=1;});
    input[2].priority=1;
    need(Schedule({},input).value().reduced.front().emitter==2,"stable tie");
    input[0].flags=0x20;
    input[2].parts[0].count=0;
    input[1].parts[0].materialFlags=0x200;
    need(Schedule({},input)==Plan{{},{{3,14,{}}},
        {Step::ReduceDepth,Step::ClearReduced,Step::ReducedDraws,Step::ClearSmall,Step::Composite}},"empty emitter");
    input[2].parts[0].materialFlags=0x800;
    need(Schedule({.flags=4},input)==Plan{} && !Schedule({},input).value().steps.empty(),"view exclusion");
    need(!State(false,4) && State(false,7)==over && !State(true,0),"blend precedence");
}

// The snapshot is a reference for the effect on scene colour alone.
// It cannot say whether the other calls changed a different attachment.
unsigned colour(const dataset::Set& set,const dataset::Frame& f) {
    const auto& w=set.about.at("whole_frames").at(f.Number());
    const auto& l=w.at("late");
    need(l.at("n")==f.Number() && l.at("view")==f.line.at("frame_view") &&
         !l.contains("error"),"camera/colour pairing");
    const auto& steps=l.at("steps");
    auto it=std::find(steps.begin(),steps.end(),"after20");
    const auto target=l.at("targets").at("after20");
    std::vector<std::uint8_t> previous;
    unsigned pixels=0;
    for(auto phase:{"after20","items21","fullscreen21","transparent21","after21","before23"}) {
        need(it!=steps.end() && *it++==phase,"S21 sample order");
        const auto& images=l.at("snapshots").at(phase);
        const auto& image=images.at(0);
        need(images.size()==1 && image.at("view")==target && l.at("targets").at(phase)==target &&
             image.at("size")==json::array({320,180,1,1}) && image.at("format")==122 &&
             image.at("view_format")==122 && image.at("parts")==json::array({json::array({0,0,0,320,180})}),
             "unsupported S21 colour sample");
        auto bytes=set.Bytes(dataset::Set::Of(image.at("piece")));
        need(bytes.size()==320*180*4,"missing scene colour");
        if(std::string_view(phase)=="transparent21") {
            for(size_t i=0;i<bytes.size();i+=4)
                pixels+=std::memcmp(previous.data()+i,bytes.data()+i,4)!=0;
            need(pixels>0,"no transparency on recorded reference");
        } else if(!previous.empty())need(bytes==previous,"other scene colour changes");
        previous=std::move(bytes);
    }
    return pixels;
}

void check(const char* dir,bool samples) {
    dataset::Set set;
    need(set.Open(dir).empty(),"opening set");
    replay::Mapped memory;
    Core::NativeGuest::g_image_base=set.about.at("image_base");
    std::vector<replay::Range> ranges;
    for(auto& r:set.about.at("base").at("ranges"))ranges.push_back({r[0],r[1]});
    need(memory.Reserve(ranges).empty(),"reserve");
    need(memory.Put(set.Runs(set.about.at("base").at("runs")),set.pieces).empty(),"base");
    std::map<u64,const dataset::Frame*> cameras;
    for(auto& f:set.passes)if(f.line.at("pass")=="gbuffer")
        need(cameras.emplace(dataset::Set::Order(f.line,"memory_batches"),&f).second,"duplicate camera");
    unsigned checked=0,raw=0,batches=0,draws=0,visible=0,lo=320*180,hi=0;
    for(auto& [order,name]:set.memory) {
        need(memory.Put(set.Runs(name),set.pieces).empty(),"memory");
        if(!cameras.contains(order))continue;
        const auto& f=*cameras.at(order);
        if(samples) {
            const auto changed=colour(set,f);
            lo=std::min(lo,changed);
            hi=std::max(hi,changed);
        }
        const auto fault=memory.Guarded([&]{
            json roles;
            // m4ref1 holds the persistent view objects but not the final
            // triangle's temporary argument block. Check the three source
            // names and destination size independently of its live hook.
            if(samples) {
                const u64 rd=f.line.at("rd");
                need(rd && R<u32>(rd+0x4090)==160 && R<u32>(rd+0x4094)==90,"S21 reduced size");
                const u64 env=R<u64>(rd+0x3a8);
                need(env && R<u64>(env+0x50),"S21 source environment");
                const u64 low=R<u64>(rd+0x40b0), smallZ=R<u64>(rd+0x40c8),
                          sourceZ=R<u64>(R<u64>(env+0x50)+0x48);
                need(low && smallZ && sourceZ && low!=smallZ && low!=sourceZ && smallZ!=sourceZ,
                     "S21 absent or duplicate source view");
                need(R<u64>(rd+0x40a0) && R<u64>(rd+0x838) && R<u64>(rd+0x8e8+0x70*16),
                     "S21 render target or shader missing");
                if(std::getenv("S21_BINDING_ROLES")) {
                    const u64 dst=R<u64>(rd+0x3b0);
                    const auto id=[](u64 v){ need(v!=0,"missing view");return R<u64>(v+0x10); };
                    need(dst && R<u64>(dst+0x50),"missing depth owner");
                    // EnvPingPong can change the two RD slots between
                    // the memory sweep and S20. Keep the paired DSV/SRV
                    // identities, select the active one by the S20 draw.
                    roles={{"low_sample",id(low)},{"low_target",id(R<u64>(rd+0x40a0))},
                           {"zlow_sample",id(smallZ)},{"zlow_target",id(R<u64>(rd+0x40b8))},
                           {"zlow_attachment",id(R<u64>(rd+0x40c0))}};
                    for(u64 e:{env,dst})
                        roles["depth"].push_back({id(R<u64>(e+0x48)),id(R<u64>(R<u64>(e+0x50)+0x48)),id(R<u64>(e+0x30))});
                }
                // VariantKeyCore includes both layout and fetch. This triangle
                // uses the same slot-0 vertex stream as light mask shading.
                const u64 layout=R<u64>(rd+0x3d68), vertices=R<u64>(rd+0x4018);
                need(layout && vertices && vertices!=layout && R<u64>(R<u64>(rd+0x838)+0x110),
                     "S21 missing triangle layout, vertices or fetch");
            }
            const u64 v=f.line.at("frame_view");
            const View view{(R<u32>(R<u64>(v+0x448)+0x300)&4)!=0,R<u32>(v+0x5a0)!=0,R<u32>(v+0xa40)};
            const auto objects=readScene(f.line.at("scene"),f.line.at("view"));
            const auto plan=Schedule(view,objects);
            const auto full=reference(v,10),low=reference(v,9);
            need(plan.has_value(),"unsupported camera or material");
            // Camera cull order supplies tie ranks. We require the
            // same IDs, category and priorities first. No visibility decision
            // or section count comes from the game's lists.
            auto ranked=objects;
            std::map<u64,u32> rank;
            const u64 c=f.line.at("view");
            for(u32 k=9;k<=11;++k) {
                const auto list=c+0x1b0+24*k;
                need(R<u32>(list+8)<65536,"cull size");
                for(u32 j=0;j<R<u32>(list+8);++j) {
                    const auto entry=R<u64>(list)+16*j;
                    const auto obj=R<u64>(entry);
                    auto e=std::find_if(objects.begin(),objects.end(),[&](const Emitter& em){return em.id==obj;});
                    need(e!=objects.end() && e->category==k && rank.emplace(obj,j).second,"visibility mismatch");
                    need(e->priority==R<float>(entry+8),"changed priority");
                }
            }
            need(rank.size()==objects.size(),"missing object");
            std::stable_sort(ranked.begin(),ranked.end(),[&](auto& a,auto& b){
                return rank.at(a.id)<rank.at(b.id);
            });
            const auto tied=Schedule(view,ranked).value();
            need(tied.full==full && tied.reduced==low && reference(v,11).empty(),"unexplained batch difference");
            need(plan->steps==tied.steps && !plan->full.empty() && !plan->reduced.empty(),"unexpected phase sequence");
            Publication pub;
            if(auto why=readPublished ? readPublished(&pub,f.line.at("scene"),c,v,nullptr) : pub.Read(f.line.at("scene"),c,v))throw std::runtime_error(why);
            need(pub.plan==tied,"published plan");
            ParticlePlan deferred;
            {
                Publication copy;
                const auto scene=f.line.at("scene").get<u64>();
                if(auto why=readPublished ? readPublished(&copy,scene,c,v,&deferred.values)
                                          : copy.Read(scene,c,v,&deferred.values))throw std::runtime_error(why);
                need(!copy.plan,"deferred publication did inline work");
            }
            const auto planned=deferred.Resolve();
            need(planned && *planned==*pub.plan && planned==deferred.Resolve(),"parallel plan");
            for(u32 kind:{9,10}) {
                auto layer=kind==9?pub.plan->reduced:pub.plan->full;
                if(auto why=checkLayer(v,kind,layer))throw std::runtime_error(why);
                for(auto& batch:layer)if(!batch.draws.empty()) {
                    auto& d=batch.draws[0];
                    for(auto word:{&d.firstParticle,&d.instances,&d.vertices,&d.slot}) {
                        *word^=1;
                        need(checkLayer(v,kind,layer),"stale range accepted");
                        *word^=1;
                    }
                    d.flags^=1;
                    need(checkLayer(v,kind,layer),"stale blend accepted");
                    d.flags^=1;
                    ++batch.model;
                    need(checkLayer(v,kind,layer),"stale model accepted");
                    break;
                }
            }
            auto factors=[](const Blend& b) {
                auto name=[](Factor f) {
                    switch(f) {
                    case Factor::One:return "ONE";
                    case Factor::Zero:return "ZERO";
                    case Factor::Alpha:return "SRC_ALPHA";
                    case Factor::InverseAlpha:return "ONE_MINUS_SRC_ALPHA";
                    }
                    throw std::runtime_error("blend");
                };
                return json::array({name(b.src),name(b.dst),name(b.srcAlpha),name(b.dstAlpha)});
            };
            auto stream=[&](const auto& batches) {
                json j=json::array();
                for(auto& batch:batches)for(auto& p:batch.draws)
                    j.push_back({p.vertices,p.instances,p.firstParticle,factors(p.blend)});
                return j;
            };
            json phases=json::array();
            for(auto step:plan->steps)switch(step) {
            case Step::FullDraws: phases.push_back("full"); break;
            case Step::ReduceDepth: phases.push_back("reduce"); break;
            case Step::ClearReduced: phases.push_back("clear-reduced"); break;
            case Step::ReducedDraws: phases.push_back("reduced"); break;
            case Step::ClearSmall: phases.push_back("clear-small"); break;
            case Step::Composite: phases.push_back("composite"); break;
            }
            json record{{"camera",v},{"frame",f.Number()},{"phases",phases},{"composite",factors(CompositeBlend)},{"full",stream(plan->full)},
                        {"reduced",stream(plan->reduced)},{"ties",{{"full",stream(tied.full)},{"reduced",stream(tied.reduced)}}}};
            if(!roles.is_null())record["roles"]=roles;
            raw+=*plan==tied;
            batches+=full.size()+low.size();
            draws+=record.at("full").size()+record.at("reduced").size();
            visible+=objects.size();
            std::cout<<record.dump()<<'\n';
            ++checked;
        });
        need(!fault,"unreadable memory");
    }
    need(checked && checked==cameras.size() && checked==set.frames.size(),"missing frames");
    std::cerr<<dir<<" "<<checked<<" frames, "<<visible<<" visible, "<<batches<<" batches, "
             <<draws<<" draws, raw batch order exact "<<raw<<", tie-only "<<checked-raw;
    if(samples)std::cerr<<", transparent colour pixels "<<lo<<".."<<hi;
    std::cerr<<"\n";
}
}
int main(int argc,char** argv) try {
    if(argc!=2 && !(argc==3 && std::string_view(argv[2])=="--colour"))return 2;
    if(const auto* lib=std::getenv("S21_LIBRARY"))linkLibrary(lib);
    examples();
    check(argv[1],argc==3);
} catch(const std::exception& e) {
    std::cerr<<"FAIL "<<e.what()<<"\n";
    return 1;
}
