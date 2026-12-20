// SPDX-License-Identifier: GPL-2.0-or-later
// Challenge the existing Flights registry with actual observed ranges.
// Treat each interval independently. Completion is simulated here. Results
// do not certify an unobserved writer or the contents of a borrowed buffer.
#include "render_core/flights.h"
#include <iostream>

using namespace render;
int main() {
    const Key key{1,1,1,Kind::Resource};
    const std::vector<PassDecl> plan{{"observed",{{key,Stage::Compute,false,{}}}}};
    u64 allocation, lo, hi, first, last, passed=0, across=0;
    while (std::cin >> allocation >> lo >> hi >> first >> last) {
        if (!allocation || lo>=hi || !first || first>last) return 2;
        Flights registry;
        ResourceTable inputs{{1,1,1}};
        inputs.Set({.resource=key,.content=1,.storage=1,
            .lease=std::make_shared<Backing>(Backing{allocation,lo,hi-lo,1}),
            .provenance=Provenance::EngineImport});
        const auto id=registry.Hold(plan,inputs,registry.Mark());
        auto r=registry.Reserve(id,inputs);
        if (!std::holds_alternative<Flights::Going>(r)) return 3;
        auto& pending=std::get<Flights::Going>(r);
        if (registry.Claim(allocation,lo,hi)) return 4;
        pending.Submitted(Lane::Graphics,first);
        pending.Submitted(Lane::Graphics,last);
        pending.Done();
        registry.Reached(Lane::Compute,last);
        registry.Reached(Lane::Graphics,last-1);
        if (registry.Claim(allocation,hi-1,hi) ||
            registry.Claim(allocation,lo,lo+1,Flights::For::Giving)) return 5;
        if (!registry.Claim(allocation+1,lo,hi)) return 6;
        registry.Reached(Lane::Graphics,last);
        if (!registry.Claim(allocation,lo,hi,Flights::For::Giving)) return 7;
        ++passed;
        across+=last>first;
    }
    if (!std::cin.eof() || !passed || !across) return 8;
    std::cout << "PASS " << passed << " observed intervals, " << across
              << " span multiple submission values, early reuse refused and final reuse admitted\n";
}
