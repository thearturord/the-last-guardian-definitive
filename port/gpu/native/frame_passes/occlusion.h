// SPDX-License-Identifier: GPL-2.0-or-later
// The ambient occlusion of one view, declared as one stage for the frame planner.
// The game always issues seven commands together, in this order and in one submission:
//   half-depth draw, tile cull, capsule occlusion, screen occlusion draw, blur x, blur y, and the lighting draw that
//   blends both occlusions into the picture.
// Evidence: tests/vulkan_trace/occlusion_lifetime.py (15 of 15 groups of capture layouts11) and the M4 replay of the
// recordings m4ao1 and m4ref1 (the four compute steps whole, in 6 of 6 intervals each).
// This says what the stage touches. The game still chooses, records and submits the commands (issue 74).
#pragma once
#include "frame_passes/declare.h"

namespace frame_passes {
struct OcclusionShapes {
    Image depth{320,180,130}, normals{320,180,64}; ///< this view's, as the G-buffer left them
};
struct OcclusionKeys {
    render::Key depth, normals;                     ///< in: this frame's versions
    render::Key lit;                                ///< out: the picture the last draw blends into
    render::Key constants, descriptors, parameters; ///< 4,416, 128 and 32 bytes, as the stage is recorded with them
    std::array<render::Key,2> tables;               ///< two lookup rows (90x1 and 128x1): made before any capture, never written in one
    render::Key clip;                               ///< the block every full-screen draw's vertex stage reads
    render::Key halfDepth;                          ///< 160x90 depth, the first draw's target
    render::Key tiles;                              ///< 480 bytes: tile cull -> capsule occlusion
    render::Key capsules;                           ///< 160x90 R8: capsule occlusion -> lighting draw
    std::array<render::Key,2> blur;                 ///< 160x90 R8 pair. [0]: screen occlusion -> blur x, then blur y -> lighting draw. [1]: blur x -> blur y
};
struct OcclusionStage {
    std::array<render::PassDecl,7> passes;
    std::array<Work,4> compute; ///< tile cull, capsule occlusion, blur x, blur y
};
/// `lighting`: what the last draw touches besides the stage's own products (its view block, light table and the other
/// G-buffer pictures). The stage cannot know them, and a draw that does not say all it reads must not be planned.
/// Whole writes: the tile list, the capsule target and both blur targets. The replay starts them from other contents
/// and gets the same bytes. The three draws keep what was in their targets: that a draw covers all of its target is
/// not established, so those targets cannot be made new for a frame yet.
inline std::optional<OcclusionStage> DeclareOcclusion(const OcclusionShapes& in,const OcclusionKeys& k,
                                                      std::span<const render::PassUse> lighting) {
    using render::Stage;
    if(in.depth.width!=320 || in.depth.height!=180 || in.depth.format!=130 || in.depth.depth!=1 ||
       in.normals.width!=in.depth.width || in.normals.height!=in.depth.height || in.normals.format!=64 ||
       in.normals.depth!=1 || lighting.empty())return {};
    const Image half{in.depth.width/2,in.depth.height/2,130},mask{half.width,half.height,9};
    const std::array<u64,3> cullBytes{4416,480,128},occlusionBytes{480,4416,32};
    const std::array<Image,2> cullImages{mask,half};
    const std::array<Image,5> occlusionImages{mask,half,in.normals,Image{90,1,103},Image{128,1,103}};
    const std::array<PostView,2> first{PostView{mask,1},PostView{mask,2}},second{PostView{mask,2},PostView{mask,1}};
    const auto cull=Plan(0xb3400085,cullBytes,cullImages),occlusion=Plan(0x1930bb5e,occlusionBytes,occlusionImages);
    const auto x=PlanPost(BilateralX,{},first),y=PlanPost(BilateralY,{},second);
    // (each rule's written bindings must be the ones written down below)
    if(!cull || !occlusion || !x || !y || cull->writeBuffers!=2 || cull->writeImages || occlusion->writeBuffers ||
       occlusion->writeImages!=1 || x->writeImages!=2 || y->writeImages!=2)return {};
    const auto read=[](render::Key key,Stage s){return render::PassUse{key,s};};
    const auto whole=[](render::Key key,Stage s){return render::PassUse{key,s,true};};
    const auto over=[](render::Key key,Stage s){return render::PassUse{key,s,true,{},true};};
    const Stage c=Stage::Compute,p=Stage::Pixel,v=Stage::Vertex;
    OcclusionStage stage{.passes={{
        {"occlusion half depth",{read(k.depth,p),read(k.clip,v),over(k.halfDepth,Stage::DepthTarget)}},
        // (the tile cull has the capsule target bound only to ask its size: it touches none of its memory)
        {"occlusion tile cull",{read(k.constants,c),whole(k.tiles,c),read(k.descriptors,c),read(k.halfDepth,c)}},
        {"capsule occlusion",{read(k.tiles,c),read(k.constants,c),read(k.parameters,c),whole(k.capsules,c),read(k.halfDepth,c),
                              read(k.normals,c),read(k.tables[0],c),read(k.tables[1],c)}},
        {"screen occlusion",{read(k.constants,p),read(k.normals,p),read(k.halfDepth,p),read(k.clip,v),over(k.blur[0],Stage::ColorTarget)}},
        {"occlusion blur x",{read(k.blur[0],c),whole(k.blur[1],c)}},
        {"occlusion blur y",{read(k.blur[1],c),whole(k.blur[0],c)}},
        {"lighting with occlusion",{read(k.constants,p),read(k.normals,p),read(k.halfDepth,p),read(k.capsules,p),read(k.blur[0],p),
                                    read(k.clip,v),over(k.lit,Stage::ColorTarget)}},
    }},.compute={*cull,*occlusion,*x,*y}};
    for(const auto& use:lighting) {
        // (nothing the stage makes may be written by its consumer, and the picture has one declaration)
        for(auto own:{k.halfDepth,k.tiles,k.capsules,k.blur[0],k.blur[1],k.lit})if(use.resource==own)return {};
        stage.passes[6].uses.push_back(use);
    }
    return stage;
}
} // namespace frame_passes
