// SPDX-License-Identifier: GPL-2.0-or-later
// mask: how much of each shadowed spotlight reaches each texel, as a pass of our own, in front of the tile passes and the lighting that read it (deferred.h). One colour component a light.
// The way of it is the game's: the light's volume is drawn against the depth of the picture and counts in the stencil where a surface lies inside it (faces behind the surface only, front
// faces up, back faces down); then a strip over the picture looks up the light's shadow map where that count is 1, and takes the count back.
// Ours: which lights, in which order, into which component, the matrix from the picture to the light, and that all of it is ONE rendering with two draws a light (the game: one for each draw).
// The game's: the three programs, and the published light matrices. We build each volume alongside its own shadow lookup.
// The later mask the skin is drawn with (the same image, cleared and drawn again without volumes) is not this one, and nothing here touches it.
#pragma once
#include "lighting/deferred.h"

namespace lighting {
inline constexpr u32 MaskLights = 4; ///< a component each
inline constexpr std::array<u32, 3> MaskPrograms{0xec144e71, 0x5de57d0c, 0x6a08ce02}; ///< the volume's, the strip's, the look-up
using Matrix = std::array<float, 16>;
/// The engine's description of a depth-stencil state, as it keeps it (depth on, write, function; stencil on | read mask | write mask; front: fail, depth fail, pass, function; back.
/// Operations from 0 on: keep, zero, replace, up, down, invert, up and around, down and around; functions from 1 on: never, less, equal, ..., always)
using DepthStencilWords = std::array<u32, 12>;
struct SpotFact {
    u32 slot{};            ///< its component
    Matrix clip_to_world{}; ///< inverse light view-projection at publication
    u32 write_mask{};      ///< the components the engine's state for this slot lets through
    ImageFact shadow;      ///< its shadow map of this frame
    Matrix world{}, projection{}; ///< of the light
    u32 bias{}, strength{}; ///< two words the look-up is given as they are (only the first is looked at)
};
struct MaskFacts {
    FrameStamp stamp{};
    u32 width{}, height{};
    bool cascades{};       ///< the sun's shadow goes into the mask too: not known here
    u32 count{};           ///< lights, in the engine's order; more than there is room for: refused
    std::array<SpotFact, MaskLights> spots{};
    u32 shadow_size{};
    Matrix camera_world{}, camera_unprojected{}; ///< the camera's two matrices back from the picture
    ImageFact depth;       ///< the depth target with the blended surfaces on it: looked at, and its stencil counted in
    ImageFact target;
    BufferFact camera;     ///< the frame's view constants
    std::array<u32, 3> programs{};
    std::array<DepthStencilWords, 2> states{}; ///< of the volume, of the strip
    std::array<u32, 4> raster{}; ///< fill, cull, front faces counter-clockwise, clipped by depth
    u64 sampler{};         ///< the one that compares
};
/// What the look-up is told of a light: from the picture to its shadow map, the map's size
using SpotConstants = std::array<u32, 20>;
struct Mask {
    FrameStamp stamp{};
    u32 width{}, height{};
    std::vector<SpotFact> spots;
    std::vector<SpotConstants> constants;
    ImageFact depth, target;
    BufferFact camera;
    std::vector<std::array<std::array<float, 4>, 36>> volumes; ///< same order as spots
    u64 sampler{};
};
[[nodiscard]] Result<Mask> Plan(const MaskFacts& facts);
/// As the engine computes it, operation by operation: the look-up compares with what the shadow map holds, and a last bit can decide
[[nodiscard]] SpotConstants ConstantsOf(const SpotFact& spot, const Matrix& camera_world, const Matrix& camera_unprojected, u32 shadow_size);
/// Our block of a frame: the constants, a light every `SpotStride` bytes, and the strip's four corners behind them
inline constexpr u64 SpotStride = 256, Corners = SpotStride * MaskLights, VolumeStart = Corners + 64, MaskBlock = VolumeStart + MaskLights * 36 * 16;
[[nodiscard]] std::vector<u8> BlockOf(const Mask& plan);
struct MaskNames {
    Key depth, target, camera, block;
    Part camera_part;
    std::vector<Key> shadows; ///< by light, as in the plan
};
enum class MaskImage : u8 { Depth, Shadow };
enum class MaskBuffer : u8 { Camera };
/// `target`: what stands in the mask before (its version, and that this pass, number + 1, writes it). `light`: which of the plan's
[[nodiscard]] Result<MaskNames> Import(const Mask& plan, Imports& imports, ResourceTable& table, const Imports::Content& target, const std::function<Imports::Content(MaskImage, u32 light)>& image,
                                       const std::function<Imports::Content(MaskBuffer)>& buffer);
[[nodiscard]] PassDecl Declare(const Mask& plan, const MaskNames& names);
} // namespace lighting
