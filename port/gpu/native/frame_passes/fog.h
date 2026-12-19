// SPDX-License-Identifier: GPL-2.0-or-later
// The volumetric fog of one view, declared as one stage for the frame planner: the light volume and the two programs that
// follow it. The game issues all three on its async compute context:
//   S15 (shadowed lights): lightvolume_cs_lightvolume 572b61b9 writes this frame's volume from the shadow maps, the spot
//       lights and the previous frame's volume (the history pair H = env set + 0x50: two 3D textures that change places
//       every frame);
//   S22 (compute branch): lightvolumerasterize 8bcef68b lays the new volume over the view's depth into a 160x90 picture,
//       lightvolumechromaticaberration 8d146043 makes a second picture from it.
// Slots by the game's own reflection (KB gpu_shader_resources): the volume reads SRV 0..3 (four shaft textures), 4..7 (four
// shadow maps), 8 and 9 (spot and gobo light tables, 1,472 and 94,208 bytes), 11 (the previous volume), CB 0 (view, 688),
// 6 (lights, 192), 7 (post, 608), 12 (volume constants, 16) and writes UAV 0. SRV 10 is set by the game and not read.
// The rasterize reads SRV 1 (depth) and 3 (the new volume), CB 0, 7 and 12 and writes UAV 0; the aberration reads SRV 0
// (the rasterized picture), CB 7 and writes UAV 0.
// Evidence for the order and the lifetimes: tests/vulkan_trace/fog_lifetime.py (15 fogs of capture layouts11) and the
// recordings m4ref1 and m4fog1 (tests/scene_replay/fog_live.cpp). PlanFog decides from one frame's facts whether the stage
// may be recorded by us (native/fog_live). The queue (the game's async context) and when work goes to the GPU stay the game's
// (issue 74).
#pragma once
#include <algorithm>
#include <map>
#include <vector>
#include "frame_passes/declare.h"

namespace frame_passes {
struct FogFacts {
    struct Picture {
        Image shape;
        u64 storage{};
    };
    std::array<Picture,4> shafts, shadows; ///< SRV 0..3 and 4..7 of the volume, in slot order
    Picture history, volume;               ///< SRV 11 (the previous frame's volume) and UAV 0 (this frame's)
    Picture depth;                         ///< SRV 1 of the rasterize: the view's depth
    Picture raster, aberrated;             ///< UAV 0 of the rasterize and of the aberration
    u64 viewBytes{}, lightBytes{}, postBytes{}, constantBytes{}, spotBytes{}, goboBytes{};
    u64 spots{}, gobos{};                  ///< storage of the two light tables
    bool shadowed{};                       ///< the frame has shadowed lights: the game runs 572b61b9 (else another program)
    bool followers{true};                  ///< the compute branch of S22 runs (else a pixel branch: not this stage)
};
struct FogStage {
    std::array<render::PassDecl,3> passes;
    std::array<Work,3> compute; ///< volume, rasterize, aberration
};
struct FogPlan {
    FogStage stage;
    u32 barriers{};
};

/// The stage planned for one frame, or why not (a static text). Refused: no shadowed lights or the pixel branch (other
/// programs), block sizes and shapes the census did not see, a history that is the volume itself, a target that shares
/// storage with an input or with another target, storage nobody can name, and whatever the frame planner refuses.
/// Whole writes: the volume (the replay starts it from other contents and gets the same bytes: every texel of its 128 slices)
/// and both pictures (20x12 groups of 8x8 cover 160x90; same proof on a recording that holds them).
inline std::optional<FogPlan> PlanFog(const FogFacts& f,const char*& why) {
    using namespace render;
    const auto refuse=[&](const char* text)->std::optional<FogPlan>{why=text;return {};};
    if(!f.shadowed)return refuse("not_shadowed");
    if(!f.followers)return refuse("pixel_branch");
    if(f.viewBytes!=688 || f.lightBytes!=192 || f.postBytes!=608 || f.constantBytes!=16 || f.spotBytes!=1472 || f.goboBytes!=94208)
        return refuse("block_size");
    if(f.volume.shape!=f.history.shape || f.volume.shape.format!=97 || f.volume.shape.depth!=128)return refuse("volume_shape");
    if(f.raster.shape!=f.aberrated.shape || f.raster.shape.format!=122 || f.raster.shape.depth!=1)return refuse("picture_shape");
    if(f.depth.shape.width!=2*f.raster.shape.width || f.depth.shape.height!=2*f.raster.shape.height || f.depth.shape.format!=130)
        return refuse("depth_shape");
    // The three rules of the census (work.h), with the images in the order the recorded programs bind them. The census saw
    // the four shaft textures as three 8x8 and one 512x512 in that order; which slot holds which is the scene's (each light's
    // projector texture): the rule is asked for them as a set, smaller first.
    std::array<Image,4> shafts{f.shafts[0].shape,f.shafts[1].shape,f.shafts[2].shape,f.shafts[3].shape};
    std::ranges::stable_sort(shafts,{},[](const Image& i){return u64{i.width}*i.height;});
    const std::array<u64,6> volumeBytes{688,608,16,192,1472,94208};
    const std::array<Image,10> volumeImages{f.shadows[0].shape,f.shadows[1].shape,f.shadows[2].shape,f.shadows[3].shape,
                                            shafts[0],shafts[1],shafts[2],shafts[3],f.history.shape,f.volume.shape};
    const std::array<u64,3> rasterBytes{16,688,608};
    const std::array<Image,3> rasterImages{f.raster.shape,f.depth.shape,f.volume.shape};
    const std::array<u64,1> aberrationBytes{608};
    const std::array<Image,2> aberrationImages{f.aberrated.shape,f.raster.shape};
    const auto volume=Plan(0x572b61b9,volumeBytes,volumeImages),raster=Plan(0x8bcef68b,rasterBytes,rasterImages),
               aberration=Plan(0x8d146043,aberrationBytes,aberrationImages);
    if(!volume || !raster || !aberration)return refuse("shape_without_a_rule");
    // (each rule's written binding must be the one declared below: the volume its last image, each picture its first)
    if(volume->writeBuffers || volume->writeImages!=(1u<<9) || raster->writeBuffers || raster->writeImages!=1u ||
       aberration->writeBuffers || aberration->writeImages!=1u)return refuse("rule_writes");
    // (the groups cover the targets: 8x8 texels a group, every slice of the volume inside one group)
    const auto covers=[](const Work& w,const Image& i){return w.groups[0]*8>=i.width && w.groups[1]*8>=i.height && w.groups[2]==1;};
    if(!covers(*volume,f.volume.shape) || !covers(*raster,f.raster.shape) || !covers(*aberration,f.aberrated.shape))return refuse("groups_short");
    // What the stage writes must be its own memory: no target is an input, no two targets are one, and the history is the other
    // texture of the pair.
    if(f.history.storage==f.volume.storage)return refuse("history_is_the_volume");
    std::vector<u64> readOnly{f.history.storage,f.depth.storage,f.spots,f.gobos};
    for(const auto& p:f.shafts)readOnly.push_back(p.storage);
    for(const auto& p:f.shadows)readOnly.push_back(p.storage);
    for(const u64 s:readOnly)if(!s)return refuse("storage_unknown");
    const std::array<u64,3> written{f.volume.storage,f.raster.storage,f.aberrated.storage};
    for(unsigned i=0;i<written.size();i++) {
        if(!written[i])return refuse("storage_unknown");
        for(unsigned j=0;j<i;j++)if(written[i]==written[j])return refuse("targets_share_storage");
        if(std::ranges::find(readOnly,written[i])!=readOnly.end())return refuse("target_is_an_input");
    }
    // Keys: one per distinct storage (three shaft slots of the cave hold one texture), the blocks and products apart
    ResourceTable table({1,1,1});
    std::map<u64,Key> keys;
    u32 next=0;
    const u64 own=~0ull-64; // (storage numbers of blocks with no backend object, above every object's)
    const auto key=[&](u64 storage,const Image* image,u32 maker)->Key{
        if(const auto it=keys.find(storage);it!=keys.end())return it->second;
        const Key k{1,next++,1,Kind::Resource};
        table.Set({k,1,1,std::make_shared<Backing>(Backing{storage,0,image?u64{image->width}*image->height*image->depth*8:4096,1}),
                   maker?Readiness::Pending:Readiness::Ready,maker,image!=nullptr,Provenance::Fixture,Owner::Borrowed,
                   image?image->width:0u,image?image->height:0u,image?image->format:0u,image?1u:0u,image?1u:0u});
        return keys[storage]=k;
    };
    const Key view=key(own+1,nullptr,0),lights=key(own+2,nullptr,0),post=key(own+3,nullptr,0),constants=key(own+4,nullptr,0),
              spots=key(f.spots,nullptr,0),gobos=key(f.gobos,nullptr,0),
              // (the previous frame's volume: made before this stage, by the fog of the frame before; ready here)
              history=key(f.history.storage,&f.history.shape,0),depth=key(f.depth.storage,&f.depth.shape,0),
              volumeKey=key(f.volume.storage,&f.volume.shape,1),rasterKey=key(f.raster.storage,&f.raster.shape,2),
              aberratedKey=key(f.aberrated.storage,&f.aberrated.shape,3);
    const Stage c=Stage::Compute;
    const auto read=[&](Key k){return PassUse{k,c};};
    const auto whole=[&](Key k){return PassUse{k,c,true};};
    std::vector<PassUse> volumeUses{read(view),read(lights),read(post),read(constants),read(spots),read(gobos)};
    std::vector<Key> seen;
    for(const auto* group:{&f.shafts,&f.shadows})for(const auto& p:*group){
        const Key k=key(p.storage,&p.shape,0);
        if(std::ranges::find(seen,k)==seen.end())seen.push_back(k),volumeUses.push_back(read(k));
    }
    volumeUses.push_back(read(history));
    volumeUses.push_back(whole(volumeKey));
    FogStage stage{.passes={{
        {"fog volume",std::move(volumeUses)},
        {"fog rasterize",{read(view),read(post),read(constants),read(depth),read(volumeKey),whole(rasterKey)}},
        {"fog aberration",{read(post),read(rasterKey),whole(aberratedKey)}},
    }},.compute={*volume,*raster,*aberration}};
    const std::vector<PassDecl> passes(stage.passes.begin(),stage.passes.end());
    const auto plan=PlanFrame(passes,table);
    if(!ok(plan))return refuse("frame_plan_refused");
    const auto& made=std::get<FramePlan>(plan);
    if(made.steps.size()!=3)return refuse("frame_plan_steps");
    for(u32 i=0;i<3;i++)if(made.steps[i].pass!=i || made.steps[i].lane!=Lane::Graphics)return refuse("frame_plan_order");
    return FogPlan{std::move(stage),made.barriers};
}
} // namespace frame_passes
