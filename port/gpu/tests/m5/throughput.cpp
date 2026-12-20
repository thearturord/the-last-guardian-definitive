// SPDX-License-Identifier: GPL-2.0-or-later
#include "render_core/side_lane.h"
#include "frame_passes/particle_plan.h"
#include <cassert>
#include <cstdio>
#include <random>
#include <thread>

int main() {
    render::LaneGate gate;
    unsigned checks=0;
    auto matrix=[&](bool passed) {
        for(int i=0;i<16;++i) {
            assert(gate.AllowsSeal(i&1,i&2,i&4,i&8)==(passed && i==3));
            ++checks;
        }
    };
    matrix(false);
    assert(gate.Begin());
    matrix(false);
    gate.End(true,true);
    matrix(true);
    gate.Fault();
    matrix(false);
    using namespace frame_passes::transparency;
    std::mt19937 r(100);
    for(unsigned n=0;n<640;++n) {
        ParticlePlan task;
        auto& v=task.values;
        v.view.flags=r()%16;
        for(unsigned i=0;i<n%72;++i) {
            Emitter e{};
            e.id=i+1;e.model=501+i;e.category=9+r()%2;
            e.priority=float(r()%3);
            e.special=n%27==1 && !i;
            for(unsigned k=0;k<4;++k) {
                Part p{};
                p.primitive=i+900;p.material=i+100;p.start=r()%4096;
                p.count=r()%24;p.regular=4;p.polygon=7;p.usePolygon=r()%2;
                p.blend=1+r()%2;p.materialFlags=(r()%3)*0x200;
                e.parts.push_back(p);
            }
            v.rank.emplace(e.id,i);
            v.emitters.push_back(std::move(e));
        }
        auto expected=Schedule(v.view,v.emitters);
        std::shuffle(v.emitters.begin(),v.emitters.end(),r);
        std::shared_ptr<const Plan> first;
        std::thread worker([&]{first=task.Resolve();});
        auto second=task.Resolve();
        worker.join();
        assert(task.ready && first==second && second==task.Resolve());
        assert(bool(expected)==bool(first) && (!first || *first==*expected));
    }
    std::printf("%u gate cases, 640 concurrent particle plans PASS\n",checks);
}
