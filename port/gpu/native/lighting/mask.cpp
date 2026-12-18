// SPDX-License-Identifier: GPL-2.0-or-later
#include "lighting/mask.h"
#include <algorithm>
#include <bit>
#include <cstring>
#include <cmath>

namespace lighting {
namespace {
// The engine adds the four products of a row in pairs, and not everywhere the same ones. (Addition does not care for left and right, only for the pairs.)
enum class Pairs { First, Outer, Even }; ///< (0+1)+(2+3), (0+3)+(1+2), (0+2)+(1+3)
Matrix Times(const Matrix& a, const Matrix& b, const auto& pairs) {
    Matrix m{};
    for (u32 r = 0; r < 4; ++r) for (u32 c = 0; c < 4; ++c) {
        const std::array<float, 4> p{a[4 * r] * b[c], a[4 * r + 1] * b[4 + c], a[4 * r + 2] * b[8 + c], a[4 * r + 3] * b[12 + c]};
        const Pairs how = pairs(r, c);
        m[4 * r + c] = how == Pairs::First ? (p[0] + p[1]) + (p[2] + p[3]) : how == Pairs::Outer ? (p[0] + p[3]) + (p[1] + p[2]) : (p[0] + p[2]) + (p[1] + p[3]);
    }
    return m;
}
/// By cofactors; a matrix that has none becomes 1
Matrix Inverse(const Matrix& m) {
    const auto at = [&](u32 r, u32 c) { return m[4 * r + c]; };
    const auto minor = [&](u32 r, u32 s, u32 c, u32 d) { return at(r, c) * at(s, d) - at(s, c) * at(r, d); };
    const float a = minor(1, 0, 3, 2), b = minor(2, 0, 3, 2), c = minor(3, 0, 3, 2), d = minor(2, 1, 3, 2), e = minor(3, 1, 3, 2), f = minor(3, 2, 3, 2);
    const float i0 = at(0, 1) * d + (at(2, 1) * a - at(1, 1) * b), i1 = at(0, 1) * e + (at(3, 1) * a - at(1, 1) * c), i2 = at(0, 1) * f + (at(3, 1) * b - at(2, 1) * c), i3 = at(3, 1) * d + (at(1, 1) * f - at(2, 1) * e);
    const float up = i1 * at(2, 0) + i3 * at(0, 0), down = i2 * at(1, 0) + i0 * at(3, 0), det = up - down, size = 0.0f < det ? det : down - up;
    if (!(size > 9.999999747378752e-06f)) return {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    const float g = at(1, 1) * at(0, 0) - at(0, 1) * at(1, 0), h = at(2, 1) * at(0, 0) - at(2, 0) * at(0, 1), k = at(3, 1) * at(0, 0) - at(3, 0) * at(0, 1);
    const float l = at(1, 0) * at(2, 1) - at(2, 0) * at(1, 1), n = at(1, 0) * at(3, 1) - at(3, 0) * at(1, 1), o = at(2, 0) * at(3, 1) - at(3, 0) * at(2, 1);
    const float v = 1.0f / det, w = -v;
    return {i3 * v, i2 * w, i1 * v, i0 * w,
            w * ((at(1, 0) * f - at(2, 0) * e) + at(3, 0) * d), v * ((at(0, 0) * f - at(2, 0) * c) + at(3, 0) * b), w * ((at(0, 0) * e - at(1, 0) * c) + at(3, 0) * a), v * ((at(0, 0) * d - at(1, 0) * b) + at(2, 0) * a),
            v * ((o * at(1, 3) + l * at(3, 3)) - n * at(2, 3)), v * (k * at(2, 3) - (o * at(0, 3) + h * at(3, 3))), v * ((n * at(0, 3) + g * at(3, 3)) - k * at(1, 3)), (h * at(1, 3) - (l * at(0, 3) + g * at(2, 3))) * v,
            (n * at(2, 2) - (o * at(1, 2) + l * at(3, 2))) * v, v * ((o * at(0, 2) + h * at(3, 2)) - k * at(2, 2)), (k * at(1, 2) - (n * at(0, 2) + g * at(3, 2))) * v, v * ((l * at(0, 2) + g * at(2, 2)) - h * at(1, 2))};
}
constexpr DepthStencilWords Volume{1, 0, 2, 0x070701, 0, 6, 0, 8, 0, 7, 0, 8}; // inside: behind a front face and before a back face. The count is the lowest three bits; depth is only looked at
constexpr DepthStencilWords Strip{0, 0, 4, 0x070701, 0, 0, 4, 3, 0, 0, 0, 8};  // where it is 1, and one less then
constexpr std::array<float, 16> Corner{-1, -1, 0, 1, -1, 1, 0, 0, 1, -1, 1, 1, 1, 1, 1, 0};
} // namespace
SpotConstants ConstantsOf(const SpotFact& s, const Matrix& camera_world, const Matrix& camera_unprojected, u32 shadow_size) {
    const auto first = [](u32, u32) { return Pairs::First; };
    const Matrix a = Times(camera_world, Inverse(s.world), first);
    const Matrix b = Times(camera_unprojected, a, [](u32 r, u32 c) { return r >= 2 ? Pairs::Even : r == 0 && c == 3 ? Pairs::Outer : Pairs::First; });
    const Matrix m = Times(b, s.projection, [](u32 r, u32) { return r == 3 ? Pairs::Outer : Pairs::First; });
    SpotConstants w{};
    for (u32 i = 0; i < 16; ++i) w[i] = std::bit_cast<u32>(m[i]);
    const float size = static_cast<float>(shadow_size);
    w[16] = std::bit_cast<u32>(size), w[17] = std::bit_cast<u32>(1.0f / size), w[18] = s.strength, w[19] = s.bias;
    return w;
}
Result<Mask> Plan(const MaskFacts& f) {
    const auto no = [](const char* why) { return Refusal{Code::UnprovenFeature, {}, why}; };
    if (f.width == 0 || f.height == 0 || f.target.texture == 0 || f.target.view == 0) return Refusal{Code::NoTarget, {}, "no light mask"};
    if (f.target.width != f.width || f.target.height != f.height || f.depth.width != f.width || f.depth.height != f.height) return no("a mask or a depth of another size than the picture");
    if (f.cascades) return no("the sun's shadow in the light mask");
    if (f.count > MaskLights) return no("more shadowed lights than the mask has components");
    Mask m{.stamp = f.stamp, .width = f.width, .height = f.height, .depth = f.depth, .target = f.target, .camera = f.camera, .sampler = f.sampler};
    if (f.count == 0) return m; // (cleared, and that is all)
    if (f.programs != MaskPrograms) return no("other programs of the light mask");
    if (f.states[0] != Volume || f.states[1] != Strip || f.raster != std::array<u32, 4>{3, 1, 0, 1}) return no("another depth, stencil or raster state of the light mask");
    if (f.depth.texture == 0 || f.depth.view == 0) return Refusal{Code::MissingProducer, {}, "the light mask has no depth"};
    if (f.camera.address == 0 || f.camera.bytes < 80) return Refusal{Code::MissingProducer, {}, "the light mask has no view constants"};
    if (f.sampler == 0 || f.shadow_size == 0) return Refusal{Code::MissingProducer, {}, "the light mask has no way to look shadows up"};
    u32 seen = 0;
    for (u32 i = 0; i < f.count; ++i) {
        const SpotFact& s = f.spots[i];
        if (s.slot >= MaskLights || (seen >> s.slot & 1) != 0) return no("a shadowed light without a component of its own");
        seen |= 1u << s.slot;
        if (s.write_mask != 1u << s.slot) return no("a shadowed light that writes another component than its own");
        if (s.shadow.texture == 0 || s.shadow.view == 0) return Refusal{Code::MissingProducer, {}, "a shadowed light without a shadow map"};
        if (s.shadow.width != f.shadow_size || s.shadow.height != f.shadow_size) return no("a shadow map of another size than the engine says");
        // Unproject the eight corners of the light's clip box. A shared upload may have
        // a different view order by the time the scene snapshot is read.
        std::array<std::array<float, 4>, 8> corners{};
        const auto& t = s.clip_to_world;
        for (u32 j = 0; j < corners.size(); ++j) {
            const float x = j & 1 ? 1.f : -1.f, y = j & 2 ? 1.f : -1.f, z = j & 4 ? 1.f : 0.f;
            auto& p = corners[j];
            for (u32 a = 0; a < 4; ++a) p[a] = ((x * t[a] + y * t[4+a]) + z * t[8+a]) + t[12+a];
            if (!std::isfinite(p[3]) || p[3] <= 0.f) return no("invalid light volume W");
            const float scale = 1.f / p[3];
            for (u32 a = 0; a < 3; ++a) {
                p[a] *= scale;
                if (!std::isfinite(p[a])) return no("invalid light volume coordinate");
            }
            p[3] = 1.f;
        }
        constexpr u8 faces[36] = {0,1,2, 1,3,2, 6,5,4, 7,5,6, 5,3,1, 3,5,7,
                                  6,4,0, 6,0,2, 5,1,0, 0,4,5, 3,7,6, 6,2,3};
        auto& volume = m.volumes.emplace_back();
        for (u32 j = 0; j < volume.size(); ++j) volume[j] = corners[faces[j]];
        m.spots.push_back(s), m.constants.push_back(ConstantsOf(s, f.camera_world, f.camera_unprojected, f.shadow_size));
    }
    return m;
}
std::vector<u8> BlockOf(const Mask& plan) {
    std::vector<u8> b(MaskBlock);
    for (std::size_t i = 0; i < plan.constants.size(); ++i) std::memcpy(&b[i * SpotStride], plan.constants[i].data(), sizeof(SpotConstants));
    std::memcpy(&b[Corners], Corner.data(), sizeof Corner);
    for (std::size_t i = 0; i < plan.volumes.size(); ++i)
        std::memcpy(&b[VolumeStart + i * 36 * 16], plan.volumes[i].data(), 36 * 16);
    return b;
}
Result<MaskNames> Import(const Mask& plan, Imports& imports, ResourceTable& table, const Imports::Content& target, const std::function<Imports::Content(MaskImage, u32)>& image, const std::function<Imports::Content(MaskBuffer)>& buffer) {
    MaskNames n;
    n.target = imports.Put(table, StorageOf(plan.target), target);
    if (plan.spots.empty()) return n;
    for (const BufferFact* f : {&plan.camera}) if (f->address < f->base || f->address + f->bytes > f->base + f->whole) return Refusal{Code::RangeOutOfLease, {}, "the light mask's buffers reach out of their storage"};
    n.depth = imports.Put(table, StorageOf(plan.depth), image(MaskImage::Depth, 0));
    n.camera = imports.Put(table, StorageOf(plan.camera), buffer(MaskBuffer::Camera)), n.camera_part = {plan.camera.address - plan.camera.base, plan.camera.address - plan.camera.base + plan.camera.bytes};
    n.block = imports.Own(table, 0x100, MaskBlock);
    for (u32 i = 0; i < plan.spots.size(); ++i) n.shadows.push_back(imports.Put(table, StorageOf(plan.spots[i].shadow), image(MaskImage::Shadow, i)));
    return n;
}
PassDecl Declare(const Mask& plan, const MaskNames& n) {
    PassDecl d{.name = "light mask"};
    d.uses.push_back({n.target, Stage::ColorTarget, true});
    if (plan.spots.empty()) return d;
    d.uses.push_back({.resource = n.depth, .stage = Stage::DepthTarget, .write = true, .keeps = true, .also = Work(Stage::Pixel, false)}); // (its stencil counts while its depth is looked at)
    d.uses.push_back({n.camera, Stage::Vertex, false, n.camera_part});
    d.uses.push_back({n.block, Stage::Vertex, false, {Corners, MaskBlock}});
    d.uses.push_back({n.block, Stage::Pixel, false, {0, Corners}});
    for (std::size_t i = 0; i < n.shadows.size(); ++i) if (std::find(n.shadows.begin(), n.shadows.begin() + static_cast<std::ptrdiff_t>(i), n.shadows[i]) == n.shadows.begin() + static_cast<std::ptrdiff_t>(i)) d.uses.push_back({n.shadows[i], Stage::Pixel, false});
    return d;
}
} // namespace lighting
