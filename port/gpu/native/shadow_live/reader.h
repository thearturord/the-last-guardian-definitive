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
/// The engine's own constants of a batch: clip from object, 16 floats
std::array<float, 16> ReadBatchMatrix(u64 batch);
/// ... and the base vertex its programs add themselves (dword 52)
u32 ReadBatchBase(u64 batch);
} // namespace Core::ShadowLive
