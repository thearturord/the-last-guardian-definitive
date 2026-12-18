// SPDX-License-Identifier: GPL-2.0-or-later
// Independent join. Generate the expected identity from the recorded
// scene objects. Observe the actual device registry owner at dispatch
// and the byte version reaching each consumer, including indirect reads.
#include "shots.h"
#include <iostream>
#include <set>
using namespace lighting;
namespace {
struct Audit {
    unsigned held{},constant{},indirect{},continued{};
    struct Seen { u64 stamp; std::string bytes; };
    std::map<std::pair<bool,u64>,Seen> previous;
    bool Accept(const Pass& p,const Deferred& plan,const dataset::Dispatch& d,const json& rows) {
        const auto& program=*p.program;
        auto& w=d.whole;
        const auto nb=program.buffers.size(), ni=program.images.size();
        if (d.async || d.bindings.size()!=nb+(program.descriptor_words!=0) ||
            w.at("indirect")!=p.indirect || w.at("images").size()!=ni ||
            rows.size()!=nb+ni+p.indirect) return false;
        std::set<std::pair<bool,u32>> slots;
        for (const auto& x:rows) {
            const bool image=x.at(0)=="image";
            const u32 slot=x.at(1);
            const u64 owner=x.at(2),stamp=x.at(3);
            const bool pinned=x.at(4);
            bool write=false;
            std::string before,after;
            if (!slots.emplace(image,slot).second) return false;
            if (image) {
                if (slot>=ni) return false;
                const auto& fact=plan.images[At(program.images[slot])];
                const auto& got=w.at("images").at(slot);
                write=program.images[slot]==Image::SceneColour;
                if (owner!=fact.texture || owner!=got.at("texture") ||
                    fact.view!=got.at("view") || write!=got.at("written")) return false;
                before=got.at("before").get<std::string>();
                after=write ? got.at("after").get<std::string>() : before;
            } else {
                if (x.at(0)!="buffer") return false;
                const bool args=p.indirect && slot==d.bindings.size();
                if (!args && slot>=nb) return false;
                const Buffer b=args ? Buffer::Arguments : program.buffers[slot];
                const auto& fact=plan.buffers[At(b)];
                if (args) {
                    const auto prev=previous.find({false,owner});
                    if (prev==previous.end() || prev->second.stamp!=stamp || fact.owner!=owner ||
                        u64(p.arguments)+12>fact.bytes || !pinned) return false;
                    ++indirect; ++held;
                    continue;
                }
                const auto& got=d.bindings[slot];
                write=(program.writes>>slot)&1;
                if (got.written!=write || got.bytes!=fact.bytes) return false;
                if (b==Buffer::TileConstants || b==Buffer::ViewConstants || b==Buffer::LightConstants) {
                    // CPU constants are frozen separately by the native planner.
                    if (pinned || owner || stamp || write) return false;
                    ++constant;
                    continue;
                }
                if (got.address!=fact.address || owner!=fact.owner) return false;
                after=got.piece.Text();
                before=write ? w.at("written_before").at(slot).get<std::string>() : after;
            }
            if (!owner || !pinned || before.empty() || after.empty()) return false;
            auto [i,fresh]=previous.try_emplace({image,owner},Seen{stamp,after});
            if (!fresh) {
                if (i->second.bytes!=before || (!write && i->second.stamp!=stamp)) return false;
                i->second={stamp,after};
                ++continued;
            }
            ++held;
        }
        return true;
    }
};
}
int main(int argc,char** argv) {
    Set set;
    if (argc!=2 || !set.Open(argv[1]).empty()) return 2;
    replay::Mapped memory;
    const auto frames=Read(set,memory);
    if (bad || frames.size()!=12) return 2;
    unsigned held=0,constant=0,indirect=0,continued=0,broken=0,unsafe=0;
    for (const auto& f:frames) {
        const auto result=Plan(f.facts);
        if (!render::ok(result)) return 3;
        const auto& plan=std::get<Deferred>(result);
        if (plan.passes.size()!=6) return 4;
        for (auto reach : {Reach::Lighting, Reach::Tiles}) {
            if (!render::ok(Plan(f.facts,reach))) return 8;
            auto reject=[&](auto change,const char* why) {
                Facts bad=f.facts;
                change(bad);
                if (render::ok(Plan(bad,reach))) {
                    std::fprintf(stderr,"FAIL accepted %s, reach=%d\n",why,int(reach));
                    ++unsafe;
                }
            };
            reject([](Facts& x){std::swap(x.programs[2],x.programs[3]);},"exchanged tile lists");
            reject([](Facts& x){x.programs[9]=x.tile_programs[0];},"tile clear as ambient");
            reject([](Facts& x){x.buffers[At(Buffer::TileLists)].bytes=4;},"short list");
            reject([](Facts& x){x.buffers[At(Buffer::TileProbes)].bytes=4;},"short probes");
            reject([](Facts& x){x.buffers[At(Buffer::Arguments)].bytes=0;},"no arguments");
            reject([](Facts& x){x.buffers[At(Buffer::Lights)].bytes=16;},"short lights");
            reject([](Facts& x){x.buffers[At(Buffer::Spots)].bytes=4;},"short spot table");
            reject([](Facts& x){x.buffers[At(Buffer::Spots)].address=~u64{}-15;},"wrapped range");
        }
        Audit audit;
        for (const auto& p:plan.passes) {
            auto* d=f.Of(*p.program);
            if (!d) return 5;
            const auto& rows=d->whole.at("device_borrow").at("rows");
            for (std::size_t k=0;k<rows.size();++k) {
                auto wrong=rows;
                wrong[k][2]=rows[k][2].get<u64>()+1;
                if (Audit(audit).Accept(p,plan,*d,wrong)) return 6;
                ++broken;
            }
            if (!audit.Accept(p,plan,*d,rows)) {
                std::cerr<<"FAIL frame "<<f.n<<" program "<<d->program<<"\n";
                return 1;
            }
        }
        held+=audit.held; constant+=audit.constant; indirect+=audit.indirect; continued+=audit.continued;
    }
    if (unsafe) return std::fprintf(stderr,"FAIL accepted %u unsafe dispatch inputs\n",unsafe),9;
    std::puts("PASS 192 wrong role or range inputs refused");
    if (held!=732 || constant!=96 || indirect!=24 || !continued || broken!=828) return 7;
    std::printf("PASS 72 jobs, %u held, %u constants, %u indirect, %u repeated contents, %u substituted owners refused\n",
                held,constant,indirect,continued,broken);
}
