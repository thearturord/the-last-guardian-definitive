// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "lighting/mask.h"
#include <algorithm>

namespace lighting {
// Same graphics queue, one published camera. Exported uses of the three
// earlier passes only. The intervening depth/colour draws stay with the
// game. Submission remains at the game's release points.
struct Chain {
    enum Step : u32 { ShadowA, ShadowB, Geometry, CopyDepth, Entry, Shade, Overlay,
                      Clear, Classify, Populate, Direct, Material, Ambient, Count };
    FramePlan graph;
    MaskNames mask;
    Names deferred;
    bool Needs(Step consumer,Step producer) const {
        const auto& a=graph.needs.at(consumer).after;
        return std::ranges::find(a,u32(producer)+1)!=a.end();
    }
    // Completion of an imported boundary also requires the stream's
    // publication and version checks. Graph order alone cannot prove it.
    bool Ordered(Step step,u32 issued) const {
        if (step>=Count || (issued&(1u<<step))) return false;
        for (auto k:graph.needs.at(step).after)
            if (!k || k>Count || !(issued&(1u<<(k-1)))) return false;
        return true;
    }
};

// The caller resolves external versions at their respective stream positions.
// 'dep' binds these versions to the actual published allocations. Never use
// a late lookup to fill a missing producer.
struct Versions {
    std::array<Imports::Content,Images> images{};
    std::array<Imports::Content,Buffers> buffers{};
    std::array<Imports::Content,2> shadows{};
};
inline Result<Chain> Connect(const Mask& m,const Deferred& d,const Versions& dep) {
    using C=Chain;
    constexpr auto ix=[](auto role){ return static_cast<std::size_t>(role); };
    const auto refuse=[](const char* detail){return Refusal{Code::MissingProducer,{},detail};};
    if (!m.stamp.valid() || m.stamp!=d.stamp || m.width!=d.width || m.height!=d.height ||
        m.spots.size()!=2 || d.passes.size()!=6 || m.camera!=d.buffers[ix(Buffer::ViewConstants)] ||
        StorageOf(m.target)!=StorageOf(d.images[ix(Image::Mask)]) ||
        StorageOf(m.depth)!=StorageOf(d.images[ix(Image::DepthDrawn)]))
        return refuse("inconsistent S11/S13/S14 frame");
    Imports imports;
    ResourceTable table{d.stamp};
    auto mask=Import(m,imports,table,dep.images[ix(Image::Mask)],
        [&](MaskImage i,u32 s){return i==MaskImage::Depth ? dep.images[ix(Image::DepthDrawn)] : dep.shadows.at(s);},
        [&](MaskBuffer){return dep.buffers[ix(Buffer::ViewConstants)];});
    if (!ok(mask)) return std::get<Refusal>(mask);
    auto names=Import(d,imports,table,[&](Image i){return dep.images[ix(i)];},
        [&](Buffer b){return dep.buffers[ix(b)];});
    if (!ok(names)) return std::get<Refusal>(names);
    auto& a=std::get<MaskNames>(mask);
    auto& b=std::get<Names>(names);
    const auto image=[&](Image i){return b.images[ix(i)];};
    if (a.target!=image(Image::Mask) || a.depth!=image(Image::DepthDrawn) ||
        a.camera!=b.buffers[ix(Buffer::ViewConstants)] || a.shadows[0]==a.shadows[1])
        return refuse("unjoined mask");
    std::vector<Key> unique;
    const auto add=[&](Key k){
        if (!k.valid() || std::ranges::find(unique,k)!=unique.end()) return false;
        unique.push_back(k);
        return true;
    };
    for (auto k:a.shadows) if (!add(k)) return refuse("missing shadow");
    for (auto k:b.images) if (k.valid() && !add(k)) return refuse("aliased image roles");
    for (auto k:unique) {
        const auto* s=table.Find(k);
        if (!s || !s->content || s->ready!=Readiness::Ready || s->writer)
            return refuse("unavailable image publication");
    }
    for (auto k:b.buffers) if (k.valid()) {
        const auto* s=table.Find(k);
        if (!s || !s->content || s->ready!=Readiness::Ready || s->writer)
            return refuse("unavailable buffer publication");
    }
    using enum Stage;
    std::vector<PassDecl> p{
        {"shadow A",{{a.shadows[0],DepthTarget,true}}},
        {"shadow B",{{a.shadows[1],DepthTarget,true}}},
        {"camera",{{a.depth,DepthTarget,true,{},true},
            {image(Image::Surface0),ColorTarget,true,{},true},{image(Image::Surface1),ColorTarget,true,{},true},
            {image(Image::Surface2),ColorTarget,true,{},true},{image(Image::Surface3),ColorTarget,true,{},true}}},
        {"camera depth copy",{{a.depth,Copy,false},{image(Image::Depth),Copy,true}}},
        {"import S11 entry",{{a.depth,DepthTarget,true,{},true}}},
        Declare(m,a),
        {"import intervening draws",{{a.depth,DepthTarget,true,{},true},
            {image(Image::Surface0),ColorTarget,true,{},true},{image(Image::Surface2),ColorTarget,true,{},true},
            {image(Image::Surface3),ColorTarget,true,{},true},{image(Image::SceneColour),ColorTarget,true,{},true}}}
    };
    for (auto pass:Declare(d,b)) {
        // Only active prefixes of these allocations are overwritten.
        for (auto& u:pass.uses) if (u.write)
            for (Buffer r:{Buffer::TileLists,Buffer::TileLights,Buffer::TileProbes,Buffer::TileMarks})
                if (u.resource==b.buffers[ix(r)]) u.keeps=true;
        p.push_back(std::move(pass));
    }
    auto answer=PlanFrame(p,table);
    if (!ok(answer)) return std::get<Refusal>(answer);
    Chain c{std::move(std::get<FramePlan>(answer)),std::move(a),std::move(b)};
    if (c.graph.steps.size()!=C::Count || c.graph.needs.size()!=C::Count)
        return refuse("incomplete chain");
    for (u32 i=0;i<C::Count;++i) {
        const auto& s=c.graph.steps[i];
        if (s.pass!=i || s.lane!=Lane::Graphics || s.waits_frame || !s.waits.empty())
            return refuse("outside graphics release");
    }
    for (auto [to,from]:std::initializer_list<std::pair<C::Step,C::Step>>{
        {C::Shade,C::ShadowA},{C::Shade,C::ShadowB},{C::Shade,C::Entry},
        {C::Classify,C::CopyDepth},{C::Classify,C::Clear},{C::Classify,C::Overlay},
        {C::Populate,C::Classify},{C::Direct,C::Shade},{C::Material,C::Shade},
        {C::Direct,C::Classify},{C::Material,C::Classify},{C::Direct,C::Populate},
        {C::Material,C::Populate},{C::Ambient,C::Populate},{C::Direct,C::Overlay},
        {C::Material,C::Direct},{C::Ambient,C::Material}})
        if (!c.Needs(to,from)) return refuse("missing chain edge");
    if (c.Needs(C::Ambient,C::Shade)) return refuse("fictitious ambient mask read");
    return c;
}
} // namespace lighting
