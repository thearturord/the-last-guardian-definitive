// SPDX-License-Identifier: GPL-2.0-or-later
// scene: the engine's scene as records, for any pass: what is placed where, with which mesh, sections, materials and instances. No pass's decision is in them.
// Where each fact was measured: shadow_scene/SOURCES.md.
#pragma once
#include <bit>
#include <limits>
#include <optional>
#include <vector>
#include "render_core/store.h"

namespace render {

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
/// How an index reaches its vertex (the engine decides it per mesh). Plain: index + base vertex. Packed (program ea6c07aa, several placed copies merged into
/// one mesh): index + base vertex names a u32 of `packed_ids`, low 22 bits the vertex, high 10 bits the row of `packed_matrices` that places it.
enum class VertexFetch : u8 { Unknown, Plain, Packed };
struct MeshRec {
    static constexpr Kind RecordKind = Kind::Mesh;
    bool skinned{};     ///< vertex_buffer is a pose: the frame's skinning output (same vertex layout: the depth shader has no skinning variant)
    u64 pose_frame{};   ///< skinned: the frame its producer published that pose for
    bool render_data{}; ///< its render data exists (model + 0x38; the engine makes it at first use: absent = refused, never made here)
    Key index_buffer{}, vertex_buffer{};
    u32 index_bytes{2}; ///< 2 (16-bit) is the only supported size
    u32 vertex_stride{}, position_offset{};
    u32 uv_offset{~0u}; ///< two floats (cutout sections only); ~0 = not supplied
    PositionFormat position{PositionFormat::Unknown};
    VertexFetch fetch{VertexFetch::Unknown};
    Key packed_ids{}, packed_matrices{};  ///< Packed only: u32 each; 64 bytes each (four rows, row vector * matrix)
    Key uv1_buffer{};                     ///< the second uv set: two floats, 8 bytes apart (sections whose material asks for it)
    Key blend_weights{};                  ///< 16 bytes per vertex, x = the weight of an instance's first matrix (GroupShape::Blend)
    Key cell_ids{};                       ///< 16 bytes per vertex, x = an index into cell_table (AlphaTest::cells)
    Key cell_table{};                     ///< floats in [0, 1): AlphaTest::cells only
    std::vector<Section> sections; ///< the object's primitive list (object + 0x68), in order
    Provenance provenance{Provenance::Unknown};
};
/// Where the engine's depth program for the material puts a vertex. SharedDepth: where the shared program does (the shared ones, and the materials' own
/// programs proven equal in position: SOURCES.md lists them by hash). Custom: any other own program, which may move vertices: refused.
enum class VertexProgram : u8 { Unknown, SharedDepth, Custom };
enum class UvSet : u8 { First, Second };
/// What an alpha-tested section samples: discarded where texture.a < max(reference, floor), at uv * scale + offset (material constants + 0x34, + 0x10, + 0x18)
struct AlphaTest {
    float reference{std::numeric_limits<float>::quiet_NaN()};
    std::array<float, 4> uv_transform{std::numeric_limits<float>::quiet_NaN(), 0, 0, 0}; ///< scale xy, offset xy
    u32 sampler{}; ///< backend sampler identity, 0 = not supplied
    float floor{}; ///< the second reference some own programs test as well (never dithered); 0 = the program has none, NaN = it has one that is not known
    bool dither{}; ///< own programs 8fd8eb89, 6f14820b: a reference below 1 is scaled per texel by 0.1 + 0.9 * noise(x, y)
    UvSet uv{UvSet::First};
    u32 cells{};   ///< own program 5c9208f2: the texture holds this many columns, u = (floor(cells * table[cell id]) + u) / cells; 0 = plain
    /// By their bits: an unknown value (NaN) equals itself, so that the same section is the same from frame to frame
    bool operator==(const AlphaTest& o) const {
        const auto bits = [](const AlphaTest& a) { return std::array{std::bit_cast<u32>(a.reference), std::bit_cast<u32>(a.uv_transform[0]), std::bit_cast<u32>(a.uv_transform[1]), std::bit_cast<u32>(a.uv_transform[2]),
                                                                     std::bit_cast<u32>(a.uv_transform[3]), a.sampler, std::bit_cast<u32>(a.floor), u32{a.dither}, static_cast<u32>(a.uv), a.cells}; };
        return bits(*this) == bits(o);
    }
};
struct MaterialRec {
    static constexpr Kind RecordKind = Kind::Material;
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
    static constexpr Kind RecordKind = Kind::Instance;
    Key mesh{};
    Mat34 world{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0}; ///< world from object
    std::array<float, 4> world_w{0, 0, 0, 1}; ///< the fourth row of the object's matrix (component + 0x19c, 0x1ac, 0x1bc, 0x1cc): measured (0, 0, 0, 1 or the float after it)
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
    bool detail_lists{};             ///< the view's detail bits may pick another primitive list (object + 0xb0, + 0xe8): never met, refused
    bool material_override{};        ///< object + 0xa8 taken (flags bit 0x40 clear, its id equal to the model's)
    Provenance provenance{Provenance::Unknown};
};
/// Which instances the engine's GPU cull keeps for a view pass. Sphere: the instance's sphere against the six planes, one unit of margin, nothing else
/// (compute eb218825): leaving it out can only add geometry outside the view, so every instance may be drawn. SphereFacing: also drops instances
/// whose surface normal faces away (a3c4525b): those would change the depth, so the kept list itself is needed.
enum class GroupRule : u8 { Unknown, Sphere, SphereFacing };
/// Rigid (program e8d59226): position = instance matrix * (vertex * scale of row 4). Blend (10494634): two matrices (rows 0-2, rows 3-5), each on
/// vertex * row 7 w, mixed by the vertex's weight. (The engine's own names for the two, in its shader list, suggest the opposite; the code decides.)
enum class GroupShape : u8 { Unknown, Rigid, Blend };
struct GroupRec {
    static constexpr Kind RecordKind = Kind::Group;
    /// rows 0-2: world from instance (3 x 4). Rigid: row 4 scale (x: xy, y: z). Blend: rows 3-5 the second rotation (their w is not used: the position is rows 0-2 w), row 6 w the u offset, row 7 w the scale.
    /// Row 7 w is also the culling sphere's radius.
    static constexpr u32 RecordBytes = 128;
    u32 instances{};
    Key records{};                    ///< `instances` records
    GroupRule rule{GroupRule::Unknown};
    GroupShape shape{GroupShape::Unknown};
    bool sections_share_instances{};  ///< every section draws the same instances (asked only for several sections without the engine's arguments)
    Key list{}, args{};               ///< the engine's kept indices for this light pass (u32 each) and its indirect arguments: SphereFacing only
    u64 list_frame{};                 ///< the frame they were published for
    u32 pass{~0u};                    ///< this light's pass (0 .. 8; the light's slot + 1): arguments at (section * 9 + pass) * 0x18
    Provenance provenance{Provenance::Unknown};
};
struct ResourceRec {
    static constexpr Kind RecordKind = Kind::Resource;
    u64 bytes{}; ///< logical size (versions and backing storage are per frame: resources.h)
    Provenance provenance{Provenance::Unknown};
};
} // namespace render
