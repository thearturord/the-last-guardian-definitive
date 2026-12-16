// SPDX-License-Identifier: GPL-2.0-or-later
// reader: the game's objects -> shadow_live/facts.h. Read only; every call must run under NativeDraw::GuardedCall. The one place of the shadow scene that
// follows engine pointers. The layouts: shadow_scene/SOURCES.md, "live reader".
#pragma once
#include "common/types.h"
#include "shadow_live/facts.h"

namespace Core::ShadowLive {
/// Category 0 and the light view's own data at the end of the cull
void ReadView(u64 scene, u64 light_view, shadow::live::ViewFacts& out);
shadow::live::ObjectFact ReadObject(u64 object);
/// The same in two parts: what the selection needs (into an existing fact, marked not detailed), then its sections
void ReadObjectHead(u64 object, shadow::live::ObjectFact& out);
void ReadSections(u64 object, shadow::live::ObjectFact& out);
/// False: the object is not the one the head was read from any more (its component, model or group was replaced)
bool SameObject(const shadow::live::ObjectFact& head);
/// ReadView with object heads only; the vectors of `out` are reused
void ReadViewHeads(u64 scene, u64 light_view, shadow::live::ViewFacts& out);
/// Asks the cache for what a head is read from (never faults)
void Prefetch(u64 at);
void PrefetchObject(u64 object);
/// The vertex shader object of the depth variant the engine chose for a primitive (its data + 0x48, + 8; kept there from draw to draw); 0: none yet
u64 OwnVertexShader(u64 primitive);
/// The engine's output list of the view (the oracle of our selection)
std::vector<u64> ReadEngineSelection(u64 light_view);
/// The frame view's camera and list split
void ReadCamera(u64 frame_view, shadow::live::ViewFacts& out);
std::array<float, 16> ReadWorld(u64 object);
shadow::live::ModelFact ReadModel(u64 model);
/// False: its constant buffer was being replaced while it was read (the reader takes no engine lock)
bool ReadMaterial(u64 material, shadow::live::MaterialFact& out);
shadow::live::GroupFact ReadGroup(u64 group, u32 view_type);
/// A buffer view object's range (0: none)
shadow::live::BufferFact View(u64 view);
/// What the game's preparation of an object depends on: while it is the same, ours can draw it as it did before
struct Signature {
    u64 component{}, model{}, group{}, source{}, material{}, sections{};
    u32 path{}, flags{}, base_vertex{}, count{}, details{};
    bool operator==(const Signature&) const = default;
};
Signature ReadSignature(u64 object);
/// The frame view can be taken over: one list, not cached, no border step
bool ReadPlainView(u64 frame_view);
/// The engine's own constants of a batch: clip from object, 16 floats
std::array<float, 16> ReadBatchMatrix(u64 batch);
/// ... and the base vertex its programs add themselves (dword 52)
u32 ReadBatchBase(u64 batch);
} // namespace Core::ShadowLive
