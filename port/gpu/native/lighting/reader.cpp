// SPDX-License-Identifier: GPL-2.0-or-later
// Compiled in the game (memory as it is) and in the replay over a capture at the same addresses (SHADOW_READER_OFFLINE).
#include "lighting/reader.h"
#include <algorithm>
#include <bit>
#include "shadow_live/reader.h"
#ifdef SHADOW_READER_OFFLINE
#include "scene_replay/guest.h"
#else
#include "native/native_guest.h"
#endif

namespace Core::Lighting {
using namespace Core::NativeGuest;
using lighting::Image;
using lighting::Buffer;
namespace {
/// A view's number and whose it is (view + 0x30: the texture), with the description the texture was made from: what the device's image is made from too (native_device.cpp ReadResourceObject).
/// The console's own words of it may say less: the probe cubes have 8 mips and show 7
lighting::ImageFact Named(u64 view) {
    if (view == 0) return {};
    const u64 t = R<u64>(view + 0x30), kind = t != 0 ? R<u64>(t + 0x120) >> 32 : 0;
    if (kind < 2 || kind > 4) return {.view = R<u64>(view + 0x10)}; // (a buffer's view, or none at all: no texture)
    const auto d = R<std::array<u32, 5>>(t + 0x180);
    lighting::ImageFact f{.view = R<u64>(view + 0x10), .texture = R<u64>(t + 0x10), .width = std::max(d[0], 1u), .height = kind == 2 ? 1 : std::max(d[1], 1u), .depth = kind == 4 ? std::max(d[2], 1u) : 1, .mips = d[kind == 2 ? 1 : kind == 3 ? 2 : 3],
                          .layers = kind == 4 ? 1 : std::max(d[kind == 2 ? 2 : 3], 1u), .memory = R<u64>(t + 0x30), .memory_bytes = R<u64>(t + 0x38)};
    const u32 all = static_cast<u32>(std::bit_width(std::max({f.width, f.height, f.depth})));
    f.mips = f.mips == 0 ? all : std::min(f.mips, all); // (0: down to one texel)
    return f;
}
/// A target's two views: to read it, to write it from a compute program
u64 Reading(u64 target) { return target != 0 ? R<u64>(target + 0x48) : 0; }
u64 Writing(u64 target) { return target != 0 ? R<u64>(target + 0x50) : 0; }
/// The view of a texture object, once it is on the device
u64 TextureView(u64 texture) {
    const u64 data = texture != 0 && R<u32>(texture + 0x20) == 0 ? R<u64>(texture + 0x38) : 0;
    return data != 0 ? R<u64>(data + 0x48) : 0;
}
lighting::BufferFact Structured(u64 view) {
    const auto b = ShadowLive::View(view);
    const u64 of = view != 0 ? R<u64>(view + 0x30) : 0;
    if (of == 0) return {b.address, b.bytes};
    return {b.address, b.bytes, R<u64>(of + 0x10), R<u64>(of + 0x30), R<u32>(of + 0x180)};
}
/// A buffer object's own descriptor and size (constants, arguments): where its contents of now lie, which for the ones written every frame is another place every time
lighting::BufferFact Whole(u64 buffer, u32 size_at) {
    if (buffer == 0) return {};
    const u64 address = u64{R<u32>(buffer + 0x60)} | u64{R<u32>(buffer + 0x64) & 0xffu} << 32, bytes = R<u32>(buffer + size_at);
    return {address, bytes, R<u64>(buffer + 0x10), address, bytes};
}
/// All of the buffer a view is of
lighting::BufferFact Behind(u64 view) {
    const u64 of = view != 0 ? R<u64>(view + 0x30) : 0;
    if (of == 0) return {};
    return {R<u64>(of + 0x30), R<u32>(of + 0x180), R<u64>(of + 0x10), R<u64>(of + 0x30), R<u32>(of + 0x180)};
}
/// What the tile passes are told of the view (the words the engine's own pass writes at + 0xa0 of its object: native_post_effects.cpp TileCullConstants)
std::array<u32, 44> TileConstants(u64 rd, u64 tiles, u64 view) {
    std::array<u32, 44> w{};
    for (u32 i = 0; i < 16; ++i) w[i] = R<u32>(view + 4 * i);
    for (u32 column = 0; column < 3; ++column) for (u32 row = 0; row < 4; ++row) w[16 + 4 * column + row] = R<u32>(view + 0x80 + 0x10 * row + 4 * column);
    const u64 range = R<u64>(view + 0x298);
    w[28] = R<u32>(range + 0x1f8), w[29] = R<u32>(range + 0x1fc), w[30] = R<u32>(range + 0x1f0), w[31] = R<u32>(range + 0x1f4);
    w[32] = R<u32>(tiles), w[33] = R<u32>(tiles + 4), w[34] = R<u32>(tiles + 8), w[35] = R<u32>(tiles + 12);
    for (u32 i = 0; i < 4; ++i) w[36 + i] = R<u32>(rd + 0x31d0 + 4 * i);
    w[40] = R<u32>(rd + 0x87f8), w[41] = R<u32>(rd + 0x8820); // (how many probes of either kind)
    return w;
}
} // namespace
void ReadFacts(u64 rd, u64 view, u64 targets, lighting::Facts& f) {
    const auto image = [&](Image i) -> lighting::ImageFact& { return f.images[static_cast<std::size_t>(i)]; };
    const auto buffer = [&](Buffer b) -> lighting::BufferFact& { return f.buffers[static_cast<std::size_t>(b)]; };
    const u64 surfaces = R<u64>(targets), lit = R<u64>(targets + 8), tiles = R<u64>(targets + 0x38), scene = R<u64>(view + 0x448), baked = R<u64>(view + 0x458);
    f.width = R<u32>(lit + 0x84), f.height = R<u32>(lit + 0x88);
    f.lights = R<u32>(view + 0x480), f.second_list = R<u32>(view + 0x6d8), f.options = R<u32>(scene + 0x300);
    f.compute = R<u32>(R<u64>(scene + 0x2c8) + 0x24) == 1;
    for (u32 i = 0; i < f.programs.size(); ++i) {
        const u64 program = R<u64>(rd + 0x1008 + 0x10ull * i);
        f.programs[i] = program != 0 ? static_cast<u32>(ShadowLive::ReadShaderHash(program)) : 0;
    }
    image(Image::Depth) = Named(Reading(R<u64>(R<u64>(rd + 0x3b0) + 0x50)));
    for (u32 i = 0; i < 4; ++i) f.images[static_cast<std::size_t>(Image::Surface0) + i] = Named(Reading(R<u64>(surfaces + 0x20 + 8ull * i)));
    image(Image::Mask) = Named(Reading(R<u64>(R<u64>(targets + 0x20) + 0x20)));
    image(Image::SceneColour) = Named(Writing(R<u64>(lit + 0x20)));
    image(Image::Sky) = Named(TextureView(R<u64>(scene + 0x248)));
    image(Image::ProbeArray) = Named(R<u64>(rd + 0x87e8));
    f.volumes = baked != 0 && R<u32>(baked + 0x270) == 3 && R<u32>(baked + 0x258) == 7;
    for (u32 i = 0; i < 10; ++i) f.images[static_cast<std::size_t>(Image::Volume0) + i] = f.volumes ? Named(TextureView(R<u64>(R<u64>(baked + (i < 7 ? 0x250 : 0x268)) + 8ull * (i < 7 ? i : i - 7)))) : lighting::ImageFact{};
    buffer(Buffer::ViewConstants) = Whole(R<u64>(rd + 0x2bc0), 0x180), buffer(Buffer::LightConstants) = Whole(R<u64>(rd + 0x3240), 0x180);
    buffer(Buffer::Table) = Structured(R<u64>(rd + 0x4060));
    buffer(Buffer::TileLists) = Structured(R<u64>(tiles + 0x90)), buffer(Buffer::TileLights) = Structured(R<u64>(tiles + 0x18)), buffer(Buffer::TileProbes) = Structured(R<u64>(tiles + 0x38));
    buffer(Buffer::Lights) = Structured(R<u64>(rd + 0x4448)), buffer(Buffer::Spots) = Structured(R<u64>(rd + 0x4458)), buffer(Buffer::Probes) = Structured(R<u64>(rd + 0x4460));
    buffer(Buffer::Arguments) = Whole(R<u64>(tiles + 0x78), 0x68);
    image(Image::DepthDrawn) = Named(Reading(R<u64>(R<u64>(rd + 0x3a8) + 0x50)));
    buffer(Buffer::TileDepths) = Structured(R<u64>(tiles + 0x68)), buffer(Buffer::TileMarks) = Behind(R<u64>(tiles + 0x50)), buffer(Buffer::MoreProbes) = Structured(R<u64>(rd + 0x4468));
    f.tiles = {R<u32>(tiles), R<u32>(tiles + 4)}, f.tile_groups = R<u32>(tiles + 0x58), f.tile_constants = TileConstants(rd, tiles, view);
    for (u32 i = 0; i < 3; ++i) {
        const u64 program = R<u64>(rd + 0x1298 + 0x10ull * i);
        f.tile_programs[i] = program != 0 ? static_cast<u32>(ShadowLive::ReadShaderHash(program)) : 0;
    }
    f.samplers = R<std::array<u64, 16>>(rd + 0x3ba0);
}
void ReadFacts(u64 rd, u64 view, u64 targets, lighting::MaskFacts& f) {
    const u64 mask = R<u64>(targets + 0x20), drawn = R<u64>(rd + 0x3a8);
    f.width = R<u32>(mask + 0x84), f.height = R<u32>(mask + 0x88), f.cascades = R<u8>(view + 0xa49) != 0;
    f.target = Named(Writing(mask)), f.depth = Named(Reading(R<u64>(drawn + 0x50)));
    f.camera = Whole(R<u64>(rd + 0x2bc0), 0x180);
    f.camera_world = R<lighting::Matrix>(view + 0x210), f.camera_unprojected = R<lighting::Matrix>(view + 0x250), f.shadow_size = R<u32>(rd + 0x4118);
    constexpr u32 programs[] = {0x7a8, 0x7b8, 0xbf8};
    for (u32 i = 0; i < 3; ++i) if (const u64 p = R<u64>(rd + programs[i]); p != 0) f.programs[i] = static_cast<u32>(ShadowLive::ReadShaderHash(p));
    for (u32 i = 0; i < 2; ++i) if (const u64 s = R<u64>(rd + (i == 0 ? 0x3c70 : 0x3c78)); s != 0) f.states[i] = R<lighting::DepthStencilWords>(s + 0x30);
    if (const u64 r = R<u64>(rd + 0x3bf8); r != 0) f.raster = {R<u32>(r + 0x30), R<u32>(r + 0x34), R<u8>(r + 0x38), R<u8>(r + 0x48)};
    f.sampler = R<u64>(rd + 0x3ba0 + 8 * 9); // (the engine's pass finds it bound already: the one that compares)
    f.count = R<u32>(rd + 0x4400);
    for (u32 i = 0; i < std::min(f.count, lighting::MaskLights); ++i) {
        lighting::SpotFact& s = f.spots[i];
        s.slot = R<u32>(rd + 0x43f0 + 4ull * i);
        if (s.slot >= lighting::MaskLights) return; // (refused by the plan; nothing is known of its place in the tables)
        const u64 entry = rd + 0x41f0 + 16ull * s.slot, light_view = R<u64>(entry), light = light_view != 0 ? R<u64>(light_view + 0x2c8) : 0, map = R<u32>(entry + 8);
        if (const u64 b = R<u64>(rd + 0x3ca8 + 8ull * (8 + s.slot)); b != 0) s.write_mask = R<u8>(b + 0x31) == 0 && R<u8>(b + 0x34) == 0 ? R<u8>(b + 0x50) & 15u : 0;
        if (light == 0 || map >= 4) continue;
        s.clip_to_world = R<lighting::Matrix>(light + 0x190);
        s.shadow = Named(R<u64>(rd + 0x4188 + 8ull * map)), s.world = R<lighting::Matrix>(light + 0x90), s.projection = R<lighting::Matrix>(light + 0xd0);
        s.bias = R<u32>(light + 4), s.strength = R<u32>(light + 8);
    }
}
std::vector<render::u8> ReadConstants(const lighting::BufferFact& b) {
    if (!b.address || !b.bytes || b.bytes > 4096 || (b.bytes & 3) ||
        b.address > ~u64{} - b.bytes) return {};
    std::vector<render::u8> v(b.bytes);
    for (u64 i = 0; i + 4 <= v.size(); i += 4) {
        const u32 w = R<u32>(b.address + i);
        std::memcpy(v.data() + i, &w, 4);
    }
    return v;
}
} // namespace Core::Lighting
