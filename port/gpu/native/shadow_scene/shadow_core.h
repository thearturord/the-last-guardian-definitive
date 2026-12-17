// SPDX-License-Identifier: GPL-2.0-or-later
// Shadow scene experiment (exp-shadow-scene): the PC renderer's own spotlight shadow, uncached lights, one atlas slot each.
// Pure C++20: no guest memory, game state, Vulkan, shader binaries or singletons. Converters from engine data live outside this directory.
// What other passes need as well is in render_core/ (names, store, scene records, graph, recording); here are the rules of the light view only.
// Design: native plan/shadow-scene-offline.md. Provenance of every engine-derived rule: shadow_scene/SOURCES.md.
#pragma once
#include "render_core/core.h"

namespace shadow {
using namespace render;

/// The shared refusals and the light view's own
struct Code : render::Code {
    static constexpr const render::Code& Count = render::Code::None; ///< (none)
    static constexpr const render::Code& AtlasOverlap = render::Code::ImageOverlap;
    static const render::Code NoView, CachedLight, BorderLight, NoSuchSlot, InvalidLight, InvalidBounds, MissingMesh, MissingMaterial, SkinBoundsUnpublished, OccluderInputMissing,
        CutoutInputMissing, PoseUnpublished, MissingGroup, GroupRuleUnproven, GroupShapeUnimplemented, GroupListUnpublished, CustomShaderUnimplemented, InstanceSourceUnimplemented, UnknownMaterialMode;
};
inline constexpr render::Code Code::NoView{"no_view"}, Code::CachedLight{"cached_light"}, Code::BorderLight{"border_light"}, Code::NoSuchSlot{"no_such_slot"}, Code::InvalidLight{"invalid_light"},
    Code::InvalidBounds{"invalid_bounds"}, Code::MissingMesh{"missing_mesh"}, Code::MissingMaterial{"missing_material"}, Code::SkinBoundsUnpublished{"skin_bounds_unpublished"},
    Code::OccluderInputMissing{"occluder_input_missing"}, Code::CutoutInputMissing{"cutout_input_missing"}, Code::PoseUnpublished{"pose_unpublished"}, Code::MissingGroup{"missing_group"},
    Code::GroupRuleUnproven{"group_rule_unproven"}, Code::GroupShapeUnimplemented{"group_shape_unimplemented"}, Code::GroupListUnpublished{"group_list_unpublished"},
    Code::CustomShaderUnimplemented{"custom_shader_unimplemented"}, Code::InstanceSourceUnimplemented{"instance_source_unimplemented"}, Code::UnknownMaterialMode{"unknown_material_mode"};
} // namespace shadow
