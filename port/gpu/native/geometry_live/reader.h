// SPDX-License-Identifier: GPL-2.0-or-later
// reader: the game's objects -> geometry_live/facts.h. Read only; every call under NativeDraw::GuardedCall (offline: replay::Mapped::Guarded). It follows
// objects, models, materials and views; no draw list, batch or device context (those are the comparison's, tests/scene_replay/gbuffer.cpp).
#pragma once
#include "common/types.h"
#include "geometry_live/facts.h"

namespace Core::GeometryLive {
/// The cull's end, scene locked: the camera's selection facts and the bodies of category 0
void ReadAtCull(u64 scene, u64 cull_view, geometry::live::Facts& out);
/// Behind the batches, scene locked: the drawing camera, the shown bodies' places, models, programs, and surfaces as published for this frame (the game goes on
/// to the next version of a material's constants while the pass is drawn: a later look finds that, or half of it)
void ReadAtBatches(u64 frame_view, geometry::live::Facts& f);
/// The pass itself: the clusters, whose instances the GPU has just culled
void ReadAtPass(geometry::live::Facts& f);
/// The render device's fixed samplers, by slot
std::array<u64, 16> ReadSamplers(u64 render_device);
} // namespace Core::GeometryLive
