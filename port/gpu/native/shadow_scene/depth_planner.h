// SPDX-License-Identifier: GPL-2.0-or-later
// depth_planner: selected casters -> ordered depth packets (which sections cast, with which depth state, ranges and constants), from the snapshot alone.
// An object a proven rule excludes is skipped with its reason; one that would cast but needs something unproven refuses the whole view, before any clear.
#pragma once
#include <vector>
#include "shadow_scene/visibility.h"

namespace shadow {

enum class CompareOp : u8 { Unknown, Less, LessEqual, Other };
enum class CullMode : u8 { Unknown, None, Back, Front };
/// The two raster states of the shadow pass (the material picks one) and the depth test: imported, their contents are created by the engine's device code
struct RasterState {
    CullMode cull{CullMode::Unknown};
    float bias_constant{}, bias_slope{};
};
/// Which winding faces the light, for the viewport as recorded here (flipped: +y up). One convention for the whole pass: the engine's raster state comes
/// from the material alone, so a mirrored object is culled by the same rule.
enum class FrontFace : u8 { Unknown, Clockwise, CounterClockwise };
struct DepthState {
    CompareOp compare{CompareOp::Unknown};
    bool write{true}, depth_clip{true};
    std::array<RasterState, 2> raster{};
    FrontFace front{FrontFace::Unknown}; ///< asked only when a raster state culls
    Provenance provenance{Provenance::Unknown};
};
/// How the engine files primitives into a view's lists (the view owner's + 0x40: above 1 everything goes to list 0). Unknown is refused.
enum class ListMode : u8 { Unknown, Split, Single };

inline constexpr u32 AtlasSlots = 4; ///< a light view keeps the slot it was given; its place among the views says nothing about it
/// The physical destination, assigned outside (inherited: the atlas slot arbitration). Bound to one frame, light and atlas generation.
struct TargetLease {
    FrameStamp stamp{};
    Key light{}, atlas{}; ///< the slot's own depth view (Kind::Resource)
    u32 slot{~0u};
    u32 size{};           ///< square, in texels
    bool cached{};
    DepthState depth{};
    ListMode lists{ListMode::Unknown};
    bool prefer_visible_groups{}; ///< reuse a published sphere list when available
    std::optional<u8> view_bits{}; ///< the frame view's byte + 0xa40: with any of 0xc, materials flagged 0x800 are left out (asked only when one occurs)
    Provenance provenance{Provenance::Unknown};
};
struct Viewport {
    float x{}, y{}, w{}, h{};
    bool operator==(const Viewport&) const = default;
};
/// The port's own shaders. Opaque ones have no pixel stage; a posed mesh uses the same ones (its vertices arrive posed).
enum class DepthVariant : u8 { RigidOpaque, Cutout, GroupOpaque, GroupCutout, PackedOpaque, GroupBlendCutout, CutoutCells, Count };
/// The variant samples an alpha texture
constexpr bool IsCutout(DepthVariant v) {
    return v == DepthVariant::Cutout || v == DepthVariant::GroupCutout || v == DepthVariant::GroupBlendCutout || v == DepthVariant::CutoutCells;
}
/// Which instances a packet draws: one; every record of its group; or the list and arguments another pass made
enum class DrawSource : u8 { Single, AllInstances, ProducerList };

/// One indexed depth draw. Everything the recorder needs; no pointer back into the scene.
struct Packet {
    Key instance{}, mesh{}, material{};
    u32 section{};
    DepthVariant variant{DepthVariant::RigidOpaque};
    u8 raster{};
    Topology topology{Topology::TriangleList};
    u32 first_index{}, index_count{};
    std::int32_t base_vertex{};
    Key index_buffer{}, vertex_buffer{};
    u32 index_bytes{}, vertex_stride{}, position_offset{};
    PositionFormat position{PositionFormat::Unknown};
    DrawSource source{DrawSource::Single};
    u32 instances{1};                ///< AllInstances: how many; ProducerList: how many at most (the arguments hold the count)
    Key records{}, list{}, args{};   ///< groups
    u64 args_offset{};
    u32 uv_offset{~0u};              ///< cutout: inside the vertex, or inside uv1_buffer's 8 bytes when that is set
    Key uv1_buffer{};                ///< cutout with the second uv set
    Key packed_ids{}, packed_matrices{}; ///< PackedOpaque
    Key blend_weights{};             ///< GroupBlendCutout
    Key cell_ids{}, cell_table{};    ///< CutoutCells
    Key alpha_texture{};
    AlphaTest alpha_test{};
    /// Groups: clip from world (their records hold world positions). Else:
    /// clip = row r: m[4r] x + m[4r+1] y + m[4r+2] z + m[4r+3] (column vectors): made here from the frame's transform and the light's matrix
    std::array<float, 16> clip_from_object{};
    bool posed{}; ///< its vertices are a frame's pose
    u32 probe{};  ///< not 0: tested only, inside occlusion query `probe` - 1 (hidden.h); nothing is written
    bool operator==(const Packet&) const = default;
};
enum class Skip : u8 { OtherList, MaterialOverride, SurfaceKind, MaterialNeverDrawn, MaterialNotInLightViews, Count };
const char* SkipName(Skip s);
struct Skipped {
    Key instance{};
    u32 section{~0u}; ///< ~0: the whole object
    Skip why{Skip::Count};
};
struct Pass {
    FrameStamp stamp{};
    Key light{};
    TargetLease target{};
    Viewport viewport{};
    float clear_depth{1.f}; ///< the whole slot view (ShadowAtlas); an empty packet list still clears
    bool keep{};            ///< drawn over what the slot holds (the still layer): not cleared
    std::vector<Packet> packets;
    std::vector<Skipped> skipped;
};
Result<Pass> Describe(const Snapshot& snap, const Selection& sel, const TargetLease& target);
/// Diagnostic (replay census, never a drawing path): every caster section's refusal in the view instead of the first. The target's own refusal still
/// ends it. A view is drawable only when the list is empty; Describe's answer is unchanged by this function.
struct Audit {
    std::vector<Packet> planned; ///< the sections that would draw
    std::vector<Refusal> blockers;
    std::size_t skipped{};
};
Result<Audit> AuditView(const Snapshot& snap, const Selection& sel, const TargetLease& target);

namespace policy {
/// BuildBatches' six kinds: material + 0x15c, + 0x158
u32 SurfaceKind(u32 code, u32 sub);
/// The engine's per-instance test (compute eb218825): true = dropped. `planes` as policy::Frustum gives them (inside: n.p + d <= 0).
bool InstanceOutside(const std::array<Plane, 6>& planes, const Vec3& centre, float radius);
std::array<float, 16> ClipFromObject(const Mat44& clip_from_world, const Mat34& world);
/// The same through the light camera, operation for operation as the engine's ObjectConstants (native_scene_draw.cpp): equal to its constants bit for bit
std::array<float, 16> ClipFromObject(const LightCamera& camera, const Mat34& world, const std::array<float, 4>& world_w);
} // namespace policy
} // namespace shadow
