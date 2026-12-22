// SPDX-License-Identifier: GPL-2.0-or-later
// The ambient occlusion of one view, declared as one stage for the frame planner.
// With capsule samples the game issues seven commands together in one submission:
//   half-depth draw, tile cull, capsule occlusion, screen occlusion draw, blur x, blur y, and the lighting draw that
//   blends both occlusions into the picture.
// Evidence: tests/vulkan_trace/occlusion_lifetime.py (15 of 15 groups of capture layouts11) and the M4 replay of the
// recordings m4ao1 and m4ref1 (the four compute steps whole, in 6 of 6 intervals each).
// What each draw covers: tests/vulkan_trace/occlusion_draws.py on the same capture (3,648, 3,269 and 583 draws): viewport and
// scissor hold the whole render area, three vertices, no culling, no discard in a pixel shader, blending off and all four
// channels written by the two colour draws, depth compare "always" with depth writes on and the stencil write mask 0 for the
// half-depth draw. So the two colour targets are written whole; the half-depth draw writes every depth value and keeps the
// stencil plane.
// DeclareOcclusion says what the stage touches. PlanOcclusion decides from the facts of one frame whether the stage may be
// recorded by us (native/occlusion_live). When work goes to the GPU stays the game's decision (issue 74).
#pragma once
#include <algorithm>
#include <vector>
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
/// Whole writes: the tile list, the capsule target and both blur targets (the replay starts them from other contents
/// and gets the same bytes), the screen occlusion's target and the picture (their draws cover everything, see above).
/// The half-depth draw keeps the stencil plane of its target: that image is not made new by the stage.
/// 8 bytes for each tile of 16x16 texels of the half-size depth.
constexpr u64 OcclusionTileBytes(const Image& half) { return u64((half.width+15)/16)*((half.height+15)/16)*8; }
inline std::optional<OcclusionStage> DeclareOcclusion(const OcclusionShapes& in,const OcclusionKeys& k,
                                                      std::span<const render::PassUse> lighting) {
    using render::Stage;
    if(in.depth.width<2 || in.depth.height<2 || in.depth.format!=130 || in.depth.depth!=1 ||
       in.normals.width!=in.depth.width || in.normals.height!=in.depth.height || in.normals.format!=64 ||
       in.normals.depth!=1 || lighting.empty())return {};
    const Image half{in.depth.width/2,in.depth.height/2,130},mask{half.width,half.height,9};
    const u64 tiles=OcclusionTileBytes(half);
    const std::array<u64,3> cullBytes{4416,tiles,128},occlusionBytes{tiles,4416,32};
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
        {"screen occlusion",{read(k.constants,p),read(k.normals,p),read(k.halfDepth,p),read(k.clip,v),whole(k.blur[0],Stage::ColorTarget)}},
        {"occlusion blur x",{read(k.blur[0],c),whole(k.blur[1],c)}},
        {"occlusion blur y",{read(k.blur[1],c),whole(k.blur[0],c)}},
        {"lighting with occlusion",{read(k.constants,p),read(k.normals,p),read(k.halfDepth,p),read(k.capsules,p),read(k.blur[0],p),
                                    read(k.clip,v),whole(k.lit,Stage::ColorTarget)}},
    }},.compute={*cull,*occlusion,*x,*y}};
    for(const auto& use:lighting) {
        // (nothing the stage makes may be written by its consumer, and the picture has one declaration)
        for(auto own:{k.halfDepth,k.tiles,k.capsules,k.blur[0],k.blur[1],k.lit})if(use.resource==own)return {};
        stage.passes[6].uses.push_back(use);
    }
    return stage;
}

/// One frame's facts for the stage, as the renderer finds them: shapes, sizes in bytes and the storage each name stands for
/// (a backend identity, never a guest address; 0: not known).
struct OcclusionFacts {
    struct Picture {
        Image shape;
        u64 storage{};
    };
    Picture depth, normals;          ///< in: the view's depth and normals
    Picture halfDepth, capsules, lit; ///< the first draw's target, the capsule occlusion's target, the last draw's target
    std::array<Picture,2> blur, tables;
    u64 constantBytes{}, tileBytes{};
    u64 constants{}, tiles{};        ///< storage of the constants block (0 allowed: our own copy) and of the tile list
    bool occluders{};                ///< the frame has capsule samples: the tile cull and the capsule occlusion run
    // Separate opt-in for the branch that selects PS 100. Only supports
    // resident tables and a retained capsule view, as on a warm camera.
    bool screenOnlyAllowed{};
    std::vector<u64> lighting;       ///< storage of what the last draw reads besides the stage's products (at least one)
};
struct OcclusionPlan {
    OcclusionStage stage;
    u32 barriers{};
};
/// The stage planned for one frame, or why not (a static text). Refused: another format than the recorded one,
/// a frame without capsule samples unless explicitly enabled, a target that shares storage with an input or with another target,
/// and whatever the frame planner refuses (a product read before it is made, a pass out of order).
inline std::optional<OcclusionPlan> PlanOcclusion(const OcclusionFacts& f,const char*& why) {
    using namespace render;
    const auto refuse=[&](const char* text)->std::optional<OcclusionPlan>{why=text;return {};};
    if(!f.occluders && !f.screenOnlyAllowed)return refuse("no_capsule_samples");
    const Image half{f.depth.shape.width/2,f.depth.shape.height/2,130},mask{half.width,half.height,9};
    if(f.halfDepth.shape!=half || f.capsules.shape!=mask || f.blur[0].shape!=mask || f.blur[1].shape!=mask)return refuse("target_shape");
    if(f.tables[0].shape!=Image{90,1,103} || f.tables[1].shape!=Image{128,1,103})return refuse("table_shape");
    if(f.lit.shape.width!=f.depth.shape.width || f.lit.shape.height!=f.depth.shape.height || !f.lit.shape.format || f.lit.shape.depth!=1)
        return refuse("picture_shape");
    if(f.constantBytes!=4416 || f.tileBytes!=OcclusionTileBytes(half))return refuse("block_size");
    if(f.lighting.empty())return refuse("lighting_inputs");
    // What the stage writes must be its own memory: no target is an input, and no two targets are one.
    const std::array<u64,6> written{f.halfDepth.storage,f.tiles,f.capsules.storage,f.blur[0].storage,f.blur[1].storage,f.lit.storage};
    std::vector<u64> readOnly{f.depth.storage,f.normals.storage,f.tables[0].storage,f.tables[1].storage};
    readOnly.insert(readOnly.end(),f.lighting.begin(),f.lighting.end());
    for(const u64 s:readOnly)if(!s)return refuse("storage_unknown");
    for(unsigned i=0;i<written.size();i++) {
        if(!written[i])return refuse("storage_unknown");
        for(unsigned j=0;j<i;j++)if(written[i]==written[j])return refuse("targets_share_storage");
        if(std::ranges::find(readOnly,written[i])!=readOnly.end() || (f.constants && written[i]==f.constants))return refuse("target_is_an_input");
    }
    const auto key=[](u32 i){return Key{1,i,1,Kind::Resource};};
    const u32 extras=static_cast<u32>(f.lighting.size());
    const OcclusionKeys k{key(0),key(1),key(2),key(3),key(4),key(5),{key(6),key(7)},key(8),key(9),key(10),key(11),{key(12),key(13)}};
    std::vector<PassUse> lighting;
    for(u32 i=0;i<extras;i++)lighting.push_back({key(14+i),Stage::Pixel});
    auto stage=DeclareOcclusion({f.depth.shape,f.normals.shape},k,lighting);
    if(!stage)return refuse("shape_without_a_rule");
    // The table: what exists before the stage is ready; what the stage makes is pending and names its maker (pass number + 1).
    // All of it is the game's storage (borrowed): we give it contents, we never free or move it.
    ResourceTable table({1,1,1});
    const auto set=[&](u32 index,u64 storage,const Image* image,u32 maker){
        table.Set({key(index),1,1,std::make_shared<Backing>(Backing{storage,0,image?u64{image->width}*image->height*4:4096,1}),
                   maker?Readiness::Pending:Readiness::Ready,maker,image!=nullptr,Provenance::Fixture,Owner::Borrowed,
                   image?image->width:0u,image?image->height:0u,image?image->format:0u,image?1u:0u,image?1u:0u});
    };
    // (storage numbers of blocks we only read and that have no backend object get private numbers above every object's)
    const u64 own=~0ull-64;
    set(0,f.depth.storage,&f.depth.shape,0);
    set(1,f.normals.storage,&f.normals.shape,0);
    set(2,f.lit.storage,&f.lit.shape,f.occluders?7:5);
    set(3,f.constants?f.constants:own+3,nullptr,0);
    set(4,own+4,nullptr,0);
    set(5,own+5,nullptr,0);
    set(6,f.tables[0].storage,&f.tables[0].shape,0);
    set(7,f.tables[1].storage,&f.tables[1].shape,0);
    set(8,own+8,nullptr,0);
    set(9,f.halfDepth.storage,&f.halfDepth.shape,0); // (kept: its stencil plane is older than the stage)
    if(f.occluders) set(10,f.tiles,nullptr,2);
    // Without capsules, slot 2 remains bound but the texture is not
    // produced. Conservatively keep its existing contents through lighting.
    set(11,f.capsules.storage,&f.capsules.shape,f.occluders?3:0);
    set(12,f.blur[0].storage,&f.blur[0].shape,f.occluders?4:2);
    set(13,f.blur[1].storage,&f.blur[1].shape,f.occluders?5:3);
    for(u32 i=0;i<extras;i++)set(14+i,f.lighting[i],nullptr,0);
    if(!f.occluders) {
        stage->passes[1]={};
        stage->passes[2]={};
        stage->compute[0]={};
        stage->compute[1]={};
    }
    std::vector<PassDecl> passes;
    for(const auto& pass:stage->passes)if(!pass.name.empty())passes.push_back(pass);
    const auto plan=PlanFrame(passes,table);
    if(!ok(plan))return refuse("frame_plan_refused");
    const auto& made=std::get<FramePlan>(plan);
    if(made.steps.size()!=(f.occluders?7:5))return refuse("frame_plan_steps");
    for(u32 i=0;i<made.steps.size();i++)if(made.steps[i].pass!=i || made.steps[i].lane!=Lane::Graphics)return refuse("frame_plan_order");
    return OcclusionPlan{std::move(*stage),made.barriers};
}
} // namespace frame_passes
