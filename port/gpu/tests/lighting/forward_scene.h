// SPDX-License-Identifier: GPL-2.0-or-later
// Private S16 planning probe. Read the camera publication before examining
// the game's forward draws. No draw list, current bindings or output images
// participate in selection, sorting or generation of these values.
#pragma once
#include "geometry_live/reader.h"
#include "shadow_live/reader.h"
#include "scene_replay/guest.h"

namespace forward_scene {
using namespace geometry;
using namespace geometry::live;
using json=nlohmann::json;

struct Section {
    u32 first{},count{},cull{};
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
using Plans=std::map<u64,std::vector<Section>>;
inline Plans Make(const dataset::Set& set) {
    using namespace Core::NativeGuest;
    replay::Mapped memory;
    g_image_base=set.about.at("image_base");
    std::vector<replay::Range> ranges;
    for(const auto& r:set.about.at("base").at("ranges")) ranges.push_back({r.at(0),r.at(1)});
    const auto checked=[](const std::string& why){if(!why.empty()) throw std::runtime_error(why);};
    checked(memory.Reserve(ranges));
    checked(memory.Put(set.Runs(set.about.at("base").at("runs")),set.pieces));
    std::map<u64,const dataset::Frame*> at;
    for(const auto& f:set.passes) if(f.line.value("pass","")=="gbuffer") {
        if(!f.line.contains("memory_batches") || !at.emplace(dataset::Set::Order(f.line,"memory_batches"),&f).second)
            throw std::runtime_error("missing or duplicate camera moment");
    }
    Plans plans;
    Mirror mirror;
    const Catalogue stub{[](ProgramName,bool,bool){return 0u;},1};
    const std::array<ProgramRec,1> empty{};
    for(auto& [order,runs]:set.memory) {
        checked(memory.Put(set.Runs(runs),set.pieces));
        if(!at.contains(order)) continue;
        const auto& f=*at.at(order);
        Facts facts;
        facts.frame=f.Number()+1;
        u32 seen{};
        std::optional<Refusal> bad;
        const auto missing=memory.Guarded([&]{
            bad=Core::GeometryLive::ReadFrame(f.line.at("scene"),f.line.at("view"),f.line.at("frame_view"),facts,seen);
        });
        if(missing || bad || mirror.Sync(facts,stub,320,180)) throw std::runtime_error("incomplete scene");
        const auto& s=mirror.Get();
        const u64 rd=f.line.at("rd"), camera=f.line.at("frame_view"), env=f.line.at("env_texture");
        Section shared;
        const auto globals=memory.Guarded([&]{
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
        });
        if(globals) throw std::runtime_error("missing camera globals");
        auto selected=Select(s.frame,facts.camera,0);
        auto plan=ForwardDepth(s.frame,facts.camera,std::get<Selection>(selected),empty,s.targets);
        auto& list=plans[f.Number()];
        for(const auto& packet:std::get<Pass>(plan).packets) {
            const auto& body=*s.frame.Get<BodyRec>(packet.instance);
            const auto& model=*s.frame.Get<ModelRec>(body.placed.mesh);
            const auto key=model.sections.at(packet.section).surface;
            const auto& mat=*s.frame.Get<SurfaceRec>(key);
            auto& out=list.emplace_back(shared);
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
            const auto material=s.surfaces.at(key);
            if(memory.Guarded([&]{
                const u64 v=R<u64>(material+0x1d0);
                if(v) {
                    out.vs=R<u64>(v+8);
                    out.ps=R<u64>(v+0x18);
                    if(out.vs && out.ps) {
                        out.vertex=static_cast<u32>(Core::ShadowLive::ReadShaderHash(out.vs));
                        out.pixel=static_cast<u32>(Core::ShadowLive::ReadShaderHash(out.ps));
                    }
                }
            })) throw std::runtime_error("unreadable program");
        }
    }
    return plans;
}
}
