// SPDX-License-Identifier: GPL-2.0-or-later
// Per-conflict projections of actual resource ranges. Submission values are
// simulated. Use the same planner, reservation and release code as the GPU
// tests. No inference about unobserved frames or runtime completion times.
#include "render_core/release_value.h"
#include <iostream>
#include <set>
#include <stdexcept>
#include <tuple>

using namespace render;
static void check(bool ok, const char* why) {
    if (!ok) throw std::runtime_error(why);
}
struct Span { u64 memory, first, end; };
static ResourceTable table(Key k, Span s, u64 frame) {
    ResourceTable t{{1,frame,1}};
    t.Set({.resource=k,.content=frame,.storage=frame,
        .lease=std::make_shared<Backing>(Backing{s.memory,s.first,s.end-s.first,frame}),
        .provenance=Provenance::EngineImport});
    return t;
}
static void exercise(u64 f, u64 reader, bool indirect, Span src, Span dst) {
    check(src.memory==dst.memory && src.first<dst.end && dst.first<src.end,"not a conflict");
    const auto stage=indirect ? Stage::Indirect : Stage::Compute;
    const Key read{1,1,1,Kind::Resource},write{1,2,2,Kind::Resource};
    auto old=table(read,src,f), next=table(write,dst,f+1);
    const PassDecl a[]={{"deferred",{{read,stage,false}}}};
    const PassDecl b[]={{"next tile dispatch",{{write,Stage::Compute,true}}}};
    auto prior=PlanFrame(a,old);
    check(ok(prior),"reader refused");
    const auto& p=std::get<FramePlan>(prior);
    auto safe=[&](const Carried& before) {
        auto after=PlanFrame(b,next,{},before);
        check(ok(after),"writer refused");
        const auto& step=std::get<FramePlan>(after).steps.at(0);
        for (const auto& barrier:step.before) {
            if ((barrier.from&Work(stage,false)) && (barrier.to&Work(Stage::Compute,true))) return true;
        }
        return false;
    };
    check(safe(p.after),"missing WAR order for another key");
    check(!safe(Left(p,{},0)),"discarded read still orders the next job");
    auto finished=p.after;
    finished.Finished(Lane::Graphics,f);
    check(!safe(finished),"completed read unexpectedly required a barrier");
    Flights flight;
    auto reserve=[&] {
        auto id=flight.Hold(a,old,flight.Mark());
        auto r=flight.Reserve(id,old);
        check(ok(r),"reservation refused");
        return AtRelease(std::move(std::get<Flights::Going>(r)),Lane::Graphics);
    };
    const auto blocked=[&] {
        const auto m=dst.memory,l=dst.first,h=dst.end;
        return !flight.Claim(m,l,h) && !flight.Claim(m,l,h,Flights::For::Giving);
    };
    {
        auto unsent=reserve();
        check(blocked(),"write to unreleased storage");
    }
    check(!flight.Open(),"cancel before release leaked a hold");
    auto send=reserve();
    const u64 value=10+reader;
    send(value);
    flight.Reached(Lane::Graphics,value-1);
    check(blocked(),"released too soon");
    flight.Reached(Lane::Graphics,value);
    check(!flight.Open() && bool(flight.Claim(dst.memory,dst.first,dst.end)),"retirement failed");
}
int main() {
    std::set<std::tuple<u64,u64,u64,u64,u64>> seen;
    std::set<std::tuple<u64,u64,u64>> writes;
    u64 f,reader,writer,indirect;
    Span a,b;
    while (std::cin>>f>>reader>>writer>>indirect>>a.memory>>a.first>>a.end>>b.memory>>b.first>>b.end) {
        check(f>=1 && f<12 && f!=6 && reader<3 && indirect<=1 && a.first<a.end && b.first<b.end,"invalid row");
        check(seen.emplace(f,reader,writer,a.memory,a.first).second,"duplicate");
        writes.emplace(f,writer,b.first);
        exercise(f,reader,indirect,a,b);
    }
    check(std::cin.eof() && seen.size()==90 && writes.size()==50,"incomplete light11 evidence");
    std::cout<<"PASS 90 prior reads against 50 writes, different keys over shared storage, "
                "omitted handoff controls, cancellation and release\n";
}
