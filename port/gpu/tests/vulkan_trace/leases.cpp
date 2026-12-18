// SPDX-License-Identifier: GPL-2.0-or-later
// Drive real Flights with submitted byte ranges. Timeline completions and
// CPU overwrite attempts are simulated, never inferred from trace timestamps.
#include "render_core/release_value.h"
#include <iostream>
#include <fstream>
#include <stdexcept>
using namespace render;
using Slice = std::array<u64,3>;
static void check(bool result, const char* message) {
    if (!result) throw std::runtime_error(message);
}

int main(int argc, char** argv) {
    std::array<std::vector<Slice>,12> frames;
    unsigned f;
    Slice r;
    while (std::cin >> f >> r[0] >> r[1] >> r[2]) {
        check(f<frames.size() && r[0] && r[1]<r[2], "invalid slice");
        frames[f].push_back(r);
    }
    check(std::cin.eof(),"invalid trace");
    std::array<std::vector<Slice>,12> uploads;
    check(argc<=2,"unexpected arguments");
    if (argc==2) {
        std::ifstream input(argv[1]);
        check(input.good(),"missing destination trace");
        while (input >> f >> r[0] >> r[1] >> r[2]) {
            check(f<uploads.size() && r[0] && r[1]<r[2], "invalid destination");
            uploads[f].push_back(r);
        }
        check(input.eof(),"invalid destination trace");
    }
    unsigned protectedCopies=0, copies=0;
    Flights flight;
    unsigned slices=0, overlaps=0, released=0;
    for (unsigned n=0;n<frames.size();++n) {
        check(!frames[n].empty(),"empty frame");
        ResourceTable table{{1,n+1,1}};
        std::vector<PassDecl> plan{{"borrowed inputs"}};
        unsigned slot=0;
        for (auto [mem,lo,hi]:frames[n]) {
            Key k{1,++slot,1,Kind::Resource};
            table.Set({.resource=k,.content=n+1,.storage=1,
                       .lease=std::make_shared<Backing>(Backing{mem,lo,hi-lo,1}),
                       .provenance=Provenance::EngineImport});
            plan.front().uses.push_back({k,Stage::Compute,false,{}});
            ++slices;
        }
        // An independent writer proposing the next set of ranges must wait
        // exactly where they overlap the previous still-pending submission.
        for (auto [mem,lo,hi]:frames[n]) {
            bool busy=false;
            if (n) for (auto [m,l,h]:frames[n-1])
                busy |= m==mem && l<hi && lo<h;
            overlaps+=busy;
            check(bool(flight.Claim(mem,lo,hi))!=busy,"wrong previous-frame protection");
        }
        // Offer the observed transfer destinations as hypothetical CPU
        // writes while the previous sample is outstanding, then after it retires.
        if (argc==2) check(!uploads[n].empty(),"missing upload sample");
        for (auto [mem,lo,hi]:uploads[n]) {
            bool busy=false;
            if (n) for (auto [m,l,h]:frames[n-1])
                busy |= m==mem && l<hi && lo<h;
            ++copies;
            protectedCopies+=busy;
            check(bool(flight.Claim(mem,lo,hi))!=busy,"wrong upload protection");
        }
        if (n) flight.Reached(Lane::Graphics,n);
        for (auto [mem,lo,hi]:uploads[n])
            check(bool(flight.Claim(mem,lo,hi)),"upload blocked after completion");
        for (auto [mem,lo,hi]:frames[n]) {
            auto mark=flight.Mark();
            { auto write=flight.Claim(mem,hi-1,hi);
              check(bool(write),"available tail byte blocked"); }
            auto stale=flight.Hold(plan,table,mark);
            check(!ok(flight.Reserve(stale,table)),"late tail write missed");
            flight.Cancel(stale);
        }
        auto id=flight.Hold(plan,table,flight.Mark());
        auto use=flight.Reserve(id,table);
        check(ok(use),"clean reservation refused");
        auto& token=std::get<Flights::Going>(use);
        auto release=AtRelease(std::move(token),Lane::Graphics);
        flight.Cancel(id); // a cancellation racing the held recording
        for (auto [mem,lo,hi]:frames[n]) {
            check(!flight.Claim(mem,lo,lo+1),"overwrite before game release");
            check(!flight.Claim(mem,hi-1,hi,Flights::For::Giving),"reuse before game release");
        }
        release(n+1);
        for (auto [mem,lo,hi]:frames[n]) {
            check(!flight.Claim(mem,lo,lo+1),"overwrite before completion");
            check(!flight.Claim(mem,hi-1,hi,Flights::For::Giving),"reuse before completion");
        }
    }
    flight.Reached(Lane::Graphics,frames.size());
    check(flight.Open()==0 && overlaps>0,"missing pressure or leaked reservation");
    for (const auto& frame:frames) for (auto [mem,lo,hi]:frame) {
        check(bool(flight.Claim(mem,lo,hi,Flights::For::Giving)),"held after completion");
        ++released;
    }
    if (argc==2) {
        check(protectedCopies>0,"no upload pressure");
        std::cout<<"PASS "<<copies<<" upload probes, "<<protectedCopies<<" blocked while pending, all allowed after completion\n";
    }
    std::cout<<"PASS "<<slices<<" borrowed slices protected before and after simulated release, "<<overlaps
             <<" next-sample conflicts blocked, "<<released<<" released after simulated completion\n";
}
