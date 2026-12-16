// SPDX-License-Identifier: GPL-2.0-or-later
// facts: one spotlight view as plain values copied out of the running game, and their conversion into the shadow scene's own records. No engine pointer
// is followed here: an id is only a name. The offline replay feeds captured facts through this same conversion (tests/shadow_scene/replay).
// Where each field is read: shadow_live/reader.cpp; what each rule rests on: shadow_scene/SOURCES.md.
#pragma once
#include <map>
#include <unordered_map>
#include <optional>
#include <vector>
#include "shadow_scene/depth_planner.h"
#include "shadow_scene/resources.h"
#include "shadow_scene/visibility.h"

namespace shadow::live {
/// The engine's depth programs (hash of the PS4 program), as measured
namespace program {
constexpr u32 Plain = 0x1368e5e0, Alpha = 0xf2a5da62, AlphaUv1 = 0x88d4f2fa, Packed = 0xea6c07aa, GroupRigid = 0xe8d59226, GroupBlend = 0x10494634;
constexpr u32 OwnA = 0xfa5b2213, OwnB = 0xcf160a2c, OwnC = 0x068633c9, OwnCells = 0x5c9208f2; // materials' own: the shared position
constexpr u32 PsNone = 0x26c53528, PsAlpha = 0x268b7235, PsFloorOnlyA = 0x3d3f374d, PsFloorOnlyB = 0x3d9b374e, PsFloor = 0x678e1591, PsDither = 0x8fd8eb89, PsDitherC = 0x6f14820b;
} // namespace program

struct BufferFact {
    u64 address{}, bytes{}; ///< address 0: not there
    u32 stride{}; ///< the descriptor's element size (the vertices: 4, see VertexBytes)
    bool operator==(const BufferFact&) const = default;
};
/// A GCN buffer descriptor (four words)
BufferFact DecodeBuffer(const std::array<u32, 4>& v);

constexpr u32 VertexBytes = 32; ///< a depth vertex: the programs' own step, not the descriptor's
/// The per-vertex streams a model may own, with their shader resource slots (40 + n)
enum class Stream : u8 { PackedMatrices, PackedIds, SecondUv, BlendWeights, CellTable, CellIds, Count };
constexpr std::array<u32, static_cast<std::size_t>(Stream::Count)> StreamEntry{0, 1, 6, 7, 8, 11};
struct ModelFact {
    bool render_data{};
    bool streams_known{}; ///< the model's stream table was read: an empty entry then means the model has none
    BufferFact vertices{}, indices{};
    std::array<BufferFact, static_cast<std::size_t>(Stream::Count)> streams{};
    [[nodiscard]] const BufferFact& At(Stream s) const { return streams[static_cast<std::size_t>(s)]; }
    [[nodiscard]] BufferFact& At(Stream s) { return streams[static_cast<std::size_t>(s)]; }
};
struct MaterialFact {
    u32 surface_code{}, surface_sub{}, flags{}; ///< material + 0x15c, + 0x158, + 0xd4
    u32 word_d0{};                              ///< + 0xd0: bit 0 the second uv set
    u32 own_word{};                             ///< its object + 0x48, word + 0x28: bit 0 an own depth program (0 without the object)
    std::optional<std::array<float, 40>> constants{}; ///< the 160 bytes of its constant buffer of this frame
    std::optional<float> columns{};             ///< OwnCells: its own parameter list (+ 0x178, + 0x180 vectors; constant slot 12), vector 1 z (absent: a shorter list)
    u64 constants_from{};                       ///< reports only: the buffer object they were read through (one of three per material, the render object's index picks)
    u64 texture{};                              ///< the view its alpha comes from (pixel slot 0)
    u32 own_vertex_program{};                   ///< INHERITED: the hash of its own program, learned from the game's draws (0: not seen yet)
    [[nodiscard]] bool Own() const { return (own_word & 1) != 0 || (flags & 0x100) != 0; }
};
struct GroupFact {
    u32 instances{};
    int cull{-1};                        ///< the cull the engine runs on it (group + 0xac): 0 sphere, 53 sphere and facing
    BufferFact records{}, list{}, args{}; ///< list and args: this light pass, as the engine's cull leaves them
};
struct SectionFact {
    u64 id{}; ///< the engine's primitive (reports only)
    u64 material{};
    u32 first{}, triangles{};
};
struct ObjectFact {
    u64 id{};
    u32 state_low{}, state_high{}, flags{}, path{}; ///< + 0x30, + 0x38, + 0x34
    bool component{}, component_active{}, component_bypass{};
    std::array<float, 8> box{};    ///< component + 0x170: lo xyz, -, hi xyz, occluder weight
    std::array<float, 16> world{}; ///< component + 0x190, as the engine keeps it (row vectors)
    bool skin_ready{}, skin_force{}, source{}, material_override{}, detail_lists{};
    bool may_skip{}; ///< + 0x3a bit 0: the engine may leave sections out after an occlusion query
    u32 base_vertex{};
    u64 model{}, group{};
    u64 section_list{}; u32 section_count{}; ///< where its sections are read (only to see that they are still the same ones)
    std::vector<SectionFact> sections;
    bool detailed{true}; ///< its sections, model, materials and group were read for this frame (a persistent importer keeps the rest as it was: they are not casters)
};
struct ViewFacts {
    u64 frame{1};
    u32 slot{};                      ///< the atlas slot drawn (the planner takes 0 only)
    u32 pass{1};                     ///< the light pass the engine culls the groups for (the light's place in the chain + 1)
    bool cached{};
    Vec3 eye{};
    Mat44 clip_from_world{};
    std::vector<OccluderVolume> occluders;
    std::optional<LightCamera> camera{};
    std::optional<int> list_owner{}; ///< the view owner's + 0x40
    std::optional<u8> view_bits{};   ///< the frame view's byte + 0xa40
    float second_reference{std::numeric_limits<float>::quiet_NaN()}; ///< the pass block + 0x1a0: the reference every own program also tests
    u32 sampler{};                   ///< the pass's texture sampler, by the caller's number (0: not known)
    std::vector<ObjectFact> objects; ///< category 0, in the engine's order
    std::map<u64, ModelFact> models;
    std::map<u64, MaterialFact> materials;
    std::map<u64, GroupFact> groups;
};

/// The converted view, with the way back from our keys to the caller's names
struct Scene {
    SceneStore store{1};
    Snapshot snap;
    ResourceTable table{FrameStamp{}};
    Key light{}, atlas{};
    TargetLease target{};
    std::unordered_map<u32, std::size_t> objects; ///< instance index -> ViewFacts::objects
    [[nodiscard]] std::size_t ObjectOf(Key instance) const { return objects.at(instance.index); }
    std::map<Key, u64> materials;
    std::map<Key, BufferFact> buffers;
    std::map<Key, u64> textures;
};
/// The depth state every captured spot draw had (tests/shadow_scene: device.txt)
DepthState MeasuredDepthState();
/// Facts -> records. A fact that is missing stays missing (the planner refuses what needs it); a record the store refuses is reported.
std::optional<Refusal> Import(const ViewFacts& facts, Scene& out);
/// The same from frame to frame: one persistent scene, in which only what changed is edited. After each Sync its plan is the one a fresh Import of the same
/// facts gives (test_s7 checks that); an object whose facts are not `detailed` keeps its mesh, and must not be drawn in that frame.
class Mirror {
public:
    /// `facts.frame` must grow from call to call
    std::optional<Refusal> Sync(const ViewFacts& facts);
    [[nodiscard]] const shadow::live::Scene& Get() const { return *scene_; }
    [[nodiscard]] shadow::live::Scene& Get() { return *scene_; }
    /// The object's instance (invalid: not known)
    [[nodiscard]] Key KeyOf(u64 object) const;
    /// The facts its records were made from: the last detailed ones, moved along with its heads
    [[nodiscard]] const ObjectFact* FactOf(u64 object) const;
    /// `head` and the materials it was made with are what they were at the last Sync (a material not in `materials`: not known, false)
    [[nodiscard]] bool Unchanged(const ObjectFact& head, const std::unordered_map<u64, MaterialFact>& materials) const;
    struct Edits { u32 instances{}, meshes{}, materials{}, groups{}, resources{}, removed{}, resets{}; };
    [[nodiscard]] const Edits& Last() const { return edits_; } ///< of the last Sync

private:
    struct Object { Key instance{}, mesh{}; ObjectFact fact; ModelFact model; bool has_model{}; u64 seen{}; };
    struct Material { Key key{}; MaterialFact fact; float second_reference{}; u32 sampler{}; };
    struct Range { u64 address{}, bytes{}; bool operator==(const Range&) const = default; };
    struct RangeHash { std::size_t operator()(const Range& r) const { return static_cast<std::size_t>((r.address ^ r.bytes * 0x9e3779b97f4a7c15ull) * 0xff51afd7ed558ccdull >> 17); } };
    std::optional<Refusal> Edit(const ViewFacts& facts, FrameStamp stamp);
    std::unique_ptr<shadow::live::Scene> scene_;
    std::unordered_map<u64, Object> objects_;
    std::vector<Object*> order_; ///< by the last Sync's object index
    std::unordered_map<u64, Material> materials_;
    std::unordered_map<u64, Key> groups_, textures_;
    std::unordered_map<Range, Key, RangeHash> ranges_;
    u64 next_image_{3};
    Edits edits_;
};
ViewRequest RequestOf(const ViewFacts& facts, const Scene& scene);
} // namespace shadow::live
