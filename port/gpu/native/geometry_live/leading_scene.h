// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "geometry_live/forward_scene.h"

namespace forward_scene {
inline geometry::live::ColourKey LeadingKey(const geometry::live::Facts& facts,const geometry::live::BodyFact& body,u64 m) {
    using namespace Core::NativeGuest;
    using namespace geometry::live;
    const auto& o=body.object;
    const auto templ=R<u64>(m+0x48);
    const auto token=R<u32>(m+0x1bc);
    const auto handle=token?token:templ?R<u32>(templ+0x24):0;
    u32 name=0;
    if(handle) {
        const u64 text=R<u64>(Global(0x02716230)+32ull*handle);
        if(!text) return {};
        const auto value=ColourName([&](u32 i){return R<u8>(text+i);});
        if(!value) return {};
        name=*value;
    }
    const bool special=R<u64>(m+0x18)==R<u64>(Global(0x069ae968));
    const bool extra=facts.models.at(o.model).streams[0].address!=0;
    const ColourKey expected{R<u32>(m+0x164),0x10000080u|(body.previous_pose?0x80000000u:0u)|
        (extra?0x100u:0u)|(special?0x200u:0u),R<u32>(o.model+0x78)&0xffffu,name};
    return expected;
}
// Select ordinary early-depth
// sections using the camera order. The sorted plan uses a different set.
inline Pass Leading(const Scene& scene,const Selection& selection) {
    Pass result;
    for(const auto& item:selection.bodies) {
        const auto& body=*scene.frame.Get<BodyRec>(item.body);
        if(body.placed.flags&0x101020 || body.placed.instance_group) continue;
        const auto& model=*scene.frame.Get<ModelRec>(body.placed.mesh);
        for(u32 j=0;j<model.sections.size();++j) {
            const auto& part=model.sections[j];
            if(LayerOf(*scene.frame.Get<SurfaceRec>(part.surface))!=Layer::Early) continue;
            result.packets.push_back({.instance=item.body,.section=j,.first_index=part.first,.index_count=part.count});
        }
    }
    return result;
}

inline void PublishLeading(Facts& facts) {
    for(const auto& b:facts.bodies) {
        const auto& o=b.object;
        if(!o.detailed || !o.component || !o.state_low || o.group || !facts.models.contains(o.model)) continue;
        for(const auto& p:o.sections) {
            if(!p.material || !facts.surfaces.contains(p.material) ||
                LayerOf(facts.surfaces.at(p.material).values)!=Layer::Early) continue;
            const auto key=LeadingKey(facts,b,p.material);
            if(!key[1]) continue;
            if(auto v=Core::GeometryLive::ReadCachedForward(p.material,key))
                facts.sorted_variants.emplace(std::pair{o.id,p.material},*v);
        }
    }
}


inline void LeadingGlobals(u64 rd,u64 camera,u64 env,Section& shared) {
    using namespace Core::NativeGuest;
    // ForwardPrologue at camera mode 0, before the second list.
    shared.globals[37]=R<u64>(rd+0x4460);
    shared.globals[38]=R<u64>(R<u64>(env+0x38)+0x38);
    for(u32 j:{37,38}) shared.sharedBuffers[j]=Core::ShadowLive::View(shared.globals.at(j));
    const auto t=R<u64>(R<u64>(camera+0x448)+0x240);
    if(t) shared.textures[21]=R<u64>(R<u64>(R<u64>(t+0x38)+0x48)+0x10);
    const auto tex=R<u64>(rd+0x87e8);
    if(tex) shared.textures[36]=R<u64>(tex+0x10);
}

// The camera list can veto an independent plan. Batches may contain
// several primitives. Never borrow ranges, group decisions or programs.
inline bool ConfirmLeading(u64 camera,const std::vector<Section>& plan) {
    using namespace Core::NativeGuest;
    if(!camera || plan.empty()) return false;
    const auto list=R<u64>(camera+0x700);
    const auto count=R<u32>(camera+0x708);
    if(!list || !count || count>1024) return false;
    size_t i=0;
    for(u32 j=0;j<count;++j) {
        const auto batch=R<u64>(list+j*8);
        if(!batch) return false;
        if(R<u64>(batch+0x38) || !R<u64>(batch+0x20)) continue;
        if(R<u64>(batch+0x48)) return false;
        const auto prim=R<u64>(batch+0x58);
        if(!prim) return false;
        for(u32 k=0;k<R<u16>(batch+100);++k) {
            if(i>=plan.size()) return false;
            const auto& p=plan[i++];
            const auto record=prim+k*0x38;
            if(R<u64>(batch+0x70)!=p.object || R<u64>(record+0x18)!=p.material ||
                R<u32>(record+0x10)!=p.first || u64(R<u32>(record+0x14))*3!=p.count ||
                ((R<u32>(p.material+0xd4)&0x26)?0u:2u)!=p.cull ||
                R<u32>(p.material+0x158)!=0 ||
                Core::GeometryLive::ReadCachedForward(p.material,p.variant.key)!=p.variant) return false;
        }
    }
    return i==plan.size();
}

inline bool FlatFields(Published& data,const std::array<u32,8>& image,u64 address,u32 bytes) {
    if(!address || address>>44 || (address&15) || bytes!=112) return false;
    data.assign(816,0);
    const std::array<u32,3> setWords{u32(address),u32(address>>32)|(16u<<16),7};
    std::memcpy(data.data()+64*4,image.data(),32);
    std::memcpy(data.data()+200*4,setWords.data(),12);
    return true;
}
} // namespace forward_scene
