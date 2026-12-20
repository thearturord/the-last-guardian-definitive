// SPDX-License-Identifier: GPL-2.0-or-later
// Check whether the game's CPU bytes at G-buffer publication can replace
// the later GPU-visible light and probe tables. No device or game required.
#include "scene_replay/dataset.h"
#include <iostream>
using namespace dataset;
int main(int argc, char** argv) {
    Set set;
    if (argc!=2 || !set.Open(argv[1]).empty()) return 2;
    Mapped memory;
    std::vector<Range> ranges;
    for (const auto& r:set.about["base"]["ranges"]) ranges.push_back({r[0],r[1]});
    if (!memory.Reserve(ranges).empty() || !memory.Put(set.Runs(set.about["base"]["runs"]),set.pieces).empty()) return 2;
    std::map<u64,u64> numbers;
    for (auto& f:set.passes) if (f.line["pass"]=="gbuffer") numbers[Set::Order(f.line,"memory_pass")]=f.Number();
    unsigned frames=0, reads=0, errors=0, unavailable=0;
    for (auto& [order,name]:set.memory) {
        if (!memory.Put(set.Runs(name),set.pieces).empty()) return 2;
        if (!numbers.contains(order)) continue;
        const auto n=numbers.at(order);
        if (set.about["whole_frames"].at(frames)["n"]!=n) return 2;
        unsigned total=0;
        for (auto& d:set.whole) {
            if (d.whole.at("frame")!=frames) continue;
            const auto code=std::stoull(d.program,nullptr,16);
            const auto sample=[&](unsigned slot) {
                const auto& b=d.bindings.at(slot);
                const auto bytes=set.Bytes(b.piece);
                if (b.bytes!=bytes.size() || !b.bytes || !b.address) throw std::runtime_error("missing reference");
                bool equal=false;
                const auto miss=memory.Guarded([&]{equal=!std::memcmp(reinterpret_cast<const void*>(b.address),bytes.data(),bytes.size());});
                if (miss || !equal) {
                    if (miss) ++unavailable; else ++errors;
                    std::cout<<"unavailable or changed frame "<<frames<<" program "<<d.program<<" slot "<<slot<<" size "<<b.bytes<<" fault "<<bool(miss)<<"\n";
                }
                ++total;
            };
            if (code==0x63375a84) for (unsigned slot:{2,4,5,7}) sample(slot);
            if (code==0xf3d1253d) sample(2);
        }
        if (total!=5) return 2;
        reads+=total;
        ++frames;
    }
    std::cout<<frames<<" frames, "<<reads<<" table comparisons, "<<errors<<" different, "<<unavailable<<" unavailable\n";
    return frames!=12 || errors ? 1 : unavailable ? 3 : 0;
}
