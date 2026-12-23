// SPDX-License-Identifier: GPL-2.0-or-later
// visibility: which instances of the category cast into the nominated light's view, in which order, and why every other one does not.
// The policy is the engine's pass-1 cull rule (CullRange, native_scene_cull.cpp 899-1024) applied to the sealed snapshot: no engine list,
// no per-object visible bit, no prepared batch is read. The order is decided here (see Select).
#pragma once
#include <array>
#include <span>
#include <vector>
#include "render_core/cull.h"
#include "shadow_scene/scene_store.h"

namespace shadow {

/// What the caller nominates (the parts still inherited: which light the camera views shadow, whether it has a view this frame, the occluders)
struct ViewRequest {
    Key light{};
    u32 category{0};          ///< the pass-1 category list (ELF 0x025de0bc holds 0 for eboot ce2a5da1…)
    bool scheduled{};         ///< the light has a shadow view this frame (inherited: CullViews 2065-2098 and the atlas assignment)
    bool occluders_supplied{}; ///< false: refuse as soon as a test would need them
    std::span<const OccluderVolume> occluders{};
    std::array<float, 4> near{}; ///< an experiment, off at w = 0: boxes farther than w from xyz count as outside (/test_delay?radius=)
};

enum class Verdict : u8 {
    Selected, NotMember, NotShown, ObjectMasked, ComponentInactive, PassExcluded, SkinBoundsNotReady, OutsideFrustum, Occluded, Count
};
const char* VerdictName(Verdict v);
struct Decision {
    Key instance{};
    Verdict verdict{Verdict::Count};
    u8 index{};            ///< the plane (OutsideFrustum) or occluder (Occluded) that decided
    u8 bypass{};           ///< why the box test did not run: 0 tested, 1 component flag 0x10, 2 instance group (GPU culled), 3 skin force-once
    float d2{};            ///< squared distance of the box centre from the light eye (selected only)
};
struct Selection {
    FrameStamp stamp{};
    Key light{};
    std::vector<Key> casters;     ///< in the owned order
    std::vector<float> d2;        ///< per caster
    std::vector<Decision> decisions; ///< every category member, in the store's dense order
    std::vector<Key> force_once_consumed; ///< instances whose skin force-once bit the engine clears (an inherited side effect, reported)
    u32 exact_ties{};             ///< adjacent casters with equal d2 (ordered by key here; the engine's order for them is unspecified)
};

/// The engine's ordering key for comparison only (approximate reciprocal square root + one Newton step: host-dependent, never the decision)
float LegacyDistanceKey(float d2);
/// Adjacent pairs whose legacy keys are equal (the engine's order unspecified) and pairs the legacy key orders the other way
struct LegacyOrderReport {
    u32 equal_keys{}, inversions{};
};
LegacyOrderReport CompareWithLegacyOrder(const Selection& s);

Result<Selection> Select(const Snapshot& snap, const ViewRequest& req);

namespace policy {
/// Pass-1 exclusion (CullRange 921): bits that keep an object out of a light pass
inline constexpr u32 ObjectMask = 0x101, PassOneExclude = 0x101200, Forced = 0x101000;
static_assert((Forced & ~PassOneExclude) == 0, "pass 1 excludes every forced bit: the forced path cannot occur for a light view");
using namespace render::cull;
} // namespace policy
} // namespace shadow
