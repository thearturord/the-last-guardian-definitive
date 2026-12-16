// SPDX-License-Identifier: GPL-2.0-or-later
// constants: the two blocks the geometry programs are given by the renderer, made from the camera and the body. Their layouts are the programs' interface.
#pragma once
#include "geometry_scene/scene.h"

namespace geometry {
/// Slot 0: one per view
struct ViewBlock {
    Vec4 unused{};
    Mat44 clip_from_world{}, view_from_world{}, clip_from_view{}; ///< 0x10, 0x50, 0x90
    Mat44 view_from_clip{}, world_from_clip{};                    ///< 0xd0, 0x110
    Vec4 eye{}, forward{};                                        ///< 0x150, 0x160
    Vec4 grid{};                                                  ///< 0x170
    Vec4 sun{}, haze{};                                           ///< 0x180, 0x190
    Vec4 alpha{};                                                 ///< 0x1a0: x the reference every own alpha test starts from
    Mat44 previous_clip_from_world{};                             ///< 0x1b0
    Vec4 wind{}, wind_rate{};                                     ///< 0x1f0, 0x200
    Vec4 previous_eye{}, previous_forward{};                      ///< 0x210, 0x220
    Mat44 previous_from_clip{};                                   ///< 0x230: this frame's clip space to the last one's
    Mat44 world_from_previous_clip{};                             ///< 0x270
};
static_assert(sizeof(ViewBlock) == 0x2b0);
/// Slot 1: one per body
struct BodyBlock {
    Vec4 unused{};
    Mat44 clip{}, world{}, view{};                                ///< 0x10, 0x50, 0x90
    u32 placement{}, shade{};                                     ///< 0xd0
    float tag{};
    u32 unused_word{};
    Mat44 previous_world{};                                       ///< 0xe0
    Vec4 one_over_scale{};                                        ///< 0x120
};
static_assert(sizeof(BodyBlock) == 0x130);

/// Nothing: the camera needs something this is not known to get right
std::optional<ViewBlock> MakeViewBlock(const Camera& c);
BodyBlock MakeBodyBlock(const Camera& c, const BodyRec& b);
/// The inverse by cofactors; the identity where there is none
Mat44 Inverse(const Mat44& m);
} // namespace geometry
