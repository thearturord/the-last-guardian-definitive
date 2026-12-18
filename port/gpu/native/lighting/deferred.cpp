// SPDX-License-Identifier: GPL-2.0-or-later
#include "lighting/deferred.h"

namespace lighting {
namespace {
using enum Image;
// The programs' own bindings, in the order of their modules. Read off the recorded modules of the cave (light1) and the engine's slots; tests/scene_replay/deferred.cpp holds every one of
// them against what the game bound, frame by frame
constexpr Image DirectImages[] = {Surface0, Depth, Surface1, Surface2, Surface3, SceneColour, Mask};
constexpr Buffer DirectBuffers[] = {Buffer::TileLists, Buffer::ViewConstants, Buffer::LightConstants, Buffer::TileLights, Buffer::Lights, Buffer::Spots};
constexpr Image MaterialImages[] = {Surface0, Depth, Surface1, Surface2, Surface3, Mask, SceneColour};
constexpr Buffer MaterialBuffers[] = {Buffer::TileLists, Buffer::LightConstants, Buffer::Table, Buffer::ViewConstants, Buffer::TileLights, Buffer::Lights, Buffer::Spots};
constexpr Image AmbientImages[] = {Surface0, Depth, Surface1, Surface2, Surface3, SceneColour, Volume0, VolumeIndex, VolumeA, VolumeB, Volume2, Volume4, Volume5, Volume3, Volume1, Volume6, ProbeArray, Sky};
constexpr Buffer AmbientBuffers[] = {Buffer::ViewConstants, Buffer::Table, Buffer::LightConstants, Buffer::TileProbes, Buffer::Probes};
constexpr u8 AmbientSamplers[] = {2, 3}; // (linear between mips, clamped and repeating)
constexpr Word DirectWords[] = {{78, Buffer::TileLists, 4}};
constexpr Buffer ClearBuffers[] = {Buffer::Arguments};
constexpr Image TileImages[] = {Depth, Surface3, DepthDrawn};
constexpr Buffer TileBuffers[] = {Buffer::Arguments, Buffer::TileLists, Buffer::TileConstants, Buffer::TileDepths};
constexpr Word TileWords[] = {{34, Buffer::TileLists, 4}};
constexpr Buffer ListBuffers[] = {Buffer::TileConstants, Buffer::TileDepths, Buffer::Lights, Buffer::TileLights, Buffer::Spots, Buffer::Probes, Buffer::TileProbes, Buffer::MoreProbes, Buffer::TileMarks};
constexpr Word ListWords[] = {{26, Buffer::TileLights, 2}, {30, Buffer::TileProbes, 2}, {34, Buffer::TileMarks, 2}};
constexpr Program Known[] = {
    {.hash = 0x9c667237, .name = "tiles, clear", .images = {}, .buffers = ClearBuffers, .writes = 1},
    {.hash = 0xd3bcee20, .name = "tiles, depth and kind", .images = TileImages, .buffers = TileBuffers, .writes = 0b1011, .keeps = 0b0001, .descriptor_words = 44, .words = TileWords}, // (counts up from the zeros. What is behind the end of a list is whatever it was: nobody reads there, deferred.cpp proves it)
    {.hash = 0x63375a84, .name = "tiles, lists", .images = {}, .buffers = ListBuffers, .writes = 0b101001000, .descriptor_words = 40, .words = ListWords}, // (the same behind a tile's last light)
    {.hash = 0xc7bc26c4, .name = "deferred, first list", .images = DirectImages, .buffers = DirectBuffers, .descriptor_words = 88, .words = DirectWords},
    {.hash = 0xf3d1253d, .name = "deferred, second list", .images = MaterialImages, .buffers = MaterialBuffers},
    {.hash = 0x775d0654, .name = "deferred, ambient", .images = AmbientImages, .buffers = AmbientBuffers, .samplers = AmbientSamplers},
};
constexpr u64 ListedLights = 128, ListedProbes = 32, ListedMarks = 16; ///< bytes a tile has in each list
} // namespace
const char* NameOf(Image i) {
    constexpr const char* n[Images] = {"depth copy", "surface 0", "surface 1", "surface 2", "surface 3", "light mask", "scene colour", "sky cube", "probe cubes", "volume 0", "volume 1", "volume 2", "volume 3", "volume 4", "volume 5", "volume 6", "volume index", "volume a", "volume b", "depth drawn on"};
    return n[static_cast<std::size_t>(i)];
}
const char* NameOf(Buffer b) {
    constexpr const char* n[Buffers] = {"view constants", "light constants", "table", "tile lists", "tile lights", "tile probes", "lights", "spots", "probes", "tile arguments", "tile constants", "tile depths", "tile marks", "more probes"};
    return n[static_cast<std::size_t>(b)];
}
const Program* Find(u32 hash) {
    for (const Program& p : Known) if (p.hash == hash) return &p;
    return nullptr;
}
Result<Deferred> Plan(const Facts& f, Reach reach) {
    const auto no = [](const char* why) { return Refusal{Code::UnprovenFeature, {}, why}; };
    Deferred d{.stamp = f.stamp, .width = f.width, .height = f.height, .tile_constants = f.tile_constants, .images = f.images, .buffers = f.buffers, .samplers = f.samplers};
    d.buffers[static_cast<std::size_t>(Buffer::TileConstants)] = {0, sizeof f.tile_constants};
    if ((f.lights | f.second_list) == 0) return d; // (the engine lights nothing either)
    if (!f.compute) return no("the engine lights with draws here");
    if ((f.options & 2) != 0) return no("a scene without direct light");
    if (f.second_list != 0) return no("a second list of lights");
    if ((f.options & 1) == 0 || !f.volumes) return no("a level without baked light");
    if (f.width == 0 || f.height == 0) return Refusal{Code::NoTarget, {}, "no scene colour"};
    // These are the only two published constant layouts verified for this path.
    // Refuse a truncated block before planning any writes to scene colour.
    if (f.buffers[static_cast<std::size_t>(Buffer::ViewConstants)].bytes != 688 ||
        f.buffers[static_cast<std::size_t>(Buffer::LightConstants)].bytes != 192)
        return Refusal{Code::RangeOutOfLease, {}, "unsupported lighting constant layout"};
    std::optional<Refusal> lacks;
    const auto whole = [&](const Program* p) {
        if (p == nullptr) { lacks = no("a lighting program nobody has compared yet"); return false; }
        for (const Image i : p->images) if (f.images[static_cast<std::size_t>(i)].view == 0 || f.images[static_cast<std::size_t>(i)].texture == 0) { lacks = Refusal{Code::MissingProducer, {}, std::string{p->name} + " has no " + NameOf(i)}; return false; }
        for (const Buffer b : p->buffers) if (b != Buffer::TileConstants && (f.buffers[static_cast<std::size_t>(b)].address == 0 || f.buffers[static_cast<std::size_t>(b)].bytes == 0)) { lacks = Refusal{Code::MissingProducer, {}, std::string{p->name} + " has no " + NameOf(b)}; return false; }
        return true;
    };
    // Importing the lists still requires the exact consumer ABI. A known
    // shader at the wrong index can clear storage instead of reading it.
    if (f.programs[2]!=0xc7bc26c4 || f.programs[3]!=0xf3d1253d || f.programs[9]!=0x775d0654)
        return no("unverified deferred program order");
    const auto bytes = [&](Buffer b) { return f.buffers[static_cast<std::size_t>(b)].bytes; };
    if (bytes(Buffer::Lights)!=94208 || bytes(Buffer::Spots)!=32768 ||
        bytes(Buffer::Table)!=16384 || bytes(Buffer::Probes)!=16384 ||
        (reach==Reach::Tiles && bytes(Buffer::MoreProbes)!=16384))
        return Refusal{Code::RangeOutOfLease, {}, "unsupported lighting table layout"};
    const u64 n = u64{f.tiles[0]} * f.tiles[1];
    if (n == 0 || f.width>~u32{}-31 || f.height>~u32{}-31 ||
        f.tiles[0] != (f.width + 31) / 32 || f.tiles[1] != (f.height + 31) / 32)
        return no("tiles of another size than the picture's");
    if (bytes(Buffer::Arguments)!=24 || bytes(Buffer::TileLists)<n*16*2*4 ||
        bytes(Buffer::TileLights)<n*ListedLights || bytes(Buffer::TileProbes)<n*ListedProbes)
        return Refusal{Code::RangeOutOfLease, {}, "a deferred input does not hold every tile"};
    if (reach == Reach::Tiles) {
        if (f.tile_groups != (f.tiles[0]+63)/64 || f.tile_constants[32] != f.tiles[0] ||
            f.tile_constants[33] != f.tiles[1]) return no("tile dispatch of another size");
        constexpr u32 as[] = {0x9c667237, 0xd3bcee20, 0x63375a84}; // (what each of the three is taken for, and no other way round)
        const std::array<std::array<u32, 3>, 3> groups{{{1, 1, 1}, {f.tiles[0], f.tiles[1], 1}, {f.tile_groups, f.tiles[1], 1}}};
        for (u32 i = 0; i < 3; ++i) {
            const Program* p = f.tile_programs[i] == as[i] ? Find(as[i]) : nullptr;
            if (!whole(p)) return *lacks;
            d.passes.push_back({.program = p, .groups = groups[i]});
        }
        if (bytes(Buffer::TileDepths) != n * 8 || bytes(Buffer::TileMarks) < n * ListedMarks) return Refusal{Code::RangeOutOfLease, {}, "a tile buffer that does not hold every tile"};
    }
    const u32 direct = (f.options & 1) * 2;
    for (const auto& [number, at] : {std::pair{direct, 12}, std::pair{direct + 1, 0}, std::pair{9u, -1}}) {
        const Program* p = Find(f.programs[number]);
        if (!whole(p)) return *lacks;
        if (at >= 0 && f.buffers[static_cast<std::size_t>(Buffer::Arguments)].bytes < static_cast<u64>(at) + 12) return Refusal{Code::RangeOutOfLease, {}, "the group counts lie outside their buffer"};
        if (at >= 0) d.passes.push_back({.program = p, .indirect = true, .arguments = static_cast<u64>(at)});
        else d.passes.push_back({.program = p, .groups = {(f.width + 7) / 8, (f.height + 7) / 8, 1}});
    }
    for (const Pass& pass : d.passes) for (Buffer b : pass.program->buffers) {
        if (b==Buffer::TileConstants) continue;
        const auto& range=d.buffers[static_cast<std::size_t>(b)];
        if (range.address>~u64{}-range.bytes || range.base>~u64{}-range.whole ||
            range.address<range.base || range.address+range.bytes>range.base+range.whole)
            return Refusal{Code::RangeOutOfLease, {}, "wrapped or unowned lighting range"};
    }
    const auto& args=d.buffers[static_cast<std::size_t>(Buffer::Arguments)];
    if (!args.address || args.address!=args.base || args.whole!=args.bytes || args.base>~u64{}-args.whole)
        return Refusal{Code::RangeOutOfLease, {}, "invalid indirect argument range"};
    return d;
}
Imports::Fact StorageOf(const ImageFact& i) { return {.owner = i.texture, .image = true, .width = i.width, .height = i.height, .mips = i.mips, .layers = i.layers}; }
Imports::Fact StorageOf(const BufferFact& b) { return {.owner = b.owner, .address = b.base, .bytes = b.whole}; }
Result<Names> Import(const Deferred& plan, Imports& imports, ResourceTable& table, const std::function<Imports::Content(Image)>& image, const std::function<Imports::Content(Buffer)>& buffer) {
    Names n;
    std::optional<Refusal> no;
    const auto take = [&](Buffer b) {
        const std::size_t i = static_cast<std::size_t>(b);
        const BufferFact& f = plan.buffers[i];
        if (no || n.buffers[i].valid()) return;
        if (b == Buffer::TileConstants) { n.buffers[i] = imports.Own(table, static_cast<u32>(i), f.bytes); return; }
        if (f.address > ~u64{} - f.bytes || f.base > ~u64{} - f.whole || f.address < f.base || f.address + f.bytes > f.base + f.whole) { no = Refusal{Code::RangeOutOfLease, {}, std::string{NameOf(b)} + " reaches out of its buffer"}; return; }
        n.buffers[i] = imports.Put(table, StorageOf(f), buffer(b)), n.parts[i] = {f.address - f.base, f.address - f.base + f.bytes};
    };
    for (const Pass& p : plan.passes) {
        for (const Image i : p.program->images) if (Key& k = n.images[static_cast<std::size_t>(i)]; !k.valid()) k = imports.Put(table, StorageOf(plan.images[static_cast<std::size_t>(i)]), image(i));
        for (const Buffer b : p.program->buffers) take(b);
        if (p.indirect) take(Buffer::Arguments);
    }
    if (no) return *no;
    return n;
}
std::vector<PassDecl> Declare(const Deferred& plan, const Names& names) {
    std::vector<PassDecl> out;
    for (const Pass& p : plan.passes) {
        PassDecl d{.name = p.program->name};
        for (const Image i : p.program->images) {
            const bool target = i == Image::SceneColour;
            d.uses.push_back({names.images[static_cast<std::size_t>(i)], Stage::Compute, target, {}, target}); // (onto what is there: each adds to it, and 1,188 to 2,432 texels are left as they were)
        }
        for (std::size_t k = 0; k < p.program->buffers.size(); ++k) {
            const std::size_t b = static_cast<std::size_t>(p.program->buffers[k]);
            d.uses.push_back({names.buffers[b], Stage::Compute, (p.program->writes >> k & 1) != 0, names.parts[b], (p.program->keeps >> k & 1) != 0});
        }
        const std::size_t a = static_cast<std::size_t>(Buffer::Arguments);
        if (p.indirect) d.uses.push_back({names.buffers[a], Stage::Indirect, false, {names.parts[a].begin + p.arguments, names.parts[a].begin + p.arguments + 12}});
        out.push_back(std::move(d));
    }
    return out;
}
std::vector<u32> DescriptorWords(const Program& program, const Deferred& plan) {
    std::vector<u32> w(program.descriptor_words);
    for (const Word& x : program.words) w[x.at] = static_cast<u32>(plan.buffers[static_cast<std::size_t>(x.of)].bytes / x.size);
    return w;
}
} // namespace lighting
