// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "geometry_live/forward_scene.h"

namespace forward_scene {
inline auto LeadingKey(const geometry::live::Facts& facts,const geometry::live::BodyFact& body,u64 m) {
    using namespace Core::NativeGuest;
    using namespace geometry::live;
    const auto& o=body.object;
    const auto templ=R<u64>(m+0x48);
    const auto token=R<u32>(m+0x1bc);
    const auto handle=token?token:templ?R<u32>(templ+0x24):0;
    u32 name=0;
    if(handle) {
        const u64 text=R<u64>(Global(0x02716230)+32ull*handle);
        if(!text) throw std::runtime_error("missing technique");
        const auto value=ColourName([&](u32 i){return R<u8>(text+i);});
        if(!value) throw std::runtime_error("bad technique");
        name=*value;
    }
    const bool special=R<u64>(m+0x18)==R<u64>(Global(0x069ae968));
    const bool extra=facts.models.at(o.model).streams[0].address!=0;
    const ColourKey expected{R<u32>(m+0x164),0x10000080u|(body.previous_pose?0x80000000u:0u)|
        (extra?0x100u:0u)|(special?0x200u:0u),R<u32>(o.model+0x78)&0xffffu,name};
    return expected;
}
} // namespace forward_scene
