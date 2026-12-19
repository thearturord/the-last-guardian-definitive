// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "work.h"

namespace frame_passes {
// These are logical resources, not rotated engine view IDs. Edges and
// weights never appear as inputs until a full-screen writer produces them.
enum class Surface : unsigned { Scene, Area, Search, Edges, Weights, Colour, Display };
struct FullScreen {
    u32 vertex, fragment;
    Surface target;
    std::array<Surface,3> read;
    unsigned count;
    bool linear;
};
struct Finish {
    std::array<float,8> constants;
    std::array<FullScreen,3> draws;
};
constexpr std::optional<Finish> Smaa(u32 mode,Image scene,Image area,Image search,Image target) {
    using enum Surface;
    if(mode!=2 || scene.width!=320 || scene.height!=180 || scene.format!=122 ||
       target.format!=122 || target.width!=scene.width || target.height!=scene.height ||
       area.width!=160 || area.height!=560 || area.format!=16 ||
       search.width!=64 || search.height!=16 || search.format!=9)return {};
    const float w=scene.width,h=scene.height;
    return Finish{{0,0,0,0,1/w,1/h,w,h},{{
        {0x0ea3ec8b,0x248ce988,Edges,{Scene},1,false},
        {0x0a449aef,0xf485cf34,Weights,{Edges,Area,Search},3,true},
        {0x0811cca2,0x9337244f,Colour,{Weights,Scene},2,true}
    }}};
}
// Hardware descriptor order is not the render context's texture slot order.
// In particular the blend program reads weights first, from context slot 1.
struct FinishInputs {
    Image scene, area, search, target, edges, weights;
    std::array<u64,6> storage;
    std::array<u32,3> vertex, fragment;
};
constexpr std::optional<Finish> PlanFinish(u32 mode,const FinishInputs& f) {
    auto plan=Smaa(mode,f.scene,f.area,f.search,f.target);
    if (!plan || f.edges.format!=122 || f.weights.format!=37) return {};
    for (const Image& image:{f.edges,f.weights}) {
        if (image.width!=f.scene.width || image.height!=f.scene.height) return {};
    }
    for (auto v:{f.scene,f.area,f.search,f.target,f.edges,f.weights}) if (v.depth!=1) return {};
    for (unsigned i=0;i<f.storage.size();++i) {
        if (!f.storage[i]) return {};
        for(unsigned j=0;j<i;++j) if(f.storage[i]==f.storage[j]) return {};
    }
    for (unsigned i=0;i<plan->draws.size();++i) {
        const auto& d=plan->draws[i];
        if (d.vertex!=f.vertex[i] || d.fragment!=f.fragment[i]) return {};
    }
    return plan;
}
constexpr unsigned ContextSlot(const FullScreen& step,unsigned descriptor) {
    return step.target==Surface::Colour ? 1-descriptor : descriptor;
}
} // namespace frame_passes
