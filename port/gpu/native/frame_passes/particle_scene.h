// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "frame_passes/transparency.h"
#include "geometry_live/facts.h"
#include "shadow_live/reader.h"
#ifdef SHADOW_READER_OFFLINE
#include "scene_replay/guest.h"
#else
#include "native/native_guest.h"
#endif
#include <unordered_map>
#include "frame_passes/particle_plan.h"

namespace frame_passes::transparency {
// Read on the scene thread under the guest read guard. Only the resulting
// value plan crosses threads. A camera's cull rank orders equal priorities,
// never supplies missing objects or sections.
struct Publication {
    geometry::live::Facts facts;
    std::vector<u32> categories;
    std::vector<Emitter> emitters;
    std::unordered_map<u64,u32> rank;
    std::optional<Plan> plan;

    const char* Read(u64 scene,u64 camera,u64 frame,Values* deferred=nullptr) {
        using Core::NativeGuest::R;
        if(!scene || !camera || !frame || !R<u64>(frame+0x448) ||
           (R<u32>(R<u64>(frame+0x448)+0x300)&4) || R<u32>(frame+0x5a0))return "view";
        facts.camera.cull_clip=R<render::Mat44>(camera+0x10);
        facts.camera.cull_eye=R<render::Vec3>(camera+0x150);
        if(R<u32>(camera+0x190)>256)return "occluders";
        facts.camera.occluders=Core::ShadowLive::ReadOccluders(camera);
        for(u32 c=9;c<=11;++c) {
            const auto array=scene+0x88+24*c;
            const auto n=R<u32>(array+8);
            if(n>65536)return "scene";
            for(u32 i=0;i<n;++i) {
                const auto o=R<u64>(R<u64>(array)+8*i);
                if(!o)return "emitter";
                Core::ShadowLive::ReadObjectHead(o,facts.bodies.emplace_back().object);
                categories.push_back(c);
            }
            const auto list=camera+0x1b0+24*c;
            const auto count=R<u32>(list+8);
            if(count>n)return "cull-count";
            for(u32 i=0;i<count;++i) {
                const auto entry=R<u64>(list)+16*i,id=R<u64>(entry);
                if(!id || R<float>(entry+8)!=R<float>(id+0xfc) ||
                   !rank.emplace(id,(c<<16)|i).second)return "rank";
            }
        }
        u32 seen=0;
        if(geometry::live::MarkSeen(facts,seen) || rank.size()!=seen)return "visibility";
        for(std::size_t i=0;i<facts.bodies.size();++i) {
            auto& o=facts.bodies[i].object;
            if(!o.detailed)continue;
            auto at=rank.find(o.id);
            if(at==rank.end() || (at->second>>16)!=categories[i])return "identity";
            at->second|=0x80000000u; // a second occurrence must refuse
            if(o.section_count>4096)return "sections";
            auto& e=emitters.emplace_back();
            e.id=o.id; e.model=o.model; e.category=categories[i]; e.flags=o.flags;
            e.priority=R<float>(o.id+0xfc);
            e.special=o.source || o.group!=0 || o.detail_lists;
            Core::ShadowLive::ReadSections(o.id,o);
            for(const auto& part:o.sections) {
                const auto d=part.material,sub=R<u64>(part.id+0x50);
                if(!d)return "material";
                e.parts.push_back({part.id,d,part.first,part.triangles,R<u32>(d+0xd4),R<u32>(d+0x15c),
                                   R<u32>(d+0x2b4),R<u32>(d+0x2c0),R<u32>(d+0x2c4)!=0,
                                   sub ? R<u8>(sub+0x78) : u8{}});
            }
        }
        if(seen!=emitters.size())return "count";
        if(deferred) {
            deferred->view={false,false,R<u32>(frame+0xa40)};
            deferred->emitters=std::move(emitters);
            deferred->rank=std::move(rank);
            return nullptr;
        }
        std::sort(emitters.begin(),emitters.end(),[&](const auto& a,const auto& b){
            return rank.at(a.id)<rank.at(b.id);
        });
        plan=Schedule({false,false,R<u32>(frame+0xa40)},emitters);
        return plan ? nullptr : "unsupported";
    }
};

// For now the old batches still exist for fallback. Use them only as a veto
// on stale plans, including changes to empty material slots and pool indices.
inline const char* CheckLayer(u64 frame,u32 kind,const std::vector<Batch>& batches) {
    using Core::NativeGuest::R;
    if((kind!=9 && kind!=10) || R<u32>(frame+0x5a0) || R<u32>(frame+0x480+24*11))return "layout";
    const auto list=frame+0x478+24*kind;
    if(batches.size()!=R<u32>(list+8))return "batches";
    for(size_t i=0;i<batches.size();++i) {
        const auto b=R<u64>(R<u64>(list)+8*i);
        const auto& want=batches[i];
        if(!b || R<u64>(b+0x70)!=want.emitter || R<u64>(b+0x20)!=want.model)return "object";
        size_t draw=0;
        for(u32 j=0;j<R<u16>(b+100);++j) {
            const auto rec=R<u64>(b+0x58)+j*56,d=R<u64>(rec+24);
            const auto count=R<u32>(rec+20);
            if(!count || !d)continue;
            if(draw==want.draws.size())return "extra";
            const auto& p=want.draws[draw++];
            if(p.slot!=j || p.material!=d || p.primitive!=R<u64>(rec+40) ||
               p.firstParticle!=R<u32>(rec+16) || p.instances!=count ||
               p.flags!=R<u8>(rec+33) || p.blend!=State(kind==10,p.flags) ||
               p.vertices!=R<u32>(d+(R<s32>(d+0x2c4)?0x2c0:0x2b4)))return "packet";
        }
        if(draw!=want.draws.size())return "missing";
    }
    return nullptr;
}
} // namespace frame_passes::transparency
