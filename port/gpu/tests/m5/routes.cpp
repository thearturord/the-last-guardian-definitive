// SPDX-License-Identifier: GPL-2.0-or-later
// Exercise the real frame planner on the direct compute-to-draw buffer
// slice. Imported initial contents are a hypothesis, tested both ways.
// No submission signal, timestamp or observed barrier is an input.
#include "render_core/frame_plan.h"
#include <iostream>
#include <set>

using namespace render;
using Names = std::map<u32,u64>;

static ResourceTable ImportedResources(const Names& names, u32 unready, bool pending) {
    ResourceTable table({1,1,1});
    for (auto [id,size] : names) {
        const auto lease = std::make_shared<Backing>(Backing{id,0,size,1});
        table.Set({.resource={1,id,1,Kind::Resource},.content=1,.storage=1,.lease=lease,
                   .ready=id==unready && pending ? Readiness::Pending : Readiness::Ready,
                   .provenance=id==unready ? Provenance::Unknown : Provenance::EngineImport});
    }
    return table;
}

// Keep pass order fixed. Translate all writes into disjoint slices of one
// backing and move a single read between a gap and one selected writer.
// Serial scheduling or an allocation-wide dependency would fail this test.
static bool Probe(std::vector<PassDecl> plan, u32 selected) {
    const auto key=plan.back().uses.front().resource;
    const u32 writers=plan.size()-1;
    const Names names{{key.index,64ull*writers}};
    for (u32 j=0;j<writers;++j) {
        auto& uses=plan[j].uses;
        uses.resize(1);
        uses[0].resource=key;
        uses[0].part={64ull*j,64ull*j+32};
    }
    auto& reads=plan.back().uses;
    reads.resize(1);
    const u64 border=64ull*selected+32;
    for (bool inside : {false,true}) {
        reads[0].part={border-inside,border+32};
        auto built=PlanFrame(plan,ImportedResources(names,0,false));
        auto* graph=std::get_if<FramePlan>(&built);
        if (!graph || graph->needs.size()!=plan.size()) return false;
        for (u32 j=0;j<writers;++j)
            if (!graph->needs[j].after.empty()) return false;
        const auto& deps=graph->needs.back().after;
        if (inside ? deps!=std::vector<u32>{selected+1} : !deps.empty()) return false;
    }
    return true;
}

int main() {
    u32 count, passes=0, edges=0, controls=0, draws[3]{};
    if (!(std::cin>>count) || !count) return 1;
    for (u32 n=0; n<count; ++n) {
        u32 tag,jobs;
        if (!(std::cin>>tag>>jobs) || tag<1 || tag>2 || jobs<2 || jobs>10000) return 2;
        Names names;
        std::vector<PassDecl> plan;
        for (u32 j=0; j<jobs; ++j) {
            u32 id,uses;
            if (!(std::cin>>id>>uses) || !id || !uses) return 3;
            const bool writer=j+1<jobs;
            const bool transfer=id>>31;
            id&=0x7fffffffu;
            if (!id || (transfer && !writer)) return 3;
            PassDecl pass{std::to_string(id),{}};
            while (uses--) {
                u32 key;
                u64 lo,hi;
                if (!(std::cin>>key>>lo>>hi) || !key || key>100000 || lo>=hi) return 4;
                names[key]=std::max(names[key],hi);
                // Vertex is a stand-in for a graphics read. No barrier scopes from
                // this reduced model are used to record real commands.
                pass.uses.push_back({{1,key,1,Kind::Resource},
                    transfer ? Stage::Copy : writer ? Stage::Compute : Stage::Vertex,writer,{lo,hi},writer});
            }
            plan.push_back(std::move(pass));
        }
        auto built=PlanFrame(plan,ImportedResources(names,0,false));
        if (auto* why=std::get_if<Refusal>(&built)) {
            std::cerr << n << ": " << why->detail << '\n';
            return 5;
        }
        const auto& graph=std::get<FramePlan>(built);
        if (graph.steps.size()!=jobs || graph.needs.size()!=jobs || !graph.barriers) return 6;
        // Every selected writer must reach the consumer (possibly through
        // another writer). An incidental serial position is insufficient.
        std::set<u32> needed{jobs};
        for (u32 k=jobs; k; --k) {
            if (!needed.contains(k)) return 7;
            for (u32 p : graph.needs[k-1].after) {
                if (!p || p>=k) return 8;
                needed.insert(p);
            }
        }
        for (bool pending : {false,true}) {
            const auto key=plan.front().uses.front().resource.index;
            auto bad=PlanFrame(plan,ImportedResources(names,key,pending));
            auto* why=std::get_if<Refusal>(&bad);
            if (!why || why->subject.index!=key ||
                why->code!=(pending ? Code::PendingWriter : Code::MissingProducer)) return 9;
            ++controls;
        }
        if (!Probe(plan,(n*37u)%(jobs-1))) return 11;
        ++draws[tag];
        ++passes;
        edges+=jobs-1;
    }
    std::cin>>std::ws;
    if (!std::cin.eof() || !draws[1] || !draws[2]) return 10;
    std::cout << "PASS " << passes << " projected buffer plans (" << draws[1] << " spot, "
              << draws[2] << " camera), " << edges << " writer pairs ordered, " << controls
              << " unpublished or pending inputs refused, " << count << " gap/one-byte overlap controls passed\n";
}
