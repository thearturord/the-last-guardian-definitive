// SPDX-License-Identifier: GPL-2.0-or-later
// Private S16 planning probe. Read the camera publication before examining
// the game's forward draws. No draw list, current bindings or output images
// participate in selection, sorting or generation of these values.
#pragma once
#include "leading_scene.h"
#include "shadow_live/reader.h"
#include "scene_replay/guest.h"

namespace forward_scene {
using namespace geometry;
using namespace geometry::live;
using json=nlohmann::json;

using Plans=std::map<u64,std::vector<Section>>;
// Keep the first-list experiment private. Select ordinary early-depth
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
            if(auto v=Core::GeometryLive::ReadCachedForward(p.material,key))
                facts.sorted_variants.emplace(std::pair{o.id,p.material},*v);
        }
    }
}

struct LateMaterial {
    u64 constantBuffer{};
    Published bytes;
};
struct LeadingEvidence {
    using Key=std::pair<u64,u64>;
    std::map<Key,LateMaterial> publication,pass;
    // The address comes from the program interface. The payload belongs
    // to the camera moment, never to the recorded draw used to judge it.
    u64 programAddress{};
    std::map<u64,Published> constants;
    std::map<Key,std::array<u32,8>> view28;
};
inline u64 MaterialBuffer(u64 material) {
    using namespace Core::NativeGuest;
    const auto object=R<u64>(material+0x38);
    if(!object) return 0;
    const auto index=R<u32>(object+0x440);
    if(index>2) throw std::runtime_error("invalid material version");
    return R<u64>(object+0xc0+0xb0*index);
}
inline Plans Make(const dataset::Set& set,bool leading=false,LeadingEvidence* late=nullptr) {
    using namespace Core::NativeGuest;
    replay::Mapped memory;
    g_image_base=set.about.at("image_base");
    std::vector<replay::Range> ranges;
    for(const auto& r:set.about.at("base").at("ranges")) ranges.push_back({r.at(0),r.at(1)});
    const auto checked=[](const std::string& why){if(!why.empty()) throw std::runtime_error(why);};
    checked(memory.Reserve(ranges));
    checked(memory.Put(set.Runs(set.about.at("base").at("runs")),set.pieces));
    std::map<u64,const dataset::Frame*> at,after;
    for(const auto& f:set.passes) if(f.line.value("pass","")=="gbuffer") {
        if(!f.line.contains("memory_batches") || !at.emplace(dataset::Set::Order(f.line,"memory_batches"),&f).second)
            throw std::runtime_error("missing or duplicate camera moment");
        if(late && !after.emplace(dataset::Set::Order(f.line,"memory_pass"),&f).second)
            throw std::runtime_error("duplicate late camera moment");
    }
    Plans plans;
    Mirror mirror;
    const Catalogue stub{[](ProgramName,bool,bool){return 0u;},1};
    const std::array<ProgramRec,1> empty{};
    for(auto& [order,runs]:set.memory) {
        checked(memory.Put(set.Runs(runs),set.pieces));
        if(late && after.contains(order)) {
            const auto number=after.at(order)->Number();
            // The late observation judges the camera publication only.
            // Never replace a planned block with the later value.
            if(memory.Guarded([&]{
                for(const auto& part:plans.at(number)) {
                    late->pass.try_emplace(std::pair{number,part.material},LateMaterial{
                        MaterialBuffer(part.material),Core::GeometryLive::ReadSurfaceNow(part.material).values.constants});
                }
            })) throw std::runtime_error("unreadable late material");
        }
        if(!at.contains(order)) continue;
        const auto& f=*at.at(order);
        Facts facts;
        facts.frame=f.Number()+1;
        u32 seen{};
        std::optional<Refusal> bad;
        const auto missing=memory.Guarded([&]{
            bad=Core::GeometryLive::ReadFrame(f.line.at("scene"),f.line.at("view"),f.line.at("frame_view"),facts,seen);
            if(!bad) { if(leading) PublishLeading(facts); else Publish(facts); }
            for (const auto& [identity,v]:facts.sorted_variants) {
                for (u32 word=0;word<4;++word) {
                    auto wrong=v.key;
                    wrong[word]^=1;
                    if (Core::GeometryLive::ReadCachedForward(identity.second,wrong)) throw std::runtime_error("wrong forward variant accepted");
                }
            }
        });
        if(missing || bad || mirror.Sync(facts,stub,320,180)) throw std::runtime_error("incomplete scene");
        const auto& s=mirror.Get();
        const u64 rd=f.line.at("rd"), camera=f.line.at("frame_view"), env=f.line.at("env_texture");
        Section shared;
        if(memory.Guarded([&]{
            Globals(rd,camera,env,shared);
            if(leading) {
                // ForwardPrologue at camera mode 0, before the second list.
                shared.globals[37]=R<u64>(rd+0x4460);
                shared.globals[38]=R<u64>(R<u64>(env+0x38)+0x38);
                for(u32 j:{37,38}) shared.sharedBuffers[j]=Core::ShadowLive::View(shared.globals.at(j));
                const auto t=R<u64>(R<u64>(camera+0x448)+0x240);
                if(t) shared.textures[21]=R<u64>(R<u64>(R<u64>(t+0x38)+0x48)+0x10);
                const auto tex=R<u64>(rd+0x87e8);
                if(tex) shared.textures[36]=R<u64>(tex+0x10);
            }
        })) throw std::runtime_error("missing camera globals");
        auto selected=Select(s.frame,facts.camera,0);
        Result<Pass> plan=leading ? Result<Pass>{Leading(s,std::get<Selection>(selected))} : ForwardDepth(s.frame,facts.camera,std::get<Selection>(selected),empty,s.targets);
        auto& list=plans[f.Number()];
        if(!Build(facts,s,std::get<Pass>(plan),list)) throw std::runtime_error("forward plan");
        for(auto& section:list) {
            Attach(section,shared);
            if(leading) {
                const auto& more=facts.surfaces.at(section.material).more;
                for(u32 j=0;j<more.size();++j) if(more[j]) section.textures[10+j]=more[j];
            }
        }
        if(leading) {
            if(late && memory.Guarded([&]{
                if(late->programAddress) {
                    const auto data=R<std::array<u8,12288>>(late->programAddress);
                    late->constants.emplace(f.Number(),Published(data.begin(),data.end()));
                }
                for(const auto& part:list) {
                    if(part.pixel==0x33cc8957) {
                        // Set entry 4 maps to PS28. Match the camera's
                        // publication including the two stand-in cases.
                        const auto resolve=[](u64 t)->u64 {
                            const u64 data=t && !R<u32>(t+0x20)?R<u64>(t+0x38):0;
                            return data?R<u64>(data+0x48):0;
                        };
                        const u64 m=part.material;
                        const bool assigned=R<u32>(m+0x198)>4;
                        u64 v=assigned?resolve(R<u64>(R<u64>(m+0x190)+32)):0;
                        if(!v) v=resolve(R<u64>(R<u64>(R<u64>(Global(App))+0x38)+(assigned?0x38:0x30)));
                        if(!v || R<u64>(v+0x10)!=part.textures.at(28))
                            throw std::runtime_error("unpublished slot 28");
                        late->view28.emplace(LeadingEvidence::Key{f.Number(),m},R<std::array<u32,8>>(v+0x58));
                    }
                    late->publication.try_emplace(std::pair{f.Number(),part.material},
                        LateMaterial{MaterialBuffer(part.material),part.blocks.at(2)});
                }
            })) throw std::runtime_error("missing material version");
            continue;
        }
        bool same=false,wrong=false;
        if(memory.Guarded([&]{
            same=Confirm(camera,list);
            ++list.front().count;
            wrong=Confirm(camera,list);
            --list.front().count;
        }) || !same || wrong) throw std::runtime_error("S16 publication veto on frame "+std::to_string(f.Number()));
    }
    return plans;
}
}
