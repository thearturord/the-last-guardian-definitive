// SPDX-License-Identifier: GPL-2.0-or-later
// Independent of draw lists and Vulkan. Emit the ring identities of the two
// published blocks from each camera material at the scene hand-off.
#include "scene_replay/dataset.h"
#include "scene_replay/guest.h"
#include "geometry_live/reader.h"
#include <iostream>
#include <set>

int main(int argc,char** argv) {
    using namespace Core::NativeGuest;
    const bool late=argc==3 && std::string_view(argv[2])=="--after";
    if (argc!=2 && !late && argc!=4) return 2;
    std::map<u64,std::set<u64>> probes;
    if (argc==4) {
        if (std::string_view(argv[2])!="--physical") return 2;
        std::ifstream input(argv[3]);
        u64 frame,addr;
        while (input>>frame>>addr) probes[frame].insert(addr);
        if (!input.eof() || probes.size()!=12) return 1;
    }
    dataset::Set set;
    if (auto e=set.Open(argv[1]); !e.empty()) return std::cerr<<e<<'\n',1;
    std::map<u64,const dataset::Frame*> at;
    for (auto& f:set.passes) if (f.line.value("pass","")=="gbuffer")
        if (!at.emplace(dataset::Set::Order(f.line,late?"memory_pass":"memory_batches"),&f).second) return 1;
    replay::Mapped memory;
    g_image_base=set.about["image_base"];
    std::vector<replay::Range> ranges;
    for (const auto& r:set.about["base"]["ranges"]) ranges.push_back({r[0],r[1]});
    if (auto e=memory.Reserve(ranges); !e.empty()) return std::cerr<<e<<"\n",1;
    if (!memory.Put(set.Runs(set.about["base"]["runs"]),set.pieces).empty()) return 1;
    unsigned n=0;
    for (auto& [order,runs]:set.memory) {
        if (!memory.Put(set.Runs(runs),set.pieces).empty()) return 1;
        if (!probes.empty()) {
            for (const auto& [frame,addresses]:probes) for (auto addr:addresses) {
                if (addr>~u64{}-160 || !memory.Holds(addr,160)) continue;
                std::cout<<order<<' '<<frame<<' '<<addr<<' ';
                for (u64 k=0;k<160;++k) std::printf("%02x",unsigned(R<u8>(addr+k)));
                std::puts("");
            }
            continue;
        }
        if (!at.contains(order)) continue;
        auto& f=*at.at(order);
        if (f.Number()!=n++) return 1;
        geometry::live::Facts facts;
        facts.frame=f.Number()+1;
        bool good=false;
        auto fault=memory.Guarded([&]{
            Core::GeometryLive::ReadAtCull(f.line["scene"],f.line["view"],facts);
            Core::GeometryLive::ReadAtBatches(f.line["frame_view"],facts);
            for (const auto& [id,s]:facts.surfaces) {
                const auto obj=R<u64>(id+0x38);
                if (!obj) continue;
                const auto slot=R<u32>(obj+0x440)*0xb0ull;
                for (int j=0;j<2;++j) {
                    const auto& block=j?s.values.second:s.values.constants;
                    if (block.empty()) continue;
                    auto b=R<u64>(obj+slot+(j?0x2d0:0xc0));
                    if (!b) return;
                    auto p=R<u64>(b+0x60)&0xffffffffffull;
                    std::cout<<f.Number()<<' '<<id<<' '<<j<<' '<<p<<' ';
                    for (std::size_t k=0;k<block.size();++k) {
                        auto v=R<u8>(p+k);
                        if (v!=block[k]) return;
                        std::printf("%02x",unsigned(v));
                    }
                    std::puts("");
                }
            }
            good=true;
        });
        if (fault || !good) return std::cerr<<"incomplete frame "<<f.Number()<<'\n',1;
    }
    return !probes.empty() || n==12 ? 0 : 1;
}
