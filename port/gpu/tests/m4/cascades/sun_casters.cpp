// SPDX-License-Identifier: GPL-2.0-or-later
#include "frame_passes/sun_casters.h"
#include <iostream>
#include <stdexcept>
using namespace frame_passes;
using namespace shadow::live;
static int checks;
#define CHECK(v) do { ++checks; if(!(v)) throw std::runtime_error(std::to_string(__LINE__)); } while(false)

static ObjectFact Body(u64 id,float x,u32 flags=0) {
    ObjectFact b{};
    b.id=id;
    b.flags=flags;
    b.component=b.component_active=true;
    b.state_low=1;
    b.box={x,0,0,1,x+1,1,1,1};
    b.detailed=false;
    return b;
}

int main() {
    ViewFacts f{};
    f.clip_from_world={1,0,0,0,0,1,0,0,0,0,.5f,0,0,0,2.5f,5};
    f.objects={Body(1,1),Body(2,7),Body(3,3,4),Body(4,2,0x8000),Body(5,1,4),Body(6,0,0x200)};
    const std::array<u64,3> ids{3,5,1};
    auto a=PlanSun(f,0);
    CHECK(a && a->Matches(ids));
    CHECK(a->excluded==1);
    CHECK(!a->Matches(std::array<u64,3>{5,3,1}));
    CHECK(!a->Matches(std::array<u64,2>{3,1}));
    CHECK(!a->Matches(std::array<u64,4>{3,5,1,1}));
    CHECK(!a->ApplyTies(std::array<u64,3>{3,1,5}));
    CHECK(!a->ApplyTies(std::array<u64,3>{3,3,1}));
    CHECK(!a->ApplyTies(std::array<u64,3>{3,7,1}));
    CHECK(!a->ApplyTies(std::array<u64,2>{3,1}));
    CHECK(a->Matches(ids));
    CHECK(a->ApplyTies(std::array<u64,3>{5,3,1}));
    CHECK(a->Matches(std::array<u64,3>{5,3,1}));
    CHECK(!PlanSun(f,1));
    f.cached=true;
    CHECK(!PlanSun(f,0));
    f.cached=false;
    f.objects[1].component_bypass=true;
    CHECK(PlanSun(f,0)->Matches(std::array<u64,4>{3,5,1,2}));
    f.objects[1].component_bypass=false;
    f.objects[1].state_high=1;
    CHECK(PlanSun(f,0)->Matches(ids));
    f.objects[1].skin_force=f.objects[1].skin_ready=true;
    auto b=PlanSun(f,0);
    CHECK(b && b->forceOnce==1 && b->Matches(std::array<u64,4>{3,5,1,2}));
    f.objects.push_back(f.objects.front());
    CHECK(!PlanSun(f,0));
    CHECK(!DetailIndex(7,0,3));
    CHECK(!DetailIndex(7,1,3));
    CHECK(!DetailIndex(7,3,3));
    CHECK(!DetailIndex(7,4,2));
    CHECK(DetailIndex(7,4,3)==2);
    CHECK(DetailIndex(6,4,2)==1);
    CHECK(DetailIndex(4,4,1)==0);
    std::cout<<"PASS sun caster checks "<<checks<<'\n';
}
