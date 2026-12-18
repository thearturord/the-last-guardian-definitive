// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "work.h"

namespace frame_passes {
// These are logical resources, not rotated engine view IDs. Edges and
// weights never appear as inputs until a full-screen writer produces them.
enum class Surface : unsigned { Scene, Area, Search, Edges, Weights, Colour };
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
} // namespace frame_passes
