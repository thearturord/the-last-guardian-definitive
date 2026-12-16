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
struct DepthState {
    CompareOp compare{CompareOp::Unknown};
    bool write{true}, depth_clip{true};
    std::array<RasterState, 2> raster{};
    Provenance provenance{Provenance::Unknown};
};
/// How the engine files primitives into a view's lists (the view owner's + 0x40: above 1 everything goes to list 0). Unknown is refused.
enum class ListMode : u8 { Unknown, Split, Single };

/// The physical destination, assigned outside (inherited: the atlas slot arbitration). Bound to one frame, light and atlas generation.
struct TargetLease {
    FrameStamp stamp{};
    Key light{}, atlas{}; ///< the slot's own depth view (Kind::Resource)
    u32 slot{~0u};
    u32 size{};           ///< square, in texels
    bool cached{};
    DepthState depth{};
    ListMode lists{ListMode::Unknown};
    Provenance provenance{Provenance::Unknown};
};
struct Viewport {
    float x{}, y{}, w{}, h{};
    bool operator==(const Viewport&) const = default;
};
enum class DepthVariant : u8 { RigidOpaque }; ///< position only, no pixel stage (the port's own shader; cutout and skinned are not made yet)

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
    /// clip = row r: m[4r] x + m[4r+1] y + m[4r+2] z + m[4r+3] (column vectors): made here from the frame's transform and the light's matrix
    std::array<float, 16> clip_from_object{};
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
    std::vector<Packet> packets;
    std::vector<Skipped> skipped;
};
Result<Pass> Describe(const Snapshot& snap, const Selection& sel, const TargetLease& target);
/// Diagnostic (replay census, never a drawing path): every caster section's refusal in the view instead of the first. The target's own refusal still
/// ends it. A view is drawable only when the list is empty; Describe's answer is unchanged by this function.
struct Audit {
    std::vector<Refusal> blockers;
    std::size_t packets{}, skipped{};
};
Result<Audit> AuditView(const Snapshot& snap, const Selection& sel, const TargetLease& target);

namespace policy {
/// BuildBatches' six kinds: material + 0x15c, + 0x158
u32 SurfaceKind(u32 code, u32 sub);
std::array<float, 16> ClipFromObject(const Mat44& clip_from_world, const Mat34& world);
} // namespace policy
} // namespace shadow
