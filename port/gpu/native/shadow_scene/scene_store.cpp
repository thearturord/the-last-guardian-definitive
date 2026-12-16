// SPDX-License-Identifier: GPL-2.0-or-later
#include "shadow_scene/scene_store.h"

namespace shadow {
const char* CodeName(Code c) {
    static constexpr const char* names[] = {
        "dead_handle", "wrong_epoch", "wrong_kind", "invalid_record", "stale_seal", "no_retire_proof",
        "stale", "no_view", "cached_light", "border_light", "not_slot_zero", "invalid_light", "invalid_bounds", "unproven_feature", "missing_mesh",
        "missing_material", "skin_bounds_unpublished", "occluder_input_missing", "cutout_input_missing", "pose_unpublished",
        "missing_group", "group_rule_unproven", "group_shape_unimplemented", "group_list_unpublished", "custom_shader_unimplemented", "instance_source_unimplemented", "unknown_material_mode", "invalid_range",
        "no_target", "target_mismatch", "missing_producer", "pending_writer", "storage_renamed_without_lease", "range_out_of_lease",
        "alias_conflict", "atlas_overlap", "cycle", "missing_writer",
        "not_recorded", "cancelled", "already_committed", "sink_refused"};
    static_assert(std::size(names) == static_cast<std::size_t>(Code::Count));
    return c < Code::Count ? names[static_cast<std::size_t>(c)] : "?";
}

void SceneStore::ResetWorld(u64 epoch) {
    epoch_ = epoch;
    instances_ = {}, meshes_ = {}, materials_ = {}, lights_ = {}, resources_ = {}, groups_ = {};
    changed_.clear(), removed_.clear();
    last_frame_ = 0;
}

Result<Snapshot> SceneStore::Seal(FrameStamp stamp) {
    if (!stamp.valid() || stamp.load != epoch_) return Refusal{Code::WrongEpoch, {}, "seal stamp is not this world's"};
    if (stamp.frame <= last_frame_) return Refusal{Code::StaleSeal, {}, "frames are sealed in increasing order"};
    auto d = std::make_shared<SnapshotData>();
    d->stamp = stamp;
    d->instances = Freeze(instances_), d->meshes = Freeze(meshes_), d->materials = Freeze(materials_), d->lights = Freeze(lights_),
    d->resources = Freeze(resources_), d->groups = Freeze(groups_);
    d->changed = std::move(changed_), d->removed = std::move(removed_);
    changed_.clear(), removed_.clear();
    last_frame_ = stamp.frame;
    return Snapshot{std::move(d)};
}
} // namespace shadow
