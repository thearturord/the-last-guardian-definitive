// SPDX-License-Identifier: GPL-2.0-or-later
// scene_store: the persistent PC shadow scene. Typed create / update / remove of instances, meshes, materials, lights and resources; Seal()
// publishes an immutable Snapshot that later edits never touch (copy-on-write pages shared with older snapshots, so an unchanged page costs nothing).
#pragma once
#include <limits>
#include <memory>
#include <optional>
#include <vector>
#include "shadow_scene/shadow_core.h"

namespace shadow {

/// Where a fact came from. Unknown provenance takes the refusing path. Only an authoritative producer may retire a record.
enum class Provenance : u8 { Unknown, Fixture, Asset, EngineImport, PassOutput };

enum class Topology : u8 { TriangleList, TriangleStrip, Other };
enum class AlphaMode : u8 { Opaque, Cutout, Blend, Unknown };

/// One primitive of a mesh: an index range into the mesh's index buffer and the material it is drawn with
struct Section {
    Topology topology{Topology::TriangleList};
    u32 first_index{}, index_count{};
    std::int32_t base_vertex{};
    Key material{};
};
enum class PositionFormat : u8 { Unknown, Float3 };
struct MeshRec {
    bool skinned{};     ///< vertex_buffer is a pose: the frame's skinning output (same vertex layout: the depth shader has no skinning variant)
    u64 pose_frame{};   ///< skinned: the frame its producer published that pose for
    bool render_data{}; ///< its render data exists (model + 0x38; the engine makes it at first use: absent = refused, never made here)
    Key index_buffer{}, vertex_buffer{};
    u32 index_bytes{2}; ///< 2 (16-bit) is the only supported size
    u32 vertex_stride{}, position_offset{};
    u32 uv_offset{~0u}; ///< two floats (cutout sections only); ~0 = not supplied
    PositionFormat position{PositionFormat::Unknown};
    std::vector<Section> sections; ///< the object's primitive list (object + 0x68), in order
    Provenance provenance{Provenance::Unknown};
};
/// The vertex program the engine draws the material's depth with. Custom (made from the material's own shader) may move vertices: not made here.
enum class VertexProgram : u8 { Unknown, SharedDepth, Custom };
/// What an alpha-tested section samples: discarded where texture.a < reference, at uv * scale + offset (material constants + 0x34, + 0x10, + 0x18)
struct AlphaTest {
    float reference{std::numeric_limits<float>::quiet_NaN()};
    std::array<float, 4> uv_transform{std::numeric_limits<float>::quiet_NaN(), 0, 0, 0}; ///< scale xy, offset xy
    u32 sampler{}; ///< backend sampler identity, 0 = not supplied
    bool operator==(const AlphaTest&) const = default;
};
struct MaterialRec {
    AlphaMode alpha{AlphaMode::Unknown};
    Key alpha_texture{};  ///< cutout only
    u32 surface_code{};   ///< material + 0x15c (which draw list it goes to: policy::SurfaceKind)
    u32 surface_sub{};    ///< material + 0x158 (splits surface code 2)
    u32 flags{};          ///< material + 0xd4 (0x1 alpha test, 0x200 never drawn, 0x800 not in views whose byte + 0xa40 has 0xc, 0x2e two-sided)
    Provenance provenance{Provenance::Unknown};
    VertexProgram program{VertexProgram::Unknown};
    AlphaTest alpha_test{}; ///< cutout only
};
/// One scene object as its producers published it (no per-frame visibility bit: selection is decided here)
struct InstanceRec {
    Key mesh{};
    Mat34 world{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0}; ///< world from object
    Box bounds{};                    ///< world bounds (component + 0x170 .. + 0x188)
    Provenance bounds_from{Provenance::Unknown};
    u64 bounds_frame{};              ///< the frame its producer published the bounds for
    float occluder_w{std::numeric_limits<float>::quiet_NaN()}; ///< component + 0x18c (the occluder test's plane weight); NaN = not supplied (refused when needed)
    u32 categories{};                ///< bit c: member of category c (scene + 0x88 + 0x18 c); kept apart from the mesh identity
    u32 state_low{}, state_high{};   ///< object + 0x30: low word 0 = not shown; high word 1 = the skinned path
    u32 flags{};                     ///< object + 0x38
    bool component_present{}, component_active{}; ///< object + 0x28 != 0; component + 0x21c != 0
    bool component_bypass{};         ///< component + 0x24 bit 0x10: no frustum test
    bool instance_group{};           ///< object + 0xa0 != 0: an instance group (its instances are selected one by one, not by this box): no frustum test here
    Key group{};                     ///< its instances (GroupRec)
    bool skin_bounds_ready{};        ///< object + 0x18c != 0 (skinned path; else skipped)
    bool skin_force_once{};          ///< object + 0x188 sign bit: forced in once (the engine clears the bit: an inherited side effect)
    bool has_instance_source{};      ///< object + 0x98 whose + 0x38 is the object: instances and model from virtual calls
    bool material_override{};        ///< object + 0xa8 taken (flags bit 0x40 clear, its id equal to the model's)
    Provenance provenance{Provenance::Unknown};
};
/// Which instances the engine's GPU cull keeps for a view pass. Sphere: the instance's sphere against the six planes, one unit of margin, nothing else
/// (compute eb218825): leaving it out can only add geometry outside the view, so every instance may be drawn. SphereFacing: also drops instances
/// whose surface normal faces away (a3c4525b): those would change the depth, so the kept list itself is needed.
enum class GroupRule : u8 { Unknown, Sphere, SphereFacing };
/// Rigid: position = instance matrix * (vertex * scale). Swing: the fur / swing variants also bend the vertex (not made here).
enum class GroupShape : u8 { Unknown, Rigid, Swing };
struct GroupRec {
    static constexpr u32 RecordBytes = 128; ///< rows 0-2: world from instance (3 x 4); row 4: scale (x: xy, y: z); row 7 w: the sphere's radius
    u32 instances{};
    Key records{};                    ///< `instances` records
    GroupRule rule{GroupRule::Unknown};
    GroupShape shape{GroupShape::Unknown};
    bool sections_share_instances{};  ///< every section draws the same instances (proven; only asked for groups of several sections)
    Key list{}, args{};               ///< the engine's kept indices for this light pass (u32 each) and its indirect arguments: SphereFacing only
    u64 list_frame{};                 ///< the frame they were published for
    u32 pass{~0u};                    ///< this light's pass (0 .. 8): arguments at (section * 9 + pass) * 0x18
    Provenance provenance{Provenance::Unknown};
};
struct LightRec {
    Vec3 eye{};                       ///< the light view's eye (shadow camera snapshot + 0x190)
    Mat44 clip_from_world{};          ///< the shadow camera's view-projection (camera + 0x280): the frustum is derived from it
    bool cached{};                    ///< light + 0x238 bit 3: the cached path (refused)
    float viewport_scale{1.f};        ///< light view data + 0xc: the viewport is the target / scale, centred; above 1 the border step runs (refused)
    Provenance provenance{Provenance::Unknown};
};
struct ResourceRec {
    u64 bytes{}; ///< logical size (versions and backing storage are per frame: resources.h)
    Provenance provenance{Provenance::Unknown};
};

template <typename R> struct KindOf;
template <> struct KindOf<InstanceRec> { static constexpr Kind value = Kind::Instance; };
template <> struct KindOf<MeshRec> { static constexpr Kind value = Kind::Mesh; };
template <> struct KindOf<MaterialRec> { static constexpr Kind value = Kind::Material; };
template <> struct KindOf<LightRec> { static constexpr Kind value = Kind::Light; };
template <> struct KindOf<ResourceRec> { static constexpr Kind value = Kind::Resource; };
template <> struct KindOf<GroupRec> { static constexpr Kind value = Kind::Group; };

/// A dense table of one record type in pages of 64 slots. A page shared with a sealed snapshot is copied before its first write.
template <typename R>
struct Table {
    static constexpr u32 PageSize = 64;
    struct Slot {
        u32 generation{};
        u64 version{}; ///< content version of the record (bumped by every update)
        std::optional<R> value;
    };
    using Page = std::array<Slot, PageSize>;
    std::vector<std::shared_ptr<Page>> pages;
    std::vector<u32> free_list;
    u32 count{};

    Slot* At(u32 index) {
        if (index >= count) return nullptr;
        auto& p = pages[index / PageSize];
        if (p.use_count() > 1) p = std::make_shared<Page>(*p); // (copy on write: the sealed page stays as it was)
        return &(*p)[index % PageSize];
    }
    const Slot* Peek(u32 index) const {
        return index < count ? &(*pages[index / PageSize])[index % PageSize] : nullptr;
    }
    u32 Allocate() {
        if (!free_list.empty()) {
            const u32 i = free_list.back();
            free_list.pop_back();
            return i;
        }
        if (count % PageSize == 0) pages.push_back(std::make_shared<Page>());
        return count++;
    }
};

/// Sealed, immutable view of one table
template <typename R>
struct Frozen {
    std::vector<std::shared_ptr<const typename Table<R>::Page>> pages;
    u32 count{};
    const typename Table<R>::Slot* Slot(u32 index) const {
        return index < count ? &(*pages[index / Table<R>::PageSize])[index % Table<R>::PageSize] : nullptr;
    }
};

struct SnapshotData {
    FrameStamp stamp{};
    Frozen<InstanceRec> instances;
    Frozen<MeshRec> meshes;
    Frozen<MaterialRec> materials;
    Frozen<LightRec> lights;
    Frozen<ResourceRec> resources;
    Frozen<GroupRec> groups;
    std::vector<Key> changed, removed; ///< since the previous seal (dirty set)
};

/// An immutable frame of the scene. Copyable (shares the data); safe to read from any thread; never sees later edits.
class Snapshot {
public:
    Snapshot() = default;
    explicit Snapshot(std::shared_ptr<const SnapshotData> d) : d_(std::move(d)) {}
    [[nodiscard]] const FrameStamp& Stamp() const { return d_->stamp; }
    [[nodiscard]] const std::vector<Key>& Changed() const { return d_->changed; }
    [[nodiscard]] const std::vector<Key>& Removed() const { return d_->removed; }
    template <typename R>
    const R* Get(Key k) const {
        if (k.kind != KindOf<R>::value || k.epoch != d_->stamp.load) return nullptr;
        const auto* s = FrozenOf<R>().Slot(k.index);
        return s != nullptr && s->value && s->generation == k.generation ? &*s->value : nullptr;
    }
    template <typename R>
    u64 VersionOf(Key k) const {
        const R* r = Get<R>(k);
        return r != nullptr ? FrozenOf<R>().Slot(k.index)->version : 0;
    }
    /// Dense iteration in index order (the store's order: deterministic, independent of any engine list)
    template <typename R, typename Fn>
    void ForEach(Fn&& fn) const {
        const auto& f = FrozenOf<R>();
        for (u32 i = 0; i < f.count; ++i) {
            const auto* s = f.Slot(i);
            if (s->value) fn(Key{d_->stamp.load, i, s->generation, KindOf<R>::value}, *s->value);
        }
    }
    [[nodiscard]] bool Valid() const { return d_ != nullptr; }

private:
    template <typename R>
    const Frozen<R>& FrozenOf() const {
        if constexpr (std::is_same_v<R, InstanceRec>) return d_->instances;
        else if constexpr (std::is_same_v<R, MeshRec>) return d_->meshes;
        else if constexpr (std::is_same_v<R, MaterialRec>) return d_->materials;
        else if constexpr (std::is_same_v<R, LightRec>) return d_->lights;
        else if constexpr (std::is_same_v<R, GroupRec>) return d_->groups;
        else return d_->resources;
    }
    std::shared_ptr<const SnapshotData> d_;
};

/// The mutable side, owned by one thread (the producer adapter). Edits go to the working pages; Seal() freezes them.
class SceneStore {
public:
    explicit SceneStore(u64 epoch) : epoch_(epoch) {}
    template <typename R>
    Result<Key> Create(R r) {
        if (r.provenance == Provenance::Unknown) return Refusal{Code::InvalidRecord, {}, "unknown provenance"};
        auto& t = TableOf<R>();
        const u32 i = t.Allocate();
        auto* s = t.At(i);
        ++s->generation;
        s->version = 1;
        s->value = std::move(r);
        const Key k{epoch_, i, s->generation, KindOf<R>::value};
        changed_.push_back(k);
        return k;
    }
    template <typename R>
    std::optional<Refusal> Update(Key k, R r) {
        if (auto bad = Check<R>(k)) return bad;
        if (r.provenance == Provenance::Unknown) return Refusal{Code::InvalidRecord, k, "unknown provenance"};
        auto* s = TableOf<R>().At(k.index);
        ++s->version;
        s->value = std::move(r);
        changed_.push_back(k);
        return std::nullopt;
    }
    /// Retirement needs proof from an authoritative producer: a record is never inferred dead from not being seen
    template <typename R>
    std::optional<Refusal> Remove(Key k, Provenance proof) {
        if (auto bad = Check<R>(k)) return bad;
        if (proof == Provenance::Unknown || proof == Provenance::PassOutput) return Refusal{Code::NoRetireProof, k, "retirement needs its producer"};
        auto& t = TableOf<R>();
        t.At(k.index)->value.reset();
        t.free_list.push_back(k.index);
        removed_.push_back(k);
        return std::nullopt;
    }
    template <typename R>
    const R* Peek(Key k) const {
        if (k.kind != KindOf<R>::value || k.epoch != epoch_) return nullptr;
        const auto* s = const_cast<SceneStore*>(this)->TableOf<R>().Peek(k.index);
        return s != nullptr && s->value && s->generation == k.generation ? &*s->value : nullptr;
    }
    /// A world change (level load): every handle of the old epoch dies; sealed snapshots keep their data
    void ResetWorld(u64 epoch);
    Result<Snapshot> Seal(FrameStamp stamp);
    [[nodiscard]] u64 Epoch() const { return epoch_; }

private:
    template <typename R>
    std::optional<Refusal> Check(Key k) const {
        if (k.kind != KindOf<R>::value) return Refusal{Code::WrongKind, k, {}};
        if (k.epoch != epoch_) return Refusal{Code::WrongEpoch, k, {}};
        if (Peek<R>(k) == nullptr) return Refusal{Code::DeadHandle, k, {}};
        return std::nullopt;
    }
    template <typename R>
    Table<R>& TableOf() {
        if constexpr (std::is_same_v<R, InstanceRec>) return instances_;
        else if constexpr (std::is_same_v<R, MeshRec>) return meshes_;
        else if constexpr (std::is_same_v<R, MaterialRec>) return materials_;
        else if constexpr (std::is_same_v<R, LightRec>) return lights_;
        else if constexpr (std::is_same_v<R, GroupRec>) return groups_;
        else return resources_;
    }
    template <typename R>
    static Frozen<R> Freeze(const Table<R>& t) {
        Frozen<R> f;
        f.count = t.count;
        f.pages.assign(t.pages.begin(), t.pages.end());
        return f;
    }
    u64 epoch_;
    u64 last_frame_{};
    Table<InstanceRec> instances_;
    Table<MeshRec> meshes_;
    Table<MaterialRec> materials_;
    Table<LightRec> lights_;
    Table<ResourceRec> resources_;
    Table<GroupRec> groups_;
    std::vector<Key> changed_, removed_;
};
} // namespace shadow
