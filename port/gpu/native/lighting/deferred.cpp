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
constexpr Program Known[] = {
    {0xc7bc26c4, "deferred, first list", DirectImages, DirectBuffers, 88, 78, {}},
    {0xf3d1253d, "deferred, second list", MaterialImages, MaterialBuffers, 0, 0, {}},
    {0x775d0654, "deferred, ambient", AmbientImages, AmbientBuffers, 0, 0, AmbientSamplers},
};
} // namespace
const char* NameOf(Image i) {
    constexpr const char* n[Images] = {"depth copy", "surface 0", "surface 1", "surface 2", "surface 3", "light mask", "scene colour", "sky cube", "probe cubes", "volume 0", "volume 1", "volume 2", "volume 3", "volume 4", "volume 5", "volume 6", "volume index", "volume a", "volume b"};
    return n[static_cast<std::size_t>(i)];
}
const char* NameOf(Buffer b) {
    constexpr const char* n[Buffers] = {"view constants", "light constants", "table", "tile lists", "tile lights", "tile probes", "lights", "spots", "probes", "tile arguments"};
    return n[static_cast<std::size_t>(b)];
}
const Program* Find(u32 hash) {
    for (const Program& p : Known) if (p.hash == hash) return &p;
    return nullptr;
}
Result<Deferred> Plan(const Facts& f) {
    const auto no = [](const char* why) { return Refusal{Code::UnprovenFeature, {}, why}; };
    Deferred d{.stamp = f.stamp, .width = f.width, .height = f.height, .images = f.images, .buffers = f.buffers, .samplers = f.samplers};
    if ((f.lights | f.second_list) == 0) return d; // (the engine lights nothing either)
    if (!f.compute) return no("the engine lights with draws here");
    if ((f.options & 2) != 0) return no("a scene without direct light");
    if (f.second_list != 0) return no("a second list of lights");
    if ((f.options & 1) == 0 || !f.volumes) return no("a level without baked light");
    if (f.width == 0 || f.height == 0) return Refusal{Code::NoTarget, {}, "no scene colour"};
    const u32 direct = (f.options & 1) * 2;
    for (const auto& [number, at] : {std::pair{direct, 12}, std::pair{direct + 1, 0}, std::pair{9u, -1}}) {
        const Program* p = Find(f.programs[number]);
        if (p == nullptr) return no("a lighting program nobody has compared yet");
        for (const Image i : p->images) if (f.images[static_cast<std::size_t>(i)] == 0) return Refusal{Code::MissingProducer, {}, std::string{p->name} + " has no " + NameOf(i)};
        for (const Buffer b : p->buffers) if (f.buffers[static_cast<std::size_t>(b)].address == 0 || f.buffers[static_cast<std::size_t>(b)].bytes == 0) return Refusal{Code::MissingProducer, {}, std::string{p->name} + " has no " + NameOf(b)};
        if (at >= 0 && f.buffers[static_cast<std::size_t>(Buffer::Arguments)].bytes < static_cast<u64>(at) + 12) return Refusal{Code::RangeOutOfLease, {}, "the group counts lie outside their buffer"};
        if (at >= 0) d.passes.push_back({.program = p, .indirect = true, .arguments = static_cast<u64>(at)});
        else d.passes.push_back({.program = p, .groups = {(f.width + 7) / 8, (f.height + 7) / 8, 1}});
    }
    return d;
}
std::vector<PassDecl> Declare(const Deferred& plan, const Names& names) {
    std::vector<PassDecl> out;
    for (const Pass& p : plan.passes) {
        PassDecl d{.name = p.program->name};
        for (const Image i : p.program->images) {
            const bool target = i == Image::SceneColour;
            d.uses.push_back({names.images[static_cast<std::size_t>(i)], Stage::Compute, target, {}, target}); // (onto what is there: each adds to it, and 1,188 to 2,432 texels are left as they were)
        }
        for (const Buffer b : p.program->buffers) d.uses.push_back({names.buffers[static_cast<std::size_t>(b)], Stage::Compute, false, {}});
        if (p.indirect) d.uses.push_back({names.buffers[static_cast<std::size_t>(Buffer::Arguments)], Stage::Indirect, false, {p.arguments, p.arguments + 12}});
        out.push_back(std::move(d));
    }
    return out;
}
std::vector<u32> DescriptorWords(const Program& program, const Deferred& plan) {
    std::vector<u32> w(program.descriptor_words);
    if (!w.empty()) w[program.elements_word] = static_cast<u32>(plan.buffers[static_cast<std::size_t>(Buffer::TileLists)].bytes / 4);
    return w;
}
} // namespace lighting
