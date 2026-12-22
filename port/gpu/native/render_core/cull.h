// SPDX-License-Identifier: GPL-2.0-or-later
// cull: the engine's visibility tests as plain functions: frustum planes, boxes, occluder volumes. Which objects a view asks about is the pass's own rule.
#pragma once
#include <span>
#include <vector>
#include "render_core/core.h"

namespace render {
/// An occluder volume as seen from the light (the engine builds it per view from an occluder object: BuildVolume / 0x01d8fdc0, still the engine's).
/// Hidden = the box is inside every plane of the volume and inside none of its openings.
struct OccluderVolume {
    std::vector<Plane> planes;
    std::vector<std::vector<Plane>> openings;
};

namespace cull {
/// A view's six planes from its view-projection, in the engine's order: near, far, left, right, top, bottom (PlanesOurs / 0x01de13e0; the
/// engine normalizes with an approximate root, here exactly). False: a degenerate plane.
bool Frustum(const Mat44& clip_from_world, std::array<Plane, 6>& out);
bool OutsidePlane(const Plane& p, const Box& b);
bool OutsideAny(const std::array<Plane, 6>& planes, const Box& b);
bool OccludedBy(const OccluderVolume& v, const Box& b, float w);
float CentreDistanceSquared(const Box& b, const Vec3& eye);
/// Who can cast a shadow that `viewer` sees: the planes around the light's eye and the viewer's frustum together (outward, inside: n.p + d <= 0). A box outside one of them
/// lies on no ray from the light to a visible point. `widen`: the frustum's sides opened by that factor. Empty: no such planes (nothing may be left out)
std::vector<Plane> CasterHull(const Mat44& viewer, const Vec3& light, float widen);
/// The part of a light's map (0 to 1, by area, the rectangle around it) that lies on visible points; 1 when it cannot be told
float SeenPart(const Mat44& viewer, const Mat44& light_clip, const Vec3& light, float widen);
} // namespace cull
} // namespace render
