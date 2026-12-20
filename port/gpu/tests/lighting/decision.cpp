// SPDX-License-Identifier: GPL-2.0-or-later
#include "native/lighting_live/decision.h"
#include <cassert>
#include <thread>
#include <iostream>

using namespace Core::LightingOwn;
int main() {
    // All relative positions of the final authorization, including too late.
    for (int seal=0;seal<=3;++seal) for (int complete=0;complete<=1;++complete)
        for (int ready=0;ready<8;++ready) {
            Decision d;
            for (int i=0;i<3;++i) {
                if (seal==i) assert(d.Seal(complete)==(i==0));
                assert(d.Record(ready&(1<<i))==(seal==0 && complete && (ready&1)));
            }
            assert(!d.Seal(true));
        }
    for (int i=0;i<1000;++i) {
        Decision d;
        bool sealed=false;
        std::thread render([&]{sealed=d.Seal(true);});
        const bool a=d.Record(true),b=d.Record(true),c=d.Record(false);
        render.join();
        assert(a==sealed && b==a && c==a);
    }
    Producers old{},fresh{};
    old.Geometry(99);
    old.Shadow(0);
    old.Shadow(0);
    assert(!old.Ready(99));
    fresh.Geometry(99);
    old.Shadow(1);
    assert(old.Ready(99) && !old.Ready(100) && !fresh.Ready(99));
    old.Geometry(99);
    assert(!old.Ready(99));
    std::cout<<"PASS 64 handoffs, 1000 concurrent decisions, missing, duplicate and old producers\n";
}
