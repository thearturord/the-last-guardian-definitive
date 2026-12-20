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
        // Replay cancellation before reservation, under a changed load and
        // under a changed extent without a generation change.
        const auto cancelled=registry.Hold(plan,inputs,registry.Mark());
        registry.Cancel(cancelled);
        const auto refused=[&](auto ticket,const ResourceTable& now,Code code) {
            auto attempt=registry.Reserve(ticket,now);
            const auto* why=std::get_if<Refusal>(&attempt);
            return why && why->code==code;
        };
        if (registry.Open() || !refused(cancelled,inputs,Code::Cancelled)) return 9;
        ResourceTable loaded{{2,1,1}};
        loaded.Set(*inputs.Find(key));
        const auto stale=registry.Hold(plan,inputs,registry.Mark());
        if (!refused(stale,loaded,Code::WrongEpoch)) return 10;
        registry.Cancel(stale);
        auto image=*inputs.Find(key);
        image.image=true;
        image.width=image.height=2048;
        ResourceTable original{{1,1,1}}, resized{{1,1,1}};
        original.Set(image);
        image.width=image.height=1024;
        resized.Set(image);
        for (auto* initial:{&original,&resized}) {
            const auto held=registry.Hold(plan,*initial,registry.Mark());
            if (!refused(held,initial==&original?resized:original,Code::Stale)) return 11;
            registry.Cancel(held);
        }
        if (registry.Open()) return 12;
        const auto id=registry.Hold(plan,inputs,registry.Mark());
        auto r=registry.Reserve(id,inputs);
        if (!std::holds_alternative<Flights::Going>(r)) return 3;
        auto& pending=std::get<Flights::Going>(r);
        if (registry.Claim(allocation,lo,hi)) return 4;
        pending.Submitted(Lane::Graphics,first);
        registry.Cancel(id);
        if (!registry.Open() || registry.Claim(allocation,lo,hi)) return 13;
        pending.Submitted(Lane::Graphics,last);
        pending.Done();
        registry.Cancel(id);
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
              << " span multiple submission values, pending cancellation, reload and resize checked, early reuse refused and final reuse admitted\n";
}
