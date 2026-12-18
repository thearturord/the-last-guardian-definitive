// SPDX-License-Identifier: GPL-2.0-or-later
// Private S16 planning probe. Read the camera publication before examining
// the game's forward draws. No draw list, current bindings or output images
// participate in selection, sorting or generation of these values.
#pragma once
#include "geometry_live/forward_scene.h"
#include "shadow_live/reader.h"
#include "scene_replay/guest.h"

namespace forward_scene {
using namespace geometry;
using namespace geometry::live;
using json=nlohmann::json;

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
            if(!bad) Publish(facts);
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
        if(memory.Guarded([&]{Globals(rd,camera,env,shared);})) throw std::runtime_error("missing camera globals");
        auto selected=Select(s.frame,facts.camera,0);
        auto plan=ForwardDepth(s.frame,facts.camera,std::get<Selection>(selected),empty,s.targets);
        auto& list=plans[f.Number()];
        if(!Build(facts,s,std::get<Pass>(plan),list)) throw std::runtime_error("forward plan");
        bool same=false,wrong=false;
        if(memory.Guarded([&]{
            same=Confirm(camera,list);
            ++list.front().count;
            wrong=Confirm(camera,list);
            --list.front().count;
        }) || !same || wrong) throw std::runtime_error("S16 publication veto on frame "+std::to_string(f.Number()));
        for(auto& section:list) Attach(section,shared);
    }
    return plans;
}
}
