// SPDX-License-Identifier: GPL-2.0-or-later
// reader: the engine's view, scene and render device -> lighting/deferred.h. Read only, from the same objects the engine's own lighting (RenderScene 0x01c626e4 .. 0x01c63c52,
// native_render_scene.cpp DeferredLighting) takes its inputs from; no device context, no draw list. Under NativeDraw::GuardedCall in the game, replay::Mapped::Guarded offline
#pragma once
#include "lighting/deferred.h"
#include "lighting/mask.h"

namespace Core::Lighting {
using render::u64;
/// `view`: of the frame being rendered; `targets`: its set of targets (RenderDev_GetDefaultEnvTexture of the view's render object). After the tile cull has been set up
void ReadFacts(u64 render_device, u64 view, u64 targets, lighting::Facts& out);
/// The light mask of the same view. Once the engine has given the frame's light views their shadow maps; the engine's own pass: native_render_scene.cpp ShadowMasks, native_pass_loops.cpp
/// ShadowedLightMask
void ReadFacts(u64 render_device, u64 view, u64 targets, lighting::MaskFacts& out);
/// Copy from a stable, published view only. GuardedCall catches faults but
/// does not freeze a writer. Invalid ranges return no bytes.
std::vector<render::u8> ReadConstants(const lighting::BufferFact& b);
} // namespace Core::Lighting
