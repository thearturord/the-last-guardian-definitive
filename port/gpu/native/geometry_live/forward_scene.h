// SPDX-License-Identifier: GPL-2.0-or-later
// Private S16 colour inputs. Seal material choices on the scene side.
// Resolve the late view tables at S16, not through the previous draw.
#pragma once
#include "geometry_live/reader.h"
#ifdef SHADOW_READER_OFFLINE
#include "scene_replay/guest.h"
#else
#include "native/native_guest.h"
#endif

namespace forward_scene {
using namespace geometry;
using namespace geometry::live;

struct Section {
    u32 first{},count{},cull{};
    u64 object{},material{};
    ForwardVariant variant;
    BufferFact index;
    std::map<u32,BufferFact> streams;
    std::map<u32,Published> blocks;
    std::map<u32,u64> textures;
    u64 vs{},ps{};
    u32 vertex{},pixel{};
    std::map<u32,BufferFact> sharedBuffers;
    std::array<u64,16> samplers{};
    std::map<u32,u64> globals;
};

template<class T>
Published bytes(const T& t) {
    auto p=reinterpret_cast<const u8*>(&t);
    return {p,p+sizeof t};
}

inline void Publish(Facts& f) {
    auto& out=f.sorted_variants;
    out.clear();
    for(const auto& b:f.bodies) {
        const auto& o=b.object;
        if(!o.detailed || !o.component || !o.state_low || o.group || !f.models.contains(o.model)) continue;
        const bool extra=f.models.at(o.model).streams[0].address!=0;
        for(const auto& part:o.sections) {
            if(!part.material || !f.surfaces.contains(part.material)) continue;
            const auto& mat=f.surfaces.at(part.material);
            if(mat.values.code!=2 || !mat.values.sub || (mat.values.flags&0x200)) continue;
            const auto v=Core::GeometryLive::ReadForwardVariant(b,mat,part.material,extra);
            if(v) out.emplace(std::pair{o.id,part.material},*v);
        }
    }
}

inline void Globals(u64 rd,u64 camera,u64 env,Section& shared) {
    using namespace Core::NativeGuest;
    // 01c710f0 and 01c70cc0, camera mode 0. No reads from the active descriptor table.
    const auto view=[](u64 object){return object ? R<u64>(object+0x10) : 0;};
    const auto image=[&](u64 object){
        if(!object || R<u32>(object+0x20)) return u64{};
        const auto data=R<u64>(object+0x38);
        return data ? view(R<u64>(data+0x48)) : 0;
    };
    shared.samplers=Core::GeometryLive::ReadSamplers(rd);
    shared.globals={{33,R<u64>(rd+0x4448)},{34,R<u64>(rd+0x4458)},
        {35,R<u64>(R<u64>(env+0x38)+0x18)},{71,R<u64>(rd+0x87c0)}};
    for(auto [slot,object]:shared.globals) shared.sharedBuffers[slot]=Core::ShadowLive::View(object);
    auto& tex=shared.textures;
    tex[22]=image(R<u64>(R<u64>(camera+0x448)+0x248));
    tex[32]=view(R<u64>(R<u64>(R<u64>(env+0x20)+0x20)+0x48));
    const u64 override=R<u64>(camera+0x458);
    if(override && R<u32>(override+0x270)==3 && R<u32>(override+0x258)==7) {
        for(u32 j=0;j<7;++j) tex[40+j]=image(R<u64>(R<u64>(override+0x250)+8*j));
        for(u32 j=0;j<3;++j) tex[47+j]=image(R<u64>(R<u64>(override+0x268)+8*j));
    } else {
        const auto list=R<u64>(R<u64>(Global(App))+0x38);
        for(u32 j=0;j<10 && j<R<u32>(list+0x88);++j) tex[40+j]=image(R<u64>(R<u64>(list+0x80)+8*j));
    }

}

inline void Attach(Section& dst,const Section& shared) {
    dst.samplers=shared.samplers;
    dst.globals=shared.globals;
    dst.sharedBuffers=shared.sharedBuffers;
    dst.textures.insert(shared.textures.begin(),shared.textures.end());
}

inline bool Build(const Facts& facts,const Scene& s,const Pass& plan,std::vector<Section>& list) {
    if (!MakeViewBlock(facts.camera)) return false;
    for(const auto& packet:plan.packets) {
        const auto& body=*s.frame.Get<BodyRec>(packet.instance);
        const auto& model=*s.frame.Get<ModelRec>(body.placed.mesh);
        const auto key=model.sections.at(packet.section).surface;
        const auto& mat=*s.frame.Get<SurfaceRec>(key);
        auto& out=list.emplace_back();
        out.first=packet.first_index;
        out.count=packet.index_count;
        out.cull=(mat.flags&0x26)?0:2;
        out.index=s.buffers.at(model.indices);
        out.streams[0]=s.buffers.at(model.vertices);
        if(body.previous_pose.valid()) out.streams[88]=s.buffers.at(body.previous_pose);
        for(u32 j=0;j<model.streams.size();++j)
            if(model.streams[j].valid()) out.streams[40+j]=s.buffers.at(model.streams[j]);
        out.blocks[0]=bytes(MakeViewBlock(facts.camera).value());
        out.blocks[1]=bytes(MakeBodyBlock(facts.camera,body));
        out.blocks[2]=mat.constants;
        out.blocks[3]=mat.second;
        if(mat.has_set) out.blocks[12]=bytes(mat.parameters);
        for(u32 j=0;j<mat.textures.size();++j)
            if(mat.textures[j].valid()) out.textures[j]=s.textures.at(mat.textures[j]);
        for(u32 j=0;j<mat.set.size();++j)
            if(mat.set[j].valid()) out.textures[24+j]=s.textures.at(mat.set[j]);

        const auto it=facts.sorted_variants.find({s.bodies.at(packet.instance),s.surfaces.at(key)});
        if(it==facts.sorted_variants.end()) return false;
        const auto& v=it->second;
        out.object=it->first.first;
        out.material=it->first.second;
        out.variant=v;
        out.vs=v.vertex;
        out.ps=v.pixel;
        out.vertex=v.program.vertex;
        out.pixel=v.program.pixel;
    }
    return !list.empty();
}
// This list is a veto only. It cannot supply any missing draw, shader or
// constant. Run under the guarded guest reader before any state is changed.
inline bool Confirm(u64 camera,const std::vector<Section>& plan) {
    using namespace Core::NativeGuest;
    if(!camera || plan.empty() || R<u32>(camera+0x768)!=plan.size()) return false;
    const auto list=R<u64>(camera+0x760);
    if(!list) return false;
    for(u32 i=0;i<plan.size();++i) {
        const auto batch=R<u64>(list+8*i);
        const auto& p=plan[i];
        if(!batch || R<u64>(batch+0x70)!=p.object || R<u64>(batch+0x38) ||
           R<u64>(batch+0x48) || R<u16>(batch+100)!=1) return false;
        const auto prim=R<u64>(batch+0x58);
        if(!prim || R<u64>(prim+0x18)!=p.material || R<u32>(prim+0x10)!=p.first ||
           u64(R<u32>(prim+0x14))*3!=p.count || ((R<u32>(p.material+0xd4)&0x26)?0u:2u)!=p.cull ||
           Core::GeometryLive::ReadCachedForward(p.material,p.variant.key)!=p.variant) return false;
    }
    return true;
}
} // namespace forward_scene
