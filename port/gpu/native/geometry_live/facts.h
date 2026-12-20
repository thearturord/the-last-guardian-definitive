// SPDX-License-Identifier: GPL-2.0-or-later
// facts: what the camera's geometry passes need, as plain values read out of the game, and their conversion into geometry_scene's records. An id is only a
// name here: nothing is followed. Where each is read: geometry_live/reader.cpp. The shadow passes' object facts (shadow_live/facts.h) are the same and reused.
#pragma once
#include <map>
#include <functional>
#include <memory>
#include <unordered_map>
#include "geometry_scene/gbuffer.h"
#include "render_core/importer.h"
#include "shadow_live/facts.h"

namespace geometry::live {
using shadow::live::BufferFact;
using shadow::live::ObjectFact;

struct ProgramName { ///< the two PS4 programs' hashes: the same pair is the same recompiled program (checked over the whole library)
    u32 vertex{}, pixel{};
    auto operator<=>(const ProgramName&) const = default;
};
struct ForwardVariant {
    std::array<u32,4> key{};
    u64 vertex{}, pixel{};
    ProgramName program{};
    bool operator==(const ForwardVariant&) const = default;
};
using ForwardVariants = std::map<std::pair<u64,u64>,ForwardVariant>; // object, material
struct SectionExtra { ProgramName colour, depth; bool operator==(const SectionExtra&) const = default; }; ///< INHERITED: which of its programs the engine's material system chose for the surface on this mesh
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
    bool operator==(const ModelFact&) const = default;
};
struct SurfaceFact {
    SurfaceRec values; ///< without the keys
    std::array<u64, 9> textures{}, more{}; ///< views
    std::vector<u64> vertex_textures, extra;
    std::array<u64, 8> set{};
    u64 shape{}; ///< ShapeOf, as it was read
};
struct ClusterFact {
    u32 instances{};
    BufferFact kept{}, records{}, previous_records{}, args{};
    std::vector<BufferFact> views;
    Published parameters;
    bool operator==(const ClusterFact&) const = default;
};
struct Facts {
    u64 frame{1};
    Camera camera;
    std::optional<int> list_owner; ///< the view owner's + 0x40: above 1 its batches are not split by surface
    bool leading{};
    ForwardVariants sorted_variants; ///< sealed when the camera is published
    std::vector<BodyFact> bodies; ///< category 0, in the engine's order; without `object.detailed` only what selection asks for was read
    std::map<u64, ModelFact> models;
    std::map<u64, SurfaceFact> surfaces;
    std::map<u64, ClusterFact> clusters;
};
/// What of a surface can decide whether it is drawn, where, and whether everything its programs read is there. Not: what its constants and textures are
u64 ShapeOf(const SurfaceFact& s);
/// The same of a body with its model, sections and cluster. A body whose shape was planned once can be planned again: every refusal of geometry_scene's Plan that
/// names a body hangs on these facts alone (tests/geometry_live). `ours`: no pass but ours reads what the engine prepares of it
struct Standing {
    u64 shape{};
    bool ours{};
};
Standing StandingOf(const BodyFact& body, const Facts& facts);
/// What of the shown bodies differs between two readings of one frame, by kind (tests: may a frame be read that early?)
struct Moved { u32 heads{}, sections{}, worlds{}, poses{}, programs{}, models{}, surfaces{}, constants{}; [[nodiscard]] u32 All() const { return heads + sections + worlds + poses + programs + models + surfaces + constants; } };
Moved Compare(const Facts& a, const Facts& b);
/// The scene, with the way back from our keys to the caller's names
struct Scene {
    SceneStore store{1};
    SceneFrame frame;
    ResourceTable table{FrameStamp{}};
    Targets targets;
    std::map<Key, u64> bodies, surfaces, textures;
    std::map<Key, BufferFact> buffers;
};
/// The backend's programs. `number`: its place there, NoProgram when it has none. `edition` grows with every program added: what was missing is asked for again then
struct Catalogue {
    std::function<u32(const ProgramName&, bool instanced, bool coloured)> number;
    u64 edition{};
};
/// Which bodies the camera will draw, from their heads alone: `object.detailed` becomes the answer, so that a reader reads the rest of these only.
/// The scene's own selection (geometry_scene/gbuffer.h, the same rule) must find them all read: a body that was not has no model there
std::optional<Refusal> MarkSeen(Facts& facts, u32& seen);

/// One persistent scene, in which only what changed is edited. After every Sync its plan is the one a fresh Import of the whole frame gives
/// (tests/scene_replay/gbuffer.cpp holds that over every captured frame).
class Mirror {
public:
    /// `facts.frame` must grow from call to call. A refusal leaves nothing behind: the next Sync starts from nothing
    std::optional<Refusal> Sync(const Facts& facts, const Catalogue& programs, u32 width, u32 height);
    [[nodiscard]] const Scene& Get() const { return *scene_; }
    [[nodiscard]] Scene& Get() { return *scene_; }
    /// Where a cluster's two rings of records are: the GPU's cull may step them between the import and the pass, which sets them again
    struct Ring { Key records{}, previous{}; };
    [[nodiscard]] const Ring* RingOf(u64 cluster) const;
    std::shared_ptr<const u8> Generation() const { return generation_; }
    struct Edits { u32 bodies{}, models{}, surfaces{}, clusters{}, resources{}, removed{}, resets{}; };
    [[nodiscard]] const Edits& Last() const { return edits_; } ///< of the last Sync

private:
    struct Body { Key key{}, model{}; BodyFact fact; ModelFact made_of; bool has_model{}; u64 edition{}; /* of the catalogue; ~0: nothing was missing */ Key previous_pose{}; u64 rank{}, seen{}; };
    struct Surface { Key key{}; SurfaceFact fact; };
    struct Cluster { Key key{}; ClusterFact fact; Ring ring; };
    std::optional<Refusal> Edit(const Facts& facts, const Catalogue& programs, u32 width, u32 height, FrameStamp stamp);
    std::unique_ptr<Scene> scene_;
    std::shared_ptr<const u8> generation_;
    std::unordered_map<u64, Body> bodies_;
    std::vector<Body*> order_; ///< by the last Sync's place in the list
    std::unordered_map<u64, Surface> surfaces_;
    std::unordered_map<u64, Cluster> clusters_;
    ResourceNames names_;
    u64 next_rank_{1};
    Edits edits_;
};
/// The whole frame from nothing
std::optional<Refusal> Import(const Facts& facts, const Catalogue& programs, u32 width, u32 height, Scene& out);
} // namespace geometry::live
