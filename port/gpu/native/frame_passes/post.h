// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "work.h"

namespace frame_passes {
// A view has a logical texture identity and a range within it. Width and
// height refer to the first level in the view, as in ViewImageFor.
struct PostView {
    Image size;
    u64 texture{};
    u32 mip{}, levels{1};
};
inline constexpr u64 Bright=0x1bc04615, BloomX=0x01a5ccff, BloomY=0x4a263042, BloomAdd=0x9ec12df2,
    DofY=0x0cb316f0, DofX=0x0d3c17fd, Post1=0x1ebf41f2, BilateralX=0xa78f138e,
    BilateralY=0x3face583, Post2=0xcc9d059f;
inline constexpr std::array PostPrograms{Bright,BloomX,BloomY,BloomAdd,DofY,DofX,Post1,BilateralX,BilateralY,Post2};
constexpr unsigned PostCount(u64 program) {
    for(auto h:PostPrograms) if(h==program)
        return h==BloomX || h==BloomY ? 4 : h==BloomAdd ? 3 : 1;
    return 0;
}

// The observed cave layouts, at any screen size: the first view gives it. The output mask is in descriptor order
// among images. A storage view may precede the sampled views.
inline std::optional<Work> PlanPost(u64 program,std::span<const u64> bytes,std::span<const PostView> views) {
    if(!PostCount(program) || views.empty() || views.size()>7 || bytes.size()>2)return {};
    for(auto& v:views)if(!v.texture || v.mip>3 || (v.levels!=1 && v.levels!=5))return {};
    // The bloom and the two blurs only see pictures of half the screen's size.
    const bool small=program==BloomX || program==BloomY || program==BloomAdd || program==BilateralX || program==BilateralY;
    const u32 W=small?0:views[0].size.width,H=small?0:views[0].size.height;
    const u32 HW=small?views[0].size.width:W/2,HH=small?views[0].size.height:H/2;
    if(!HW || !HH)return {};
    auto image=[&](unsigned i,u32 fmt,u32 w=0,u32 h=0,u32 d=1,u32 mip=0,u32 levels=1) {
        if(i>=views.size())return false;
        if(!w)w=W,h=H;
        const auto& v=views[i];
        return v.size.format==fmt && v.size.width==w && v.size.height==h && v.size.depth==d &&
               v.mip==mip && v.levels==levels;
    };
    auto pyramid=[&](unsigned i){return image(i,122,HW,HH,1,0,5);};
    auto level=[&](unsigned i,u32 m){return image(i,122,HW>>m,HH>>m,1,m);};
    auto grid=[&](u32 out,u32 x,u32 y,u32 samplers,u32 writes)->std::optional<Work>{
        for(unsigned i=0;i<views.size();++i) if(writes&(1u<<i))
            for(unsigned j=0;j<views.size();++j)if(i!=j && views[i].texture==views[j].texture &&
               (!(writes&(1u<<j)) || views[i].mip==views[j].mip))return {};
        auto s=views[out].size;
        return Work{{(s.width+x-1)/x,(s.height+y-1)/y,1},u32(bytes.size()),u32(views.size()),samplers,0,writes};
    };
    switch(program) {
    case Bright:
        if(bytes.size()!=2 || bytes[0]!=16 || bytes[1]!=16 || views.size()!=7 ||
           !image(0,122) || !image(1,122) || !image(2,37))return {};
        for(u32 m=0;m<4;++m)if(!level(3+m,m) || views[3+m].texture!=views[3].texture)return {};
        return grid(3,16,16,1,0x78);
    case BloomX: case BloomY: case BloomAdd: {
        const bool add=program==BloomAdd;
        const u32 out=add?2:1, m=views.back().mip;
        if(bytes.size()!=1 || bytes[0]!=16 || views.size()!=out+1 || !pyramid(0) ||
           (add && (!pyramid(1) || m==3)) || !level(out,m))return {};
        return grid(out,8,8,add?1:0,1u<<out);
    }
    case BilateralX: case BilateralY:
        if(!bytes.empty() || views.size()!=2 || !image(0,9,HW,HH) || !image(1,9,HW,HH))return {};
        return grid(1,8,8,0,2);
    default: break;
    }
    if(bytes.size()!=1 || bytes[0]!=608 || !image(0,122))return {};
    switch(program) {
    case DofY: case DofX:
        if(views.size()!=3 || !image(1,130) || !image(2,122))return {};
        return grid(2,8,8,0,4);
    case Post1:
        if(views.size()!=5 || !image(1,122) || !image(2,83) || !image(3,130) || !image(4,122,HW,HH))return {};
        return grid(0,8,8,2,1);
    case Post2:
        if(views.size()!=5 || !image(1,122) || !pyramid(2) || !image(3,44,64,64,64) || !image(4,44,64,64,64))return {};
        return grid(0,16,8,1,1);
    default:return {};
    }
}
} // namespace frame_passes
