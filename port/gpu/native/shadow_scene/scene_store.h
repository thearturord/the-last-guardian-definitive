// SPDX-License-Identifier: GPL-2.0-or-later
// scene_store: the persistent PC shadow scene: the shared store (render_core/store.h) of the engine's scene records and the shadow's light view.
#pragma once
#include "render_core/resources.h"
#include "render_core/scene.h"
#include "shadow_scene/shadow_core.h"

namespace shadow {
/// The light camera as the engine's object constants use it: rotation and projection apart, positions taken relative to the eye (frame view + 0, + 0x80, + 0x140)
struct LightCamera {
    Mat44 view{}, projection{};
    Vec3 eye{};
    /// Frame view + 0x40, as the engine copies it to its pass constants + 0x10: the matrix of instance groups, whose records are in world space already.
    /// Not finite: not supplied (a group is refused)
    Mat44 view_projection{std::numeric_limits<float>::quiet_NaN()};
};
struct LightRec {
    static constexpr Kind RecordKind = Kind::Light;
    Vec3 eye{};                       ///< the light view's eye (shadow camera snapshot + 0x190)
    Mat44 clip_from_world{};          ///< the shadow camera's view-projection (camera + 0x280): the frustum is derived from it
    std::optional<LightCamera> camera{}; ///< supplied: the object constants are made from it, in the engine's order (the same bits); else from clip_from_world
    bool cached{};                    ///< light + 0x238 bit 3: the cached path (refused)
    float viewport_scale{1.f};        ///< light view data + 0xc: the viewport is the target / scale, centred; above 1 the border step runs (refused)
    Provenance provenance{Provenance::Unknown};
};
using SceneStore = Store<InstanceRec, MeshRec, MaterialRec, LightRec, ResourceRec, GroupRec>;
using Snapshot = SceneStore::Sealed;
} // namespace shadow
