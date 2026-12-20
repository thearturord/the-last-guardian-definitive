// SPDX-License-Identifier: GPL-2.0-or-later
// gbuffer: the two passes that lay down the camera's geometry, planned from the scene: which bodies the camera sees, which pass takes which surface, in which
// order, with which bindings. What is not understood is refused by name; a refused frame has drawn nothing.
#pragma once
#include "geometry_scene/constants.h"
#include "geometry_scene/pass.h"

namespace geometry {
namespace code { ///< refusals of this pass
inline constexpr Code NoCamera{"no_camera"}, SpecialEntry{"special_entry"}, NoProgramYet{"no_program"}, MissingInput{"missing_input"}, SecondSet{"second_target_set"}, MissingModel{"missing_model"}, UnknownSlot{"unknown_slot"};
}
enum class Verdict : u8 { Selected, NotShown, Masked, Inactive, Excluded, SkinNotReady, OutsideFrustum, Occluded, Count };
const char* VerdictName(Verdict v);
struct Seen { Key body{}; float distance2{}; u64 rank{}; };
struct Selection {
    std::vector<Seen> bodies; ///< near first; bodies at one distance in the order the world learned of them, the same every frame
    std::array<u32, static_cast<std::size_t>(Verdict::Count)> verdicts{};
};
/// The rule for one body, for whoever needs to know before the scene is sealed (an importer that reads only what will be drawn). Empty: no usable view
class Eye {
public:
    static std::optional<Eye> Of(const Camera& camera);
    /// Count: its facts are broken (`why`)
    [[nodiscard]] Verdict Judge(const InstanceRec& body, const char*& why) const;

private:
    const Camera* camera_{};
    std::array<Plane, 6> planes_{};
};
/// The camera's bodies of one category
Result<Selection> Select(const SceneFrame& frame, const Camera& camera, u32 category);

/// Where a surface is drawn. Solid: the colour pass (a cluster's depth goes down first). Early: its depth now, its colour in a later pass. Elsewhere: not here
enum class Layer : u8 { Solid, Early, Elsewhere, Never, SecondSet };
Layer LayerOf(const SurfaceRec& s);

struct Targets { std::array<Key, Colours> colour{}; Key depth{}; u32 width{}, height{}; };
// Separate sorted forward depth. Its consumer still needs the original forward list.
Result<Pass> ForwardDepth(const SceneFrame&, const Camera&, const Selection&, std::span<const ProgramRec>, const Targets&);
struct Passes {
    Pass depth, colour;
    u32 elsewhere{}; ///< sections seen here that other passes draw
    u32 empty_clusters{};
};
/// `programs`: what each program reads, by its number
Result<Passes> Plan(const SceneFrame& frame, const Camera& camera, const Selection& selection, std::span<const ProgramRec> programs, const Targets& targets);
} // namespace geometry
