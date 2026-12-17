// SPDX-License-Identifier: GPL-2.0-or-later
// deferred: the deferred lighting of one view as a pass of our own. Facts in (reader.h takes them from the engine's objects), three dispatches of the game's programs out, with every
// binding named by what it is, and one declaration of what they read and write for the frame planner (render_core/frame_plan.h). It knows no engine memory, no device context and no
// Vulkan. What it has not been proven for is refused before anything is recorded, and the frame stays the game's.
// What is ours: which programs run, over what, how many groups, in which order, with which barriers. The game's: the programs themselves, the light mask, the tile lists and the tables of
// lights and probes, which other passes make (imports until L4).
#pragma once
#include <array>
#include <span>
#include "render_core/frame_plan.h"

namespace lighting {
using namespace render;
enum class Image : u8 {
    Depth,                                  ///< the copy made behind the G-buffer: not the depth target the later passes go on drawing to
    Surface0, Surface1, Surface2, Surface3, ///< the G-buffer's colours: normals, light of its own, two of material
    Mask,                                   ///< how much of the shadowed lights reaches a texel
    SceneColour,                            ///< lit into, on top of what the frame before left
    Sky, ProbeArray,                        ///< cubes
    Volume0, Volume1, Volume2, Volume3, Volume4, Volume5, Volume6, VolumeIndex, VolumeA, VolumeB, ///< the baked light of the level
    Count
};
enum class Buffer : u8 {
    ViewConstants, LightConstants, Table, ///< the camera; the sun and what goes with it; a table that stays
    TileLists, TileLights, TileProbes,    ///< the two lists of tiles; per tile its lights, its probes
    Lights, Spots, Probes,                ///< their records
    Arguments,                            ///< the group counts the tile cull left
    Count
};
constexpr std::size_t Images = static_cast<std::size_t>(Image::Count), Buffers = static_cast<std::size_t>(Buffer::Count);
const char* NameOf(Image i);
const char* NameOf(Buffer b);
struct BufferFact {
    u64 address{}, bytes{};
    bool operator==(const BufferFact&) const = default;
};
struct Facts {
    FrameStamp stamp{};
    u32 width{}, height{};       ///< of the scene colour
    u32 lights{}, second_list{}; ///< lights of the view; those of its other list
    bool compute{};              ///< the engine's setting: by compute programs (the only way here)
    bool volumes{};              ///< the level's baked light is there, whole
    u32 options{};               ///< the scene's lighting options: bit 0 the baked light, bit 1 no direct light
    std::array<u32, 10> programs{}; ///< the engine's lighting programs by its own number, as their hashes
    std::array<u64, Images> images{}; ///< views by the device's number. The scene colour: the one it is written through
    std::array<BufferFact, Buffers> buffers{};
    std::array<u64, 16> samplers{};   ///< sampler objects, by the engine's slot
};
/// What a program binds, in the order its module lists them
struct Program {
    u32 hash{};
    const char* name{};
    std::span<const Image> images;
    std::span<const Buffer> buffers;
    u32 descriptor_words{};  ///< the module also takes the game's descriptors as words, behind its buffers (0: it does not)
    u32 elements_word{};     ///< the only one of them that is looked at: the elements of the tile lists
    std::span<const u8> samplers; ///< engine slots
};
/// Null: a program this pass has never been compared with
const Program* Find(u32 hash);
struct Pass {
    const Program* program{};
    bool indirect{};
    std::array<u32, 3> groups{}; ///< not indirect
    u64 arguments{};             ///< indirect: where in Buffer::Arguments
};
struct Deferred {
    FrameStamp stamp{};
    u32 width{}, height{};
    std::vector<Pass> passes; ///< in order: each lights on top of the one before. Empty: this view has no lights
    std::array<u64, Images> images{};
    std::array<BufferFact, Buffers> buffers{};
    std::array<u64, 16> samplers{};
};
[[nodiscard]] Result<Deferred> Plan(const Facts& facts);
/// A resource of the frame for each of its inputs
struct Names {
    std::array<Key, Images> images{};
    std::array<Key, Buffers> buffers{};
};
/// What the passes touch, in the planner's words. The same list the recorder binds from: a binding that is not declared cannot be recorded
[[nodiscard]] std::vector<PassDecl> Declare(const Deferred& plan, const Names& names);
/// The words of the game's descriptors a program looks at
[[nodiscard]] std::vector<u32> DescriptorWords(const Program& program, const Deferred& plan);
} // namespace lighting
