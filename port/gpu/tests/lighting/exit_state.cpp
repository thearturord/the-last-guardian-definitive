// SPDX-License-Identifier: GPL-2.0-or-later
#include "geometry_live/reader.h"
#include "geometry_live/exit.h"
#include "scene_replay/dataset.h"
#include "scene_replay/guest.h"
#include "scene_replay/memory.h"
#include <cstdio>
#include <map>
#include <set>
using Exit = lighting::GeometryExit;
using Slot = Exit::Slot;
using namespace geometry::live;
using Core::NativeGuest::R;

static void Require(bool good,const char* why) {
    if (!good) { std::fprintf(stderr,"FAIL %s\n",why); std::exit(1); }
}
static void Examples() {
    Facts empty;
    const auto none=ResolveExit(empty,{},{},{},false);
    const auto secondary=ResolveExit(empty,{},{},{},true);
    Require(none && !none->Lit() && secondary && secondary->Lit(),"empty-list decisions");
    Exit a;
    Require(a.valid && !a.Lit() && a.Binding(true)==Slot::Default,"empty");
    a.secondary=true;
    Require(a.Lit() && !a.last,"secondary only");
    a.Ordinary(4,2,true);
    Require(a.Lit() && a.Stencil(32)==96 && a.Binding(false)==Slot::Clear,"mixed");
    a.secondary=false;
    Require(a.Lit() && a.Stencil(0)==0,"ordinary only");
    a={};
    a.Shared(7,false,true,true);
    a.Shared(8,true,false,false);
    a.Ordinary(5,0,true);
    Require(a.Stencil(32)==96 && a.Binding(true)==Slot::Group && a.Binding(false)==Slot::Default,"distinct tails");
    a.Ordinary(9,1,true);
    Require(a.Stencil(32)==32 && a.Binding(true)==Slot::Clear,"ordinary after grouped");
    a.Ordinary(9,1,true);
    Require(!a.valid,"ambiguous rank");
    a={}; a.Ordinary(0,0,false);
    Require(!a.valid,"refused object");
    a={}; a.Shared(5,true,true,false); a.Shared(4,false,true,true);
    Require(!a.valid,"shared order");
    for (unsigned i=0;i<256;++i) {
        Exit x; x.Ordinary(0,i,true);
        const auto m=i%64;
        Require(x.Stencil(32)==(m==2 || m==3 ? 96u : 32u),"changing mark");
    }
}
int main(int argc,char** argv) {
    if (argc!=2) return 2;
    Examples();
    dataset::Set set;
    if (auto why=set.Open(argv[1]);!why.empty()) { std::puts(why.c_str());return 2; }
    std::erase_if(set.passes,[](const dataset::Frame& f){return f.line.value("pass","")!="gbuffer";});
    Require(!set.passes.empty(),"no geometry recorded");
    replay::Mapped memory;
    Core::NativeGuest::g_image_base=set.about["image_base"];
    std::vector<replay::Range> ranges;
    for (const auto& r:set.about["base"]["ranges"]) ranges.push_back({r[0],r[1]});
    Require(memory.Reserve(ranges).empty(),"address ranges");
    Require(memory.Put(set.Runs(set.about["base"]["runs"]),set.pieces).empty(),"base");
    using F=dataset::Frame;
    std::map<u64,std::pair<const F*,bool>> moments;
    std::map<u64,std::vector<u64>> selected;
    for (const auto& f:set.passes) {
        for (const auto& s:set.frames) if (s.Number()==f.Number())
            moments[dataset::Set::Order(s.line)]={&f,false};
        moments[dataset::Set::Order(f.line,"memory_batches")]={&f,true};
    }
    unsigned frames=0,bypassed=0,batches=0,ordinaryLast=0;
    for (const auto& [order,runs]:set.memory) {
        Require(memory.Put(set.Runs(runs),set.pieces).empty(),"memory");
        if (!moments.contains(order)) continue;
        const auto [f,prepared]=moments.at(order);
        auto& ids=selected[f->Number()];
        const auto fault=memory.Guarded([&]{
            if (!prepared) {
                ids=Core::ShadowLive::ReadEngineSelection(f->line["view"]);
                return;
            }
            const u64 v=f->line["frame_view"];
            Facts facts;
            facts.frame=f->Number()+1;
            u32 seen=0;
            Require(!Core::GeometryLive::ReadFrame(f->line["scene"],f->line["view"],v,facts,seen),"camera facts");
            std::map<u64,const BodyFact*> bodies;
            for (const auto& b:facts.bodies) if (b.object.detailed)
                Require(bodies.emplace(b.object.id,&b).second,"duplicate object");
            Require(bodies.size()==ids.size() && !ids.empty(),"selection");
            std::map<u64,u32> rank;
            std::set<u64> omitted;
            std::optional<u32> tail;
            std::vector<u32> left;
            std::vector<SharedBatch> shared;
            for (u32 j=0;j<ids.size();++j) {
                auto id=ids[j];
                Require(rank.emplace(id,j).second && bodies.contains(id),"missing body");
                if (StandingOf(*bodies.at(id),facts).ours) {
                    tail=j; left.push_back(j);
                    omitted.insert(id);
                }
            }
            // Only the shared batches pass through this filter. Keep an
            // independent full tail as the oracle, including model-less rows.
            const auto heads=R<u64>(v+0x478);
            const auto n=R<u32>(v+0x480);
            Require(n && n<100000,"original batches");
            Exit state;
            state.secondary=R<u32>(v+0x6d8)!=0;
            std::set<u64> dropped;
            u64 last=0,model=0;
            u32 previous=0;
            for (u32 j=0;j<n;++j) {
                last=R<u64>(heads+8ull*j);
                const auto id=R<u64>(last+0x70);
                Require(rank.contains(id) && previous<=rank.at(id),"unknown or reordered batch");
                previous=rank.at(id);
                const bool present=R<u64>(last+0x20)!=0;
                if (present) model=last;
                if (omitted.contains(id)) { dropped.insert(id); ++batches; continue; }
                shared.push_back({id,(R<u16>(last+0x66)&4)!=0,present,R<u64>(last+0x38)!=0});
            }
            Require(dropped==omitted && tail,"plain body without a primary batch");
            bypassed+=omitted.size();
            ordinaryLast+=*tail==previous;
            const auto planned=ResolveExit(facts,ids,left,shared,state.secondary);
            Require(planned.has_value(),"unresolved exit");
            state=*planned;
            auto bad=shared;
            bad.push_back({ids[*tail],false,true,false});
            Require(!ResolveExit(facts,ids,left,bad,false),"prepared a dropped object");
            bad.back().object=0;
            Require(!ResolveExit(facts,ids,left,bad,false),"unknown shared object");
            auto broken=left;
            broken.push_back(*tail);
            Require(!ResolveExit(facts,ids,broken,shared,false),"duplicate skip");
            broken.back()=ids.size();
            Require(!ResolveExit(facts,ids,broken,shared,false),"stale object index");
            const auto only=ResolveExit(facts,ids,left,{},false);
            Require(only && only->Lit() && only->Binding(true)==Slot::Clear,"empty shared list");
            Require(state.valid && state.Lit() && state.last && state.last->rank==previous,"last object identity");
            Require(state.Stencil(32)==(32u|((R<u16>(last+0x66)&4u)<<4)),"stencil");
            for (bool alt:{false,true}) {
                const auto slot=!model ? Slot::Default : !R<u64>(model+0x38) ? Slot::Clear : alt ? Slot::Group : Slot::Default;
                Require(state.Binding(alt)==slot,"context +0x68");
            }
            ++frames;
        });
        Require(!fault,"unreadable batch");
    }
    Require(frames==set.passes.size() && frames && batches,"incomplete capture");
    std::printf("PASS %u camera exits, %u ordinary tails, %u objects, %u primary batches omitted\n",
                frames,ordinaryLast,bypassed,batches);
}
