// SPDX-License-Identifier: GPL-2.0-or-later
#include "frame_passes/cascade_graph.h"
#include "render_core/flights.h"
#include <algorithm>
#include <fstream>
#include <iostream>
#include <stdexcept>

namespace {
using namespace frame_passes;
using namespace render;
using enum CascadeOp;
using enum CascadeInputs::Cache;

unsigned checks=0;
#define CHECK(test) do { ++checks; if (!(test)) throw std::runtime_error(std::to_string(__LINE__)+" " #test); } while(0)
constexpr Key key(unsigned n) { return {1,n,1,Kind::Resource}; }
constexpr Key sun=key(1);
ResourceState image(Key k, u32 layers=1) {
    return {k,7,2,std::make_shared<Backing>(Backing{k.index,0,65536,2}),Readiness::Ready,0,true,
            Provenance::EngineImport,Owner::Borrowed,64,64,126,1,layers};
}
struct Case {
    CascadeInputs in{4,true,true,{{{false,false,true,Absent},{true,true,false,Ready}}}};
    CascadeBindings b{sun,{sun,2,7,4},{key(2),key(3)},8,{}};
    ResourceTable table{{1,4,3}};
    Case() {
        table.Set(image(sun,4));
        for (u32 i=2;i<=4;++i) table.Set(image(key(i)));
        for (auto& list:b.batches) list=std::vector<PassUse>{{key(4),Stage::Pixel}};
    }
    Result<CascadeStage> declare() const { return DeclareCascades(in,b,table); }
};
void sequences() {
    // Enumerate the two far decisions independently of CascadeRequests,
    // including the no-cache branch with the cached shader flag still on.
    unsigned cases=0;
    for (unsigned count=2;count<=4;++count)
    for (unsigned flags=0;flags<256;++flags)
    for (unsigned lists=0;lists<16;++lists) {
        const bool near=flags&1, range=flags&2;
        CascadeInputs in{count,near,range};
        CascadeProgram expected;
        unsigned clear=3, draw=near ? (range ? 3 : 2) : 0, cached=0;
        expected.Add(near ? ClearOne : ClearZero,0);
        expected.Add(near ? ClearOne : ClearZero,1);
        for (unsigned i=2;i<count;++i) {
            unsigned f=flags>>(2+3*(i-2));
            in.far[i-2]={bool(f&1),bool(f&2),true,f&4 ? Ready : Absent};
            if (!(f&1)) continue;
            if ((f&6)==6) expected.Add(Restore,i);
            else {
                expected.Add(ClearOne,i);
                draw|=1u<<i;
                clear|=1u<<i;
                if (f&2) cached|=1u<<i;
            }
        }
        for (unsigned i=0;i<count;++i) if (draw & (1u<<i)) {
            expected.Add(SetTarget,i);
            if (!(lists & (1u<<i))) continue;
            expected.Add(Constants,i);
            expected.Add(ZPass,i,bool(cached & (1u<<i)));
        }
        for (unsigned i=0;i<count;++i) if (clear & (1u<<i)) expected.Add(Decompress,i);
        auto plan=PlanCascades(in);
        CHECK(plan && !expected.overflow && Sequence(*plan,lists)==expected);
        ++cases;
    }
    std::cout<<cases<<" ordered S1 cases\n";
}
void declarations() {
    Case c;
    auto stage=std::get<CascadeStage>(c.declare());
    CHECK(stage.initialized==15 && stage.passes.size()==5);
    CHECK(stage.passes[0].uses.back().stage==Stage::Copy);
    CHECK(stage.passes[2].uses.front().resource==key(3));
    CHECK(stage.passes[2].uses.back().part.layer==3);
    CHECK(stage.passes[3].uses.back().keeps);
    auto passes=stage.passes;
    passes.push_back({"S11",{stage.Sample(Stage::Pixel).value()}});
    auto plan=std::get<FramePlan>(PlanFrame(passes,c.table));
    auto deps=plan.needs.back().after;
    std::sort(deps.begin(),deps.end());
    CHECK((deps==std::vector<u32>{3,4,5}));
    CHECK(plan.needs[3].after==std::vector<u32>{1});
    CHECK(plan.needs[4].after==std::vector<u32>{2});
    const auto reject=[](auto change) {
        Case x;
        change(x);
        CHECK(!ok(x.declare()));
    };
    reject([](Case& x){x.b.history.validLayers=8;});
    reject([](Case& x){x.b.history.content++;});
    reject([](Case& x){x.b.history.storage++;});
    reject([](Case& x){x.b.history.key.generation++;});
    reject([](Case& x){x.table.Restamp({2,1,1});});
    reject([](Case& x){x.b.fullRestore=0;});
    reject([](Case& x){x.in.far[1].texture=Pending;});
    reject([](Case& x){x.b.batches[0].reset();});
    reject([](Case& x){x.b.batches[1]->front().write=true;});
    reject([](Case& x){auto r=image(sun,4);r.owner=Owner::Scratch;x.table.Set(r);});
    reject([](Case& x){auto r=image(key(3));r.width=128;x.table.Set(r);});
    reject([](Case& x){auto r=image(key(3));r.ready=Readiness::Pending;x.table.Set(r);});
    reject([](Case& x){auto r=image(key(3));r.lease.reset();x.table.Set(r);});
    reject([](Case& x){x.table.Set(image(sun,2));});
    auto alias=image(key(3));
    alias.lease=c.table.Find(sun)->lease;
    c.table.Set(alias);
    CHECK(!ok(PlanFrame(passes,c.table)));
    c=Case{};
    c.b.batches[1]->clear();
    CHECK(std::get<CascadeStage>(c.declare()).passes.size()==4);
    c.in.count=2;
    auto fresh=image(sun,4);
    fresh.content=0;
    c.table.Set(fresh);
    auto two=std::get<CascadeStage>(c.declare());
    CHECK(two.initialized==3);
    CHECK(!two.Sample(Stage::Compute));
    CHECK(!two.Sample(Stage::DepthTarget,0,2));
    CHECK(!two.Sample(Stage::Compute,0,5));
    two.passes.push_back({"array read",{{sun,Stage::Compute}}});
    CHECK(!ok(PlanFrame(two.passes,c.table))); // inactive layers are not initialized
    two.passes.back().uses.front()=two.Sample(Stage::Compute,0,2).value();
    CHECK(ok(PlanFrame(two.passes,c.table)));
    two.passes.erase(two.passes.begin());
    CHECK(!ok(PlanFrame(two.passes,c.table))); // sparse Z cannot initialize layer zero
    c.in.count=0;
    CHECK(std::get<CascadeStage>(c.declare()).passes.empty());
    CHECK(!std::get<CascadeStage>(c.declare()).Sample(Stage::Compute));
    c.table.Set(image(sun,4));
    c.b.history.validLayers=15;
    CHECK(std::get<CascadeStage>(c.declare()).Sample(Stage::Compute).has_value());
    c.b.history.storage++;
    CHECK(!std::get<CascadeStage>(c.declare()).Sample(Stage::Compute));
}
void lifetimes() {
    Case c;
    // Projection of the cave's shadow uses. The same image occurs in two
    // masks around compute and can be bound again in later indexed draws.
    auto a=key(5), b=key(6);
    c.table.Set(image(a));
    c.table.Set(image(b));
    Case inactive=c;
    inactive.in.count=0;
    inactive.b.history.validLayers=15;
    const auto sample=std::get<CascadeStage>(inactive.declare()).Sample(Stage::Compute).value();
    std::vector<PassDecl> p;
    for (auto h:{a,b}) {
        p.push_back({"spot clear",{{h,Stage::Copy,true}}});
        p.push_back({"spot depth",{{h,Stage::DepthTarget,true,{},true}}});
    }
    const PassDecl mask{"mask",{{a,Stage::Pixel},{b,Stage::Pixel}}};
    p.push_back(mask);
    p.push_back({"array compute",{sample},true});
    p.push_back({"fog",{{a,Stage::Compute},{b,Stage::Compute}},true});
    p.push_back({"all",{sample,{a,Stage::Compute},{b,Stage::Compute}},true});
    p.push_back(mask);
    p.push_back({"late set",{{a,Stage::Pixel},{b,Stage::Pixel},{sun,Stage::Pixel}}});
    auto prev=std::get<FramePlan>(PlanFrame(p,c.table,{true,true}));
    CHECK(prev.steps.size()==p.size());
    CHECK(prev.uses[7].front().lane==Lane::Compute);
    auto next=c.table;
    next.Restamp({1,5,4});
    auto write=std::get<CascadeStage>(c.declare()).passes;
    write.insert(write.end(),p.begin(),p.begin()+4);
    const auto later=std::get<FramePlan>(PlanFrame(write,next,{},prev.after));
    CHECK(later.steps.front().waits_frame==4);
    auto done=prev.after;
    done.Finished(Lane::Compute,4);
    auto ready=std::get<FramePlan>(PlanFrame(write,next,{},done));
    CHECK(ready.steps.front().waits_frame==0);
    // A compute step may run ahead of an earlier declaration on graphics.
    // Check both sides of every cut in actual schedule order.
    bool arrayRead=false;
    for (std::size_t n=0;n<=prev.steps.size();++n) {
        auto prefix=std::get<FramePlan>(PlanFrame(write,next,{},Left(prev,{},n)));
        CHECK(prefix.steps.front().waits_frame==(arrayRead ? 4u : 0u));
        if (n==prev.steps.size()) break;
        const auto& step=prev.steps[n];
        if (step.lane==Lane::Compute && (step.pass==5 || step.pass==7)) arrayRead=true;
    }
    // A different key for an overlapping suballocation must also wait.
    auto alias=image(key(8));
    alias.lease=std::make_shared<Backing>(Backing{1,65535,65536,2});
    next.Set(alias);
    const std::vector<PassDecl> replacement{{"replacement",{{key(8),Stage::Copy,true}}}};
    CHECK(std::get<FramePlan>(PlanFrame(replacement,next,{},prev.after)).steps[0].waits_frame==4);
    alias.lease=std::make_shared<Backing>(Backing{1,65536,65536,3});
    alias.storage=3;
    next.Set(alias);
    CHECK(std::get<FramePlan>(PlanFrame(replacement,next,{},prev.after)).steps[0].waits_frame==0);

    Flights flights;
    auto id=flights.Hold(p,c.table,flights.Mark());
    auto token=std::get<Flights::Going>(flights.Reserve(id,c.table));
    token.Submitted(Lane::Graphics,10);
    token.Submitted(Lane::Compute,11);
    token.Done();
    flights.Reached(Lane::Graphics,10);
    CHECK(!flights.Claim(1,0,1));
    CHECK(!flights.Claim(5,65535,65536,Flights::For::Giving));
    CHECK(flights.Claim(5,65536,65537).has_value());
    flights.Reached(Lane::Compute,11);
    CHECK(flights.Claim(1,0,1).has_value());
    CHECK(!flights.Open());
    for (unsigned fault=0;fault<4;++fault) {
        id=flights.Hold(write,next,flights.Mark());
        auto changed=next;
        auto r=*changed.Find(sun);
        if (!fault) r.width=r.height=128;
        if (fault==1) changed.Restamp({2,1,1});
        if (fault==2) ++r.content;
        if (fault==3) {auto claimed=flights.Claim(1,0,1);CHECK(claimed.has_value());}
        changed.Set(r);
        CHECK(!ok(flights.Reserve(id,changed)));
        flights.Cancel(id);
    }
    CHECK(!flights.Open());
}
}
// The capture includes active layers before the late camera snapshots.
// Compare the command topology for the *observed* refresh set. No assertion
// about unpublished camera decisions, hidden casters or actual depth values.
void captured(const char* path) {
    std::ifstream input(path);
    CHECK(input.good());
    u64 seq{},sub{},handle{},last{},array{},start{},previous{};
    std::string kind,op;
    unsigned windows=0, splits=0, reads=0, spanning=0, draws=0, refreshed=0, loads=0;
    std::vector<std::pair<std::string,u64>> runs;
    std::array<unsigned,4> count{};
    Carried before;
    // Keep distinct writer cuts, then the last possible reader. This
    // recording is single-queue. Submission numbers are simulated
    // completion values, not evidence that the game signalled anything.
    std::vector<u64> writes;
    u64 lastReader=0;
    unsigned boundaries=0, laterReaders=0;
    Case fixture;
    auto depth=image(sun,4);
    depth.content=0;
    fixture.table.Set(depth);
    const std::vector<PassDecl> init{{"initialize",{{sun,Stage::Copy,true}}}};
    const auto finish=[&] {
        if (!start) return;
        ++windows;
        // All four layers are retained conservatively. The trace cannot
        // distinguish an inactive far layer from one preserved by S1.
        fixture.table.Restamp({1,1+windows,1});
        fixture.b.history={sun,depth.storage,depth.content,15};
        for (unsigned i=2;i<4;++i)
            fixture.in.far[i-2]={bool(refreshed & (1u<<i)),false,true,Absent};
        auto stage=std::get<CascadeStage>(fixture.declare());
        std::vector<PassDecl> passes;
        std::size_t next=0;
        bool split=false;
        for (const auto& decl:stage.passes) {
            const auto& u=decl.uses.back();
            const auto expected=std::string(u.keeps ? "draw" : "one")+std::to_string(u.part.layer);
            CHECK(next<runs.size() && runs[next].first==expected);
            passes.push_back(decl);
            ++next;
            if (next<runs.size() && runs[next].first==expected) {
                CHECK(u.keeps && runs[next-1].second!=runs[next].second);
                ++splits;
                passes.push_back(decl);
                ++next;
            }
            if (runs[next-1].second!=start) split=true;
        }
        spanning+=split;
        CHECK(next==runs.size());
        CHECK(reads>0);
        if (loads) passes.push_back({"mask",{stage.Sample(Stage::Pixel).value()}});
        passes.push_back({"compute",{stage.Sample(Stage::Compute).value()}});
        auto plan=std::get<FramePlan>(PlanFrame(passes,fixture.table,{},before));
        CHECK(plan.steps.size()==passes.size());
        for (unsigned i=0;i<plan.steps.size();++i) CHECK(plan.steps[i].pass==i);
        if (split) {
            std::size_t cut=0;
            while (cut<runs.size() && runs[cut].second==start) ++cut;
            CHECK(cut && cut<runs.size());
            // An unsubmitted second half cannot advertise a completed layer.
            const auto sent=Left(plan,before,cut);
            const auto& pending=passes[cut].uses.back();
            CHECK(pending.keeps);
            CHECK(std::none_of(sent.uses.begin(),sent.uses.end(),[&](const CarriedUse& u) {
                return u.resource==sun && u.frame==fixture.table.Stamp().frame && u.write &&
                       u.keeps && u.part==pending.part;
            }) == (runs[cut-1].first!=runs[cut].first));
        }
        CHECK(!writes.empty() && lastReader>=writes.back());
        if (lastReader>writes.back()) ++laterReaders;
        // Give up the rest before the first submit, at every writer
        // split, and finally after handing the image to its consumers.
        const auto boundary=[&](std::size_t sent, bool readers) {
            Flights flights;
            const auto id=flights.Hold(passes,fixture.table,flights.Mark());
            auto permit=std::get<Flights::Going>(flights.Reserve(id,fixture.table));
            const auto storage=depth.lease->allocation;
            for (std::size_t i=0;i<sent;++i) {
                permit.Submitted(Lane::Graphics,writes[i]);
                flights.Cancel(id); // a cancellation cannot take back queued work
                CHECK(!flights.Claim(storage,0,1));
            }
            if (readers) {
                permit.Submitted(Lane::Graphics,lastReader);
                if (lastReader>writes.back()) {
                    flights.Reached(Lane::Graphics,writes.back());
                    CHECK(!flights.Claim(storage,0,1,Flights::For::Giving));
                }
            }
            permit.Done();
            const auto until=readers?lastReader:(sent?writes[sent-1]:0);
            if (until) {
                flights.Reached(Lane::Graphics,until-1);
                CHECK(!flights.Claim(storage,0,1));
                CHECK(!flights.Claim(storage,65535,65536,Flights::For::Giving));
                CHECK(flights.Claim(storage,65536,65537).has_value());
                flights.Reached(Lane::Graphics,until);
            }
            CHECK(!flights.Open());
            CHECK(flights.Claim(storage,0,65536,Flights::For::Giving).has_value());
            ++boundaries;
        };
        for (std::size_t i=0;i<=writes.size();++i) boundary(i,false);
        boundary(writes.size(),true);
        writes.clear();
        lastReader=0;
        before=std::move(plan.after);
        depth.content++;
        fixture.table.Set(depth);
        runs.clear();
        refreshed=reads=loads=0;
    };
    while (input>>seq>>sub>>handle>>kind>>op) {
        CHECK(seq>=last);
        last=seq;
        // Require an explicit four-layer clear marker in the export.
        if (kind=="array-zero") {
            CHECK(!array && !windows);
            array=handle;
            before=std::get<FramePlan>(PlanFrame(init,fixture.table)).after;
            depth.content=1;
            fixture.table.Set(depth);
            continue;
        }
        if (handle!=array) continue;
        if (kind=="one0") {
            finish();
            start=sub;
        }
        if (kind=="compute" || kind=="set" || kind=="sample") {
            if (start) {
                CHECK(sub>=lastReader && !writes.empty() && sub>=writes.back());
                lastReader=sub;
                ++reads;
                loads+=kind=="sample";
            }
            continue;
        }
        CHECK(start && !reads && (kind.starts_with("one") || kind.starts_with("draw")));
        CHECK(writes.empty() || sub>=writes.back());
        if (writes.empty() || writes.back()!=sub) writes.push_back(sub);
        const auto layer=unsigned(kind.back()-'0');
        CHECK(layer<4);
        if (kind.starts_with("one")) {
            CHECK(!(refreshed & (1u<<layer)));
            refreshed|=1u<<layer;
            ++count[layer];
        } else {
            CHECK(op=="DrawIndexed");
            ++draws;
        }
        if (runs.empty() || runs.back().first!=kind || previous!=sub) runs.emplace_back(kind,sub);
        previous=sub;
    }
    CHECK(input.eof());
    finish();
    // light11 only. Avoid accepting truncated input as a smaller sample.
    CHECK((count==std::array<unsigned,4>{208,208,6,1}));
    CHECK(windows==208 && draws==43655 && spanning==22 && splits==16);
    CHECK(laterReaders>0);
    std::cout<<boundaries<<" reservation cuts, "<<laterReaders<<" readers in later submissions\n";
    std::cout<<windows<<" captured refresh groups, "<<draws<<" depth draws, "
             <<spanning<<" groups span submissions, "<<splits<<" split layers\n";
}
int main(int argc,char** argv) try {
    sequences();
    declarations();
    lifetimes();
    if (argc>1) captured(argv[1]);
    std::cout<<"PASS "<<checks<<" checks\n";
} catch (const std::exception& e) {
    std::cerr<<"FAIL "<<e.what()<<'\n';
    return 1;
}
