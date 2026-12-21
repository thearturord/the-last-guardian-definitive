// SPDX-License-Identifier: GPL-2.0-or-later
// clang++ -std=c++23 -I. -Ishadps4 tests/m5/binding_state.cpp -o /tmp/binding-state
#include "native/native_vkb_compute.h"
#include "native/binding_trial.h"
#include <cassert>
#include <cstdio>

int main() {
    using namespace binding_trial;
    using Desc=Core::Vkb::Compute::DispatchDesc;
    static unsigned cleared{};
    auto attempt=[](bool fail) {
        Desc d;
        Scratch scratch_owner(d,true);
        assert(d.slots.empty() && d.constants.empty() && d.staging.empty());
        assert(!d.cs.object && !d.args.object && !d.gds_base);
        d.slots.resize(8);
        d.cs.object=99;
        d.constants.assign(32,42);
        d.staging.assign(1024,24);
        auto* slots=d.slots.data();
        Pending active(&d,true);
        active.clear=[](){++cleared;};
        assert(Pending::current==&active && active.desc==&d && active.prepare);
        {
            Desc nested;
            Scratch nested_owner(nested,true);
            Pending reentrant(&nested,true);
            assert(Pending::current==&active && Pending::current->desc!=&nested);
            nested.constants.assign(64,43);
            nested.slots.resize(8);
            assert(nested.slots.data()!=slots && d.constants[0]==42);
        }
        if(fail)return;
        assert(d.staging.size()==1024 && d.staging[1023]==24);
    };
    for(unsigned i=0;i<1000;++i){
        attempt(i%2==0);
        assert(!Pending::current && cleared==i+1);
        auto& retained=Scratch<Desc>::pool();
        assert(retained.constants.empty() && retained.constants.capacity()>=32);
        assert(!retained.cs.object && retained.slots.empty() && retained.staging.empty());
    }
    {
        Desc large;
        Scratch guard(large,true);
        large.constants.resize(65537);
    }
    assert(Scratch<Desc>::pool().constants.capacity()<=65536);
    mode.store(4);
    {
        Layer outer;
        assert(particles);
        mode.store(0);
        {Layer nested; assert(!particles);}
        assert(particles);
    }
    assert(!particles);
    std::puts("PASS 1000 nested/rejected dispatches, storage limits and hint scopes");
}
