// SPDX-License-Identifier: GPL-2.0-or-later
// Compiled in the game (memory as it is) and in the replay over a capture at the same addresses (SHADOW_READER_OFFLINE).
#include "lighting/reader.h"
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
u64 NumberOf(u64 view) { return view != 0 ? R<u64>(view + 0x10) : 0; }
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
    return {b.address, b.bytes};
}
/// A buffer object's own descriptor and size (constants, arguments)
lighting::BufferFact Whole(u64 buffer, u32 size_at) {
    if (buffer == 0) return {};
    return {u64{R<u32>(buffer + 0x60)} | u64{R<u32>(buffer + 0x64) & 0xffu} << 32, R<u32>(buffer + size_at)};
}
} // namespace
void ReadFacts(u64 rd, u64 view, u64 targets, lighting::Facts& f) {
    const auto image = [&](Image i) -> u64& { return f.images[static_cast<std::size_t>(i)]; };
    const auto buffer = [&](Buffer b) -> lighting::BufferFact& { return f.buffers[static_cast<std::size_t>(b)]; };
    const u64 surfaces = R<u64>(targets), lit = R<u64>(targets + 8), tiles = R<u64>(targets + 0x38), scene = R<u64>(view + 0x448), baked = R<u64>(view + 0x458);
    f.width = R<u32>(lit + 0x84), f.height = R<u32>(lit + 0x88);
    f.lights = R<u32>(view + 0x480), f.second_list = R<u32>(view + 0x6d8), f.options = R<u32>(scene + 0x300);
    f.compute = R<u32>(R<u64>(scene + 0x2c8) + 0x24) == 1;
    for (u32 i = 0; i < f.programs.size(); ++i) {
        const u64 program = R<u64>(rd + 0x1008 + 0x10ull * i);
        f.programs[i] = program != 0 ? static_cast<u32>(ShadowLive::ReadShaderHash(program)) : 0;
    }
    image(Image::Depth) = NumberOf(Reading(R<u64>(R<u64>(rd + 0x3b0) + 0x50)));
    for (u32 i = 0; i < 4; ++i) f.images[static_cast<std::size_t>(Image::Surface0) + i] = NumberOf(Reading(R<u64>(surfaces + 0x20 + 8ull * i)));
    image(Image::Mask) = NumberOf(Reading(R<u64>(R<u64>(targets + 0x20) + 0x20)));
    image(Image::SceneColour) = NumberOf(Writing(R<u64>(lit + 0x20)));
    image(Image::Sky) = NumberOf(TextureView(R<u64>(scene + 0x248)));
    image(Image::ProbeArray) = NumberOf(R<u64>(rd + 0x87e8));
    f.volumes = baked != 0 && R<u32>(baked + 0x270) == 3 && R<u32>(baked + 0x258) == 7;
    for (u32 i = 0; i < 10; ++i) f.images[static_cast<std::size_t>(Image::Volume0) + i] = f.volumes ? NumberOf(TextureView(R<u64>(R<u64>(baked + (i < 7 ? 0x250 : 0x268)) + 8ull * (i < 7 ? i : i - 7)))) : 0;
    buffer(Buffer::ViewConstants) = Whole(R<u64>(rd + 0x2bc0), 0x180), buffer(Buffer::LightConstants) = Whole(R<u64>(rd + 0x3240), 0x180);
    buffer(Buffer::Table) = Structured(R<u64>(rd + 0x4060));
    buffer(Buffer::TileLists) = Structured(R<u64>(tiles + 0x90)), buffer(Buffer::TileLights) = Structured(R<u64>(tiles + 0x18)), buffer(Buffer::TileProbes) = Structured(R<u64>(tiles + 0x38));
    buffer(Buffer::Lights) = Structured(R<u64>(rd + 0x4448)), buffer(Buffer::Spots) = Structured(R<u64>(rd + 0x4458)), buffer(Buffer::Probes) = Structured(R<u64>(rd + 0x4460));
    buffer(Buffer::Arguments) = Whole(R<u64>(tiles + 0x78), 0x68);
    f.samplers = R<std::array<u64, 16>>(rd + 0x3ba0);
}
std::vector<render::u8> ReadConstants(const lighting::BufferFact& b) {
    std::vector<render::u8> v(b.address != 0 && b.bytes <= 4096 ? b.bytes : 0);
    for (u64 i = 0; i + 4 <= v.size(); i += 4) {
        const u32 w = R<u32>(b.address + i);
        std::memcpy(v.data() + i, &w, 4);
    }
    return v;
}
} // namespace Core::Lighting
