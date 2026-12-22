// SPDX-License-Identifier: GPL-2.0-or-later
// reader: the game's objects -> geometry_live/facts.h. Read only; every call under NativeDraw::GuardedCall (offline: replay::Mapped::Guarded). It follows
// objects, models, materials and views; no draw list, batch or device context (those are the comparison's, tests/scene_replay/gbuffer.cpp).
#pragma once
#include <atomic>
#include "common/types.h"
#include "geometry_live/colour.h"
#include "shadow_live/reader.h"

namespace Core::GeometryLive {
std::optional<geometry::live::ForwardVariant> ReadCachedForward(u64 material,const geometry::live::ColourKey& expected);
std::optional<geometry::live::ForwardVariant> ReadForwardVariant(const geometry::live::BodyFact& body,
    const geometry::live::SurfaceFact& surface, u64 material, bool extra);
/// All of one frame that the scene knows, in one look behind the batches, scene locked: the heads of all bodies, then the rest of those the camera will draw
/// (geometry::live::MarkSeen). What the cull used is still there then, unchanged (held over every captured frame). `f` keeps its storage from frame to frame.
/// Empty, or why the frame cannot be read
std::optional<render::Refusal> ReadFrame(u64 scene, u64 cull_view, u64 frame_view, geometry::live::Facts& f, u32& seen);
/// The same in parts, for a reader on a thread of its own while the scene stays locked. First: the heads and the sections of the shown ones, any time behind the
/// cull. Bodies: their models, programs and surfaces, with the states a later frame is compared with; once the engine has made what it makes of them on first use.
/// View: the drawing camera's record is written; the clusters too
std::optional<render::Refusal> ReadFirst(u64 scene, u64 cull_view, geometry::live::Facts& f, u32& seen);
void ReadBodies(geometry::live::Facts& f, std::vector<ShadowLive::Signature>* states);
/// Offline audit withholds one half of the primitive IDs at a time.
/// The live reader only fills absent colour slots and never changes guest memory.
struct ColourAudit { u32 compared{}, different{}, filled{}, unresolved{}, named{}, posed{}, cache_hits{}; };
ColourAudit ResolveColours(geometry::live::Facts& f, int withheld = -1);
void ReadView(u64 frame_view, geometry::live::Facts& f);
/// The clusters again, as they are now
/// The view record as it is now: an extra frame of a tick has the camera moved on (native_render_frame.cpp ExtraFrames)
void ReadCameraAgain(u64 frame_view, geometry::live::Facts& f);
void ReadClustersAgain(geometry::live::Facts& f);
/// Where its time goes, summed, in nanoseconds
struct ReadSpent { std::atomic<u64> heads{0}, mark{0}, sections{0}, batches{0}, clusters{0}, states{0}; };
ReadSpent& ReadTimes();
/// The GPU's cull may have stepped the clusters' rings since: the clusters as the pass finds them. False: one of them is another than the plan's
struct RingNow { u64 cluster{}; geometry::live::BufferFact records{}, previous{}; };
/// The camera's matrices and eyes only
void ReadCameraNow(u64 frame_view, geometry::Camera& c);
bool ReadRings(const std::map<u64, geometry::live::ClusterFact>& planned, std::vector<RingNow>& out);

/// A surface as it is published now
geometry::live::SurfaceFact ReadSurfaceNow(u64 material);

/// The same in the game's own three moments, for all bodies (the capture and its replay). The cull's end, scene locked: the camera's selection facts and the bodies of category 0
void ReadAtCull(u64 scene, u64 cull_view, geometry::live::Facts& out);
/// Behind the batches, scene locked: the drawing camera, the shown bodies' places, models, programs, and surfaces as published for this frame (the game goes on
/// to the next version of a material's constants while the pass is drawn: a later look finds that, or half of it)
void ReadAtBatches(u64 frame_view, geometry::live::Facts& f);
/// The pass itself: the clusters, whose instances the GPU has just culled
void ReadAtPass(geometry::live::Facts& f);
/// The render device's fixed samplers, by slot
std::array<u64, 16> ReadSamplers(u64 render_device);
} // namespace Core::GeometryLive
