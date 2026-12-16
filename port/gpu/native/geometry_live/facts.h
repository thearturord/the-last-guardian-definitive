// SPDX-License-Identifier: GPL-2.0-or-later
// facts: what the camera's geometry passes need, as plain values read out of the game, and their conversion into geometry_scene's records. An id is only a
// name here: nothing is followed. Where each is read: geometry_live/reader.cpp. The shadow passes' object facts (shadow_live/facts.h) are the same and reused.
#pragma once
#include <map>
#include <functional>
#include "geometry_scene/gbuffer.h"
#include "shadow_live/facts.h"

namespace geometry::live {
using shadow::live::BufferFact;
using shadow::live::ObjectFact;

struct ProgramName { ///< the two PS4 programs' hashes: the same pair is the same recompiled program (checked over the whole library)
    u32 vertex{}, pixel{};
    auto operator<=>(const ProgramName&) const = default;
};
struct SectionExtra { ProgramName colour, depth; }; ///< INHERITED: which of its programs the engine's material system chose for the surface on this mesh
struct BodyFact {
    ObjectFact object;
    std::array<float, 16> previous_world{};
    u32 shade{};
    float tag{};
    u8 mark{};
    u64 previous_pose{}; ///< a model
    std::vector<SectionExtra> programs; ///< per section
};
struct ModelFact {
    bool render_data{};
    BufferFact vertices{}, indices{};
    std::array<BufferFact, ModelRec::Streams> streams{};
};
struct SurfaceFact {
    SurfaceRec values; ///< without the keys
    std::array<u64, 9> textures{}, more{}; ///< views
    std::vector<u64> vertex_textures, extra;
    std::array<u64, 8> set{};
};
struct ClusterFact {
    u32 instances{};
    BufferFact kept{}, records{}, previous_records{}, args{};
    std::vector<BufferFact> views;
    Published parameters;
};
struct Facts {
    u64 frame{1};
    Camera camera;
    std::optional<int> list_owner; ///< the view owner's + 0x40: above 1 its batches are not split by surface
    std::vector<BodyFact> bodies; ///< category 0, in the engine's order
    std::map<u64, ModelFact> models;
    std::map<u64, SurfaceFact> surfaces;
    std::map<u64, ClusterFact> clusters;
};
/// The scene, with the way back from our keys to the caller's names
struct Scene {
    SceneStore store{1};
    SceneFrame frame;
    ResourceTable table{FrameStamp{}};
    Targets targets;
    std::map<Key, u64> bodies, surfaces, textures;
    std::map<Key, BufferFact> buffers;
};
/// `number`: a program's place at the backend, NoProgram when it has none
using Catalogue = std::function<u32(const ProgramName&, bool instanced, bool coloured)>;
std::optional<Refusal> Import(const Facts& facts, const Catalogue& number, u32 width, u32 height, Scene& out);
} // namespace geometry::live
