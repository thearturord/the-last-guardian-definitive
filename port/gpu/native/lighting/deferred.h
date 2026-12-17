// SPDX-License-Identifier: GPL-2.0-or-later
// deferred: the deferred lighting of one view as passes of our own. Facts in (reader.h takes them from the engine's objects), the dispatches of the game's programs out: three that find out
// what lights each tile of the picture (clear, per tile, lists), and three that light with it. Every
// binding named by what it is, and one declaration of what they read and write for the frame planner (render_core/frame_plan.h). It knows no engine memory, no device context and no
// Vulkan. What it has not been proven for is refused before anything is recorded, and the frame stays the game's.
// What is ours: which programs run, over what, how many groups, in which order, with which barriers. The game's: the programs themselves, the light mask and the tables of
// lights and probes, which other passes make (imports until L4).
#pragma once
#include <array>
#include <functional>
#include <span>
#include "render_core/frame_plan.h"
#include "render_core/importer.h"

namespace lighting {
using namespace render;
enum class Image : u8 {
    Depth,                                  ///< the copy made behind the G-buffer: not the depth target the later passes go on drawing to
    Surface0, Surface1, Surface2, Surface3, ///< the G-buffer's colours: normals, light of its own, two of material
    Mask,                                   ///< how much of the shadowed lights reaches a texel
    SceneColour,                            ///< lit into, on top of what the frame before left
    Sky, ProbeArray,                        ///< cubes
    Volume0, Volume1, Volume2, Volume3, Volume4, Volume5, Volume6, VolumeIndex, VolumeA, VolumeB, ///< the baked light of the level
    DepthDrawn,                             ///< the depth target the copy was made of, with the blended surfaces drawn onto it since
    Count
};
enum class Buffer : u8 {
    ViewConstants, LightConstants, Table, ///< the camera; the sun and what goes with it; a table that stays
    TileLists, TileLights, TileProbes,    ///< the two lists of tiles; per tile its lights, its probes
    Lights, Spots, Probes,                ///< their records
    Arguments,                            ///< how long the two lists of tiles are, as group counts
    TileConstants,                        ///< what the tile passes take from the camera: ours, filled for each frame
    TileDepths, TileMarks, MoreProbes,    ///< per tile its nearest and farthest depth; per tile the second kind of probes (the fog's and the forward passes'), and their records
    Count
};
constexpr std::size_t Images = static_cast<std::size_t>(Image::Count), Buffers = static_cast<std::size_t>(Buffer::Count);
const char* NameOf(Image i);
const char* NameOf(Buffer b);
struct BufferFact {
    u64 address{}, bytes{}; ///< what is bound
    u64 owner{}, base{}, whole{}; ///< the buffer it is a part of: its number and where all of it lies now
    bool operator==(const BufferFact&) const = default;
};
struct ImageFact {
    u64 view{};    ///< by the device's number
    u64 texture{}; ///< whose view it is
    u32 width{}, height{}, depth{}, mips{}, layers{};
    u64 memory{}, memory_bytes{}; ///< the game's own storage for it (0 bytes: not said). The images of this renderer do not lie there: two textures on the same memory are two images
    bool operator==(const ImageFact&) const = default;
};
struct Facts {
    FrameStamp stamp{};
    u32 width{}, height{};       ///< of the scene colour
    u32 lights{}, second_list{}; ///< lights of the view; those of its other list
    bool compute{};              ///< the engine's setting: by compute programs (the only way here)
    bool volumes{};              ///< the level's baked light is there, whole
    u32 options{};               ///< the scene's lighting options: bit 0 the baked light, bit 1 no direct light
    std::array<u32, 2> tiles{};       ///< the tiles of 32 x 32 texels
    u32 tile_groups{};                ///< the engine's number of groups a row of the list pass
    std::array<u32, 3> tile_programs{}; ///< clear, per tile, lists
    std::array<u32, 44> tile_constants{};
    std::array<u32, 10> programs{}; ///< the engine's lighting programs by its own number, as their hashes
    std::array<ImageFact, Images> images{}; ///< the scene colour: the view it is written through
    std::array<BufferFact, Buffers> buffers{};
    std::array<u64, 16> samplers{};   ///< sampler objects, by the engine's slot
};
/// A word of the game's descriptors a program looks at: how many elements of `size` bytes the buffer has
struct Word { u8 at{}; Buffer of{}; u8 size{}; };
/// What a program binds, in the order its module lists them
struct Program {
    u32 hash{};
    const char* name{};
    std::span<const Image> images;
    std::span<const Buffer> buffers;
    u32 writes{}, keeps{};   ///< of the buffers, a bit for each place: written; of those the ones that are written onto what is there
    u32 descriptor_words{};  ///< the module also takes the game's descriptors as words, behind its buffers (0: it does not)
    std::span<const Word> words{}; ///< the only ones of them that are looked at
    std::span<const u8> samplers{}; ///< engine slots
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
    std::array<u32, 44> tile_constants{};
    std::array<ImageFact, Images> images{};
    std::array<BufferFact, Buffers> buffers{};
    std::array<u64, 16> samplers{};
};
/// How much of it is ours: the lighting alone, with the tile lists as somebody else left them, or the tile passes too
enum class Reach : u8 { Lighting, Tiles };
[[nodiscard]] Result<Deferred> Plan(const Facts& facts, Reach reach = Reach::Tiles);
/// A resource of the frame for each of its inputs, and of the buffers the part that is bound
struct Names {
    std::array<Key, Images> images{};
    std::array<Key, Buffers> buffers{};
    std::array<Part, Buffers> parts{};
};
[[nodiscard]] Imports::Fact StorageOf(const ImageFact& i);
[[nodiscard]] Imports::Fact StorageOf(const BufferFact& b);
/// What the passes bind, as storage with versions in the frame's table. `image`, `buffer`: what stands in it now, and who still has to write it
[[nodiscard]] Result<Names> Import(const Deferred& plan, Imports& imports, ResourceTable& table, const std::function<Imports::Content(Image)>& image, const std::function<Imports::Content(Buffer)>& buffer);
/// What the passes touch, in the planner's words. The same list the recorder binds from: a binding that is not declared cannot be recorded
[[nodiscard]] std::vector<PassDecl> Declare(const Deferred& plan, const Names& names);
/// The words of the game's descriptors a program looks at
[[nodiscard]] std::vector<u32> DescriptorWords(const Program& program, const Deferred& plan);
} // namespace lighting
