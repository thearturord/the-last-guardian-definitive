// SPDX-License-Identifier: GPL-2.0-or-later
// scene: what the geometry passes know of the world, as records in render_core's store: bodies placed in it, models, surfaces and clusters of instances.
// No engine pointer, list or draw is in them. Where each fact was measured: geometry_scene/SOURCES.md.
#pragma once
#include <array>
#include <vector>
#include "render_core/cull.h"
#include "render_core/scene.h"

namespace geometry {
using namespace render;

/// Constant bytes as their producer published them for the frame (its own version, never a later one)
using Published = std::vector<u8>;
constexpr u32 NoProgram = ~0u;

/// One object of the world. `placed`: what every pass knows of it (render_core/scene.h)
struct BodyRec {
    static constexpr Kind RecordKind = Kind::Instance;
    InstanceRec placed;
    u64 rank{}; ///< when the world learned of it: decides between bodies at one distance, the same way for as long as they live
    Mat44 world{}, previous_world{}; ///< row vectors: p' = p * world
    u32 placement{};     ///< how its programs place a vertex (object + 0x50)
    u32 shade{};         ///< skinned only (object + 0x160)
    float tag{};         ///< object + 0x64
    bool marked{};       ///< its texels carry the second stencil bit (object + 0x40 is 2 or 3)
    Key previous_pose{}; ///< skinned: last frame's vertices
    bool special{};      ///< drawn through a special entry of the engine's (object + 0x98): not understood
    Provenance provenance{Provenance::Unknown};
};
struct ModelSection {
    u32 first{}, count{}; ///< indices
    Key surface{};
    u32 colour{NoProgram}, depth{NoProgram}; ///< the recompiled programs the surface asks for here, by the backend's number
};
struct ModelRec {
    static constexpr Kind RecordKind = Kind::Mesh;
    static constexpr u32 Streams = 16;
    Key vertices{}, indices{};
    std::array<Key, Streams> streams{}; ///< further per-vertex or per-model data; invalid: the model has none there
    std::vector<ModelSection> sections;
    Provenance provenance{Provenance::Unknown};
};
struct SurfaceRec {
    static constexpr Kind RecordKind = Kind::Material;
    u32 code{}, sub{}, flags{}; ///< material + 0x15c, + 0x158, + 0xd4
    u32 sort_key{}; ///< first eligible section orders each sorted group (material + 0x160)
    Published constants, second; ///< 160 bytes each; empty: it has none
    std::array<Key, 9> textures{}, more{};
    std::vector<Key> vertex_textures, extra;
    bool has_set{}; ///< it brings a parameter set: up to seven vectors and eight textures
    std::array<float, 28> parameters{};
    std::array<Key, 8> set{};
    u32 set_stages{}; ///< 1 pixel, 2 vertex
    Provenance provenance{Provenance::Unknown};
};
/// Instances the GPU culls for the view before the passes
struct ClusterRec {
    static constexpr Kind RecordKind = Kind::Group;
    u32 instances{};
    Key kept{}, records{}, previous_records{}, args{};
    u64 args_step{}; ///< from one section's arguments to the next
    std::vector<Key> views;
    Published parameters;
    Provenance provenance{Provenance::Unknown};
};
using SceneStore = Store<BodyRec, ModelRec, SurfaceRec, ClusterRec, ResourceRec>;
using SceneFrame = SceneStore::Sealed;

using Vec4 = std::array<float, 4>;
/// The camera, its world and what it was one frame before
struct Camera {
    // selection
    Mat44 cull_clip{};
    Vec3 cull_eye{};
    std::vector<OccluderVolume> occluders;
    // drawing
    Mat44 view{}, projection{}, clip{}, previous_clip{}; ///< row vectors
    Vec4 eye{}, previous_eye{};
    Vec4 forward{}, previous_back{};
    // the world around it
    Vec3 grid_origin{};
    float grid_scale{};
    bool has_grid{}, has_sun{};
    Vec3 sun{};
    Vec4 haze{};
    Vec3 wind{};
    float wind_rate{};
    u32 flags{};
};
} // namespace geometry
