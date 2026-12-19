// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "frame_passes/finish.h"
#include "render_core/frame_plan.h"

namespace frame_passes {
// The caller supplies one lease per bound range. Written descriptors
// alone cannot establish that every byte in the range was initialized.
inline std::optional<render::PassDecl> Compute(std::string name,const Work& work,
                                               std::span<const render::Key> buffers,
                                               std::span<const render::Key> images) {
    if(buffers.size()!=work.buffers || images.size()!=work.images)return {};
    render::PassDecl decl{std::move(name),{}};
    auto use=[&](render::Key key,bool writes){
        decl.uses.push_back({key,render::Stage::Compute,writes,{},writes});
    };
    for(unsigned i=0;i<work.buffers;++i)use(buffers[i],work.WritesBuffer(i));
    for(unsigned i=0;i<work.images;++i)use(images[i],work.WritesImage(i));
    return decl;
}

struct AaKeys {
    std::array<render::Key,6> surfaces;
    render::Key metrics, user, clip;
};
inline render::PassDecl DeclareHdr(render::Key scene,render::Key constants,render::Key clip,render::Key display) {
    using render::Stage;
    return {"HDR display conversion",{{scene,Stage::Pixel},{constants,Stage::Pixel},
            {clip,Stage::Vertex},{display,Stage::ColorTarget,true}}};
}
inline std::array<render::PassDecl,3> Declare(const Finish& finish,const AaKeys& keys) {
    using render::Stage;
    std::array<render::PassDecl,3> result{{{"SMAA edges",{}},{"SMAA weights",{}},{"SMAA blend",{}}}};
    for(unsigned i=0;i<3;i++){
        auto& uses=result[i].uses;
        const auto& draw=finish.draws.at(i);
        uses.push_back({keys.metrics,Stage::Vertex});
        uses.push_back({keys.clip,Stage::Vertex});
        if(i) uses.push_back({keys.metrics,Stage::Pixel});
        if(i==1)uses.push_back({keys.user,Stage::Pixel});
        for(unsigned j=0;j<draw.count;j++)uses.push_back({keys.surfaces.at(unsigned(draw.read.at(j))),Stage::Pixel});
        // Each private attachment is cleared before use, including pixels
        // discarded by its shader. All channels therefore have a value.
        uses.push_back({keys.surfaces.at(unsigned(draw.target)),Stage::ColorTarget,true});
    }
    return result;
}
} // namespace frame_passes
