// SPDX-License-Identifier: GPL-2.0-or-later
// The light mask as a pass of our own (native/lighting/mask), without the game, over a cave dataset. mask DATASET
// The recording has no light mask among its passes, but all that goes in and what came out: the engine's tables, matrices and the lights' volumes in its memory, the depth with its stencil as
// the tile cull found it, the shadow maps as the fog found them, and the mask as the lighting found it. So: facts out of the memory -> plan -> our one rendering -> the game's picture, bit for bit.
// Then what has to be noticed (another shadow map, another component, a stencil that counts already, each input as zeros) and what has to be refused.
#include <cinttypes>
#include <functional>
#include <tuple>
#include "lighting/mask_gpu.h"
#include "render_gpu/host_buffer.h"
#include "scene_replay/dispatch.h"
#include "shots.h"
using namespace lighting;
namespace {
const json* Find(const dataset::Dispatch* d, u64 texture) {
    if (d != nullptr) for (const json& x : d->whole["images"]) if (x["texture"] == texture) return &x;
    return nullptr;
}
/// The SPIR-V the game's backend had made of the mask's three programs, as it paired them
std::array<std::vector<u32>, 3> Modules(const Set& set) {
    const auto text = [&](const char* what) { return json::parse(set.Bytes(Set::Of(set.about[what]["piece"]))); };
    std::map<std::pair<std::string, std::string>, std::vector<std::string>> all;
    for (const json& m : text("programs")) all[{m[0], m[1]}].push_back(m[2]);
    std::array<std::vector<u32>, 3> out;
    const auto words = [&](const char* stage, const json& s, std::vector<u32>& to) {
        const auto b = set.Bytes(Set::Of(all.at({stage, s["hash"]}).at(s["module"])));
        to.resize(b.size() / 4), std::memcpy(to.data(), b.data(), to.size() * 4);
    };
    const auto is = [](const json& p, const char* s, u32 hash) { return p.contains(s) && std::stoull(p[s]["hash"].get<std::string>(), nullptr, 16) == hash; };
    for (const json& p : text("library")) {
        if (out[0].empty() && is(p, "vs", MaskPrograms[0])) words("vertex", p["vs"], out[0]);
        if (out[1].empty() && is(p, "vs", MaskPrograms[1]) && is(p, "ps", MaskPrograms[2])) words("vertex", p["vs"], out[1]), words("pixel", p["ps"], out[2]);
    }
    return out;
}
struct Picture { vk::Image image; vk::ImageView all, depth; };
struct Inputs { ///< of one drawing: the recorded bytes, to be spoiled
    Mask plan;
    std::vector<u8> depth, camera, volumes;      ///< depth: all its depth, then all its stencil
    std::vector<std::vector<u8>> shadows;        ///< by light
};
struct Result_ { std::vector<u8> mask, stencil, depth; };
class Bench {
public:
    Bench(dataset::Content& c, const Set& set, u32 width, u32 height, u32 shadow) : c_(c), width_(width), height_(height), shadow_(shadow) {
        gpu_.Make(c.d.device);
        const auto m = Modules(set);
        if (const char* why = gpu_.Load({m[0], m[1], m[2]}, vk::Format::eR8G8B8A8Unorm, vk::Format::eD32SfloatS8Uint)) std::printf("FAIL cannot make %s\n", why), std::exit(1);
        using U = vk::ImageUsageFlagBits;
        using A = vk::ImageAspectFlagBits;
        depth_ = Make(vk::Format::eD32SfloatS8Uint, width, height, U::eDepthStencilAttachment | U::eSampled, A::eDepth | A::eStencil, A::eDepth);
        target_ = Make(vk::Format::eR8G8B8A8Unorm, width, height, U::eColorAttachment | U::eSampled, A::eColor, A::eColor);
        for (Picture& s : shadows_) s = Make(vk::Format::eD32Sfloat, shadow, shadow, U::eSampled | U::eDepthStencilAttachment, A::eDepth, A::eDepth);
        // (the sampler that compares: as the port made it for the recorded fog, which looks at the same maps with the engine's same object)
    }
    Result_ Draw(const Inputs& in, vk::Sampler sampler) {
        const u64 n = u64{width_} * height_, map = u64{shadow_} * shadow_ * 4;
        render::gpu::HostBuffer up, back, camera, volumes, block;
        const auto make = [&](render::gpu::HostBuffer& b, u64 bytes, render::gpu::HostBuffer::For use) { if (!b.Make(c_.d.vma, bytes, use)) std::puts("FAIL no memory"), std::exit(1); };
        const auto own = BlockOf(in.plan);
        make(up, n * 8 + map * MaskLights, render::gpu::HostBuffer::For::Writing), make(back, n * 16, render::gpu::HostBuffer::For::Reading);
        make(camera, in.camera.size(), render::gpu::HostBuffer::For::Shaders), make(volumes, in.volumes.size(), render::gpu::HostBuffer::For::Drawing), make(block, own.size(), render::gpu::HostBuffer::For::Drawing);
        std::memcpy(camera.As<u8>(), in.camera.data(), in.camera.size()), std::memcpy(volumes.As<u8>(), in.volumes.data(), in.volumes.size()), std::memcpy(block.As<u8>(), own.data(), own.size());
        std::memcpy(up.As<u8>(), in.depth.data(), n * 5);
        for (std::size_t i = 0; i < in.shadows.size(); ++i) std::memcpy(up.As<u8>() + n * 8 + i * map, in.shadows[i].data(), map);
        MaskBindings b{.target = target_.all, .stencil = depth_.all, .depth = depth_.depth, .camera = {camera.Handle(), 0, in.camera.size()}, .volumes = {volumes.Handle(), 0, in.plan.volumes.bytes}, .block = {block.Handle(), 0, own.size()}, .sampler = sampler};
        for (std::size_t i = 0; i < in.plan.spots.size(); ++i) b.shadows.push_back(shadows_[i].depth);
        if (std::string why; !gpu_.Resolves(in.plan, b, why)) return Fail(why), Result_{};
        using A = vk::ImageAspectFlagBits;
        constexpr auto General = vk::ImageLayout::eGeneral;
        const auto part = [](u64 at, A aspect, u32 w, u32 h) { return vk::BufferImageCopy{.bufferOffset = at, .imageSubresource = {aspect, 0, 0, 1}, .imageExtent = {w, h, 1}}; };
        c_.d.Run([&](vk::CommandBuffer cb) {
            headless::Device::Everything(cb);
            cb.clearColorImage(target_.image, General, vk::ClearColorValue{std::array<float, 4>{.3f, .6f, .9f, 1.f}}, vk::ImageSubresourceRange{A::eColor, 0, 1, 0, 1}); // (what stands there before must not matter)
            cb.copyBufferToImage(up.Handle(), depth_.image, General, std::array{part(0, A::eDepth, width_, height_), part(n * 4, A::eStencil, width_, height_)});
            for (std::size_t i = 0; i < in.shadows.size(); ++i) cb.copyBufferToImage(up.Handle(), shadows_[i].image, General, part(n * 8 + i * map, A::eDepth, shadow_, shadow_));
            headless::Device::Everything(cb);
            gpu_.Encode(cb, in.plan, b);
            headless::Device::Everything(cb);
            cb.copyImageToBuffer(target_.image, General, back.Handle(), part(0, A::eColor, width_, height_));
            cb.copyImageToBuffer(depth_.image, General, back.Handle(), std::array{part(n * 4, A::eDepth, width_, height_), part(n * 8, A::eStencil, width_, height_)});
            headless::Device::Everything(cb);
        });
        const u8* o = back.As<u8>();
        return {{o, o + n * 4}, {o + n * 8, o + n * 9}, {o + n * 4, o + n * 8}};
    }

private:
    Picture Make(vk::Format format, u32 w, u32 h, vk::ImageUsageFlags usage, vk::ImageAspectFlags all, vk::ImageAspectFlags depth) {
        Picture p;
        p.image = c_.d.MakeImage({.imageType = vk::ImageType::e2D, .format = format, .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = vk::SampleCountFlagBits::e1,
                                  .usage = usage | vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eTransferDst});
        const auto view = [&](vk::ImageAspectFlags a) { return headless::Vk(c_.d.device.createImageView({.image = p.image, .viewType = vk::ImageViewType::e2D, .format = format, .subresourceRange = {a, 0, 1, 0, 1}})); };
        p.all = view(all), p.depth = view(depth);
        c_.d.Run([&](vk::CommandBuffer cb) { headless::Device::ToGeneral(cb, p.image, {all, 0, 1, 0, 1}); });
        return p;
    }
    dataset::Content& c_;
    MaskGpu gpu_;
    u32 width_, height_, shadow_;
    Picture depth_, target_;
    std::array<Picture, MaskLights> shadows_;
};
std::array<u64, 4> Differ(const std::vector<u8>& a, const std::vector<u8>& b) { ///< texels, by component
    std::array<u64, 4> d{};
    if (a.size() != b.size()) return {~0ull, ~0ull, ~0ull, ~0ull};
    for (std::size_t i = 0; i < a.size(); ++i) d[i % 4] += a[i] != b[i];
    return d;
}
u64 Sum(const std::array<u64, 4>& d) { return d[0] + d[1] + d[2] + d[3]; }
} // namespace
int main(int argc, char** argv) {
    Set set;
    if (const std::string why = argc < 2 ? "mask DATASET" : set.Open(argv[1]); !why.empty()) return std::printf("FAIL %s\n", why.c_str()), 1;
    replay::Mapped memory;
    const auto frames = Read(set, memory);
    if (frames.empty()) return std::puts("UNAVAILABLE no G-buffer moment in this dataset"), 3;
    // 1. the facts against what the game's passes bound, and the matrix against what its last look-up left in the engine's block
    std::vector<Inputs> in;
    std::vector<std::vector<u8>> game, copies; // (copies: the depth copy, made before the pass)
    u64 constants = 0, pairs = 0, dirty_start = 0, dirty_end = 0;
    for (std::size_t k = 0; k < frames.size(); ++k) {
        const Shot& f = frames[k];
        const std::string at = "frame " + std::to_string(f.n) + ": ";
        if (f.cull == nullptr || f.fog == nullptr || f.game.empty()) return std::printf("UNAVAILABLE frame %" PRIu64 " does not hold the cull, the fog and the lighting\n", f.n), 3;
        auto p = Plan(f.mask);
        if (!render::ok(p)) { Fail(at + "refused: " + std::get<render::Refusal>(p).detail); continue; }
        Inputs x{.plan = std::get<Mask>(p), .camera = f.view_constants, .volumes = f.volumes};
        const json *drawn = Find(f.cull, x.plan.depth.texture), *copy = Find(f.cull, f.facts.images[At(Image::Depth)].texture), *left = Find(f.game[0], x.plan.target.texture);
        if (drawn == nullptr || copy == nullptr || left == nullptr) { Fail(at + "the mask or its depth is not what the tile cull and the lighting bound"); continue; }
        if (x.plan.depth != f.facts.images[At(Image::DepthDrawn)] || x.plan.camera != f.facts.buffers[At(Buffer::ViewConstants)]) Fail(at + "another depth or other view constants than the tile cull's");
        x.depth = set.Bytes(Set::Of((*drawn)["before"])), game.push_back(set.Bytes(Set::Of((*left)["before"])));
        const u64 n = u64{x.plan.width} * x.plan.height;
        const auto first = set.Bytes(Set::Of((*copy)["before"]));
        copies.push_back(first);
        for (u64 i = 0; i < n; ++i) dirty_start += (first[n * 4 + i] & 7) != 0, dirty_end += (x.depth[n * 4 + i] & 7) != 0;
        for (const SpotFact& s : x.plan.spots) {
            const json* m = Find(f.fog, s.shadow.texture);
            if (m == nullptr || (*m)["view"] != s.shadow.view) { Fail(at + "the fog did not look at the shadow map of slot " + std::to_string(s.slot)); x.shadows.emplace_back(); continue; }
            x.shadows.push_back(set.Bytes(Set::Of((*m)["before"])));
        }
        if (k + 1 < frames.size() && frames[k + 1].n == f.n + 1 && frames[k + 1].n % set.about["frames_a_burst"].get<u64>() != 0) { // (the next frame's memory still has this one's last look-up)
            ++pairs;
            const SpotConstants& c = x.plan.constants.back();
            if (std::equal(c.begin(), c.end(), frames[k + 1].mask_constants.begin())) ++constants;
            else { std::string w; for (u32 i = 0; i < 20; ++i) if (c[i] != frames[k + 1].mask_constants[i]) w += " " + std::to_string(i); Fail(at + "the matrix to the light is not the engine's, words" + w); }
        }
        in.push_back(std::move(x));
    }
    { // do the volumes in the recorded memory follow their lights from frame to frame?
        for (u32 light = 0; light < 2; ++light) {
            u64 steps = 0, volume = 0, matrix = 0;
            for (std::size_t k = 1; k < frames.size(); ++k) {
                const auto &a = frames[k - 1], &b = frames[k];
                if (a.mask.count <= light || b.mask.count <= light) continue;
                const u64 at = u64{a.mask.spots[light].first} * 16;
                ++steps, volume += std::memcmp(&a.volumes[at], &b.volumes[at], 36 * 16) != 0, matrix += a.mask.spots[light].world != b.mask.spots[light].world || a.mask.spots[light].projection != b.mask.spots[light].projection;
            }
            std::printf("light %u over %" PRIu64 " steps from frame to frame: its matrices changed in %" PRIu64 ", its volume in the recorded memory in %" PRIu64 "\n", light, steps, matrix, volume);
        }
    }
    if (bad != 0) return std::puts("FAIL light mask"), 1;
    std::printf("light mask: %zu frames planned; the constants of the last light are the engine's, bit for bit, in %" PRIu64 " of %" PRIu64 " pairs of frames; stencil bits the volumes count in: set in %" PRIu64 " texels of the G-buffer's depth, in %" PRIu64 " of the drawn one behind the pass\n",
                in.size(), constants, pairs, dirty_start, dirty_end);
    if (pairs == 0 || dirty_start != 0 || dirty_end != 0) Fail("nothing to hold the constants against, or a stencil that counts before the pass");
    // 2. the picture
    dataset::Content c;
    setenv("VK_LAYER_SYNCVAL_SHADER_ACCESSES_HEURISTIC", "1", 1), setenv("VK_LAYER_ENABLE_MESSAGE_LIMIT", "0", 1); // (as in deferred.cpp: otherwise the layer leaves things out)
    c.d.Open(headless::Pick::Gpu, true, headless::Programs::Materials);
    dataset::Again again{set, c, 64, true};
    const vk::Sampler sampler = again.SamplerOf(frames[0].fog->whole["samplers"][0]);
    Bench table{c, set, in[0].plan.width, in[0].plan.height, frames[0].mask.shadow_size};
    u64 equal = 0, texels = 0, raw = 0, unavailable = 0, marked_all = 0, moved_all = 0, rebuilt = 0, rebuilt_texels = 0;
    std::vector<std::vector<u8>> ours;
    std::array<u64, 4> lit{};
    for (std::size_t k = 0; k < in.size(); ++k) {
        const Result_ r = table.Draw(in[k], sampler);
        const auto d = Differ(r.mask, game[k]);
        const u64 n = u64{in[k].plan.width} * in[k].plan.height;
        for (u64 i = 0; i < n * 4; ++i) lit[i % 4] += game[k][i] != 0;
        texels += n, equal += Sum(d) == 0;
        ours.push_back(r.mask);
        // The recorded depth is the one the tile cull found: behind this pass the game marked class 8 (stencil bit 3) and wrote depth there. Where it did, what this pass saw is not in the
        // recording. Counted, never excused: a differing texel anywhere else fails
        u64 later = 0, later_other = 0, elsewhere = 0;
        for (u64 i = 0; i < n; ++i) {
            const bool differs = std::memcmp(&r.mask[i * 4], &game[k][i * 4], 4) != 0, marked = (in[k].depth[n * 4 + i] & 8) != 0;
            const bool moved = std::memcmp(&in[k].depth[i * 4], &copies[k][i * 4], 4) != 0;
            later += marked, later_other += marked && moved, raw += differs, unavailable += differs && marked && moved, elsewhere += differs && !(marked && moved);
        }
        marked_all += later, moved_all += later_other;
        if (elsewhere != 0) Fail("frame " + std::to_string(frames[k].n) + ": " + std::to_string(elsewhere) + " texels are not the game's where the recorded depth is the one the pass saw; by component: " + std::to_string(d[0]) + " " + std::to_string(d[1]) + " " + std::to_string(d[2]) + " " + std::to_string(d[3]));
        // and with the depth the copy kept from before, on those texels alone
        Inputs back = in[k];
        for (u64 i = 0; i < n; ++i) if ((back.depth[n * 4 + i] & 8) != 0) std::memcpy(&back.depth[i * 4], &copies[k][i * 4], 4);
        const auto e = Differ(table.Draw(back, sampler).mask, game[k]);
        rebuilt += Sum(e) == 0, rebuilt_texels += Sum(e);
        if (!std::equal(r.depth.begin(), r.depth.end(), in[k].depth.begin())) Fail("frame " + std::to_string(frames[k].n) + ": the depth is not what it was");
        if (!std::equal(r.stencil.begin(), r.stencil.end(), in[k].depth.begin() + static_cast<std::ptrdiff_t>(n * 4))) Fail("frame " + std::to_string(frames[k].n) + ": the stencil is not given back as it was");
    }
    std::printf("our pass, raw: %" PRIu64 " of %zu masks are the game's in every texel; %" PRIu64 " of %" PRIu64 " texels differ; texels with light, by component: %" PRIu64 " %" PRIu64 " %" PRIu64 " %" PRIu64 "\n", equal, in.size(), raw, texels, lit[0], lit[1], lit[2], lit[3]);
    std::printf("  marked class 8 behind the pass: %" PRIu64 " texels, the depth changed there since the copy: %" PRIu64 "; differing texels among those (UNAVAILABLE: the depth the pass saw is not recorded): %" PRIu64 "; differing anywhere else: %" PRIu64 "\n", marked_all, moved_all, unavailable, raw - unavailable);
    std::printf("  with the copy's depth on the marked texels: %" PRIu64 " of %zu masks are the game's in every texel, %" PRIu64 " texels differ\n", rebuilt, in.size(), rebuilt_texels);
    if (rebuilt != in.size()) Fail("with the depth from before the mark the picture is still not the game's");
    if (bad != 0) { // where it goes wrong, to be read by a person
        const std::size_t k = in.size() - 1;
        const u64 n = u64{in[k].plan.width} * in[k].plan.height;
        const auto tell = [&](const char* what, const std::vector<u8>& got) {
            u64 none = 0, more = 0, other = 0, x0 = ~0ull, x1 = 0, y0 = ~0ull, y1 = 0;
            for (u64 i = 0; i < n; ++i) {
                const u8 a = got[i * 4 + 1], b = game[k][i * 4 + 1];
                if (a == b) continue;
                none += a == 0, more += b == 0, other += a != 0 && b != 0;
                x0 = std::min(x0, i % in[k].plan.width), x1 = std::max(x1, i % in[k].plan.width), y0 = std::min(y0, i / in[k].plan.width), y1 = std::max(y1, i / in[k].plan.width);
            }
            std::printf("  last frame, second light, %s: ours empty where the game's is not: %" PRIu64 "; ours lit where the game's is empty: %" PRIu64 "; both lit, other value: %" PRIu64 "; within x %" PRIu64 "..%" PRIu64 ", y %" PRIu64 "..%" PRIu64 "; first component differs in %" PRIu64 "\n",
                        what, none, more, other, x0, x1, y0, y1, Differ(got, game[k])[0]);
        };
        tell("as planned", ours[k]);
        for (const auto& [name, a, b] : {std::tuple{"both in the first volume", 0u, 0u}, std::tuple{"both in the second volume", 36u, 36u}, std::tuple{"volumes swapped", 36u, 0u}, std::tuple{"second light in the third volume", 0u, 72u}, std::tuple{"second light in the fourth volume", 0u, 108u}}) {
            Inputs x = in[k];
            x.plan.spots[0].first = a, x.plan.spots[1].first = b;
            tell(name, table.Draw(x, sampler).mask);
        }
        std::printf("  entries as read: slot %u first %u, slot %u first %u; the fog's record has %zu images\n", in[k].plan.spots[0].slot, in[k].plan.spots[0].first, in[k].plan.spots[1].slot, in[k].plan.spots[1].first, frames[k].fog->whole["images"].size());
    }
    // 3. what has to be noticed
    const int clean = c.d.validation;
    if (clean != 0) Fail("the validation layer has something to say");
    struct Control { const char* name; std::function<void(Inputs&)> spoil; };
    const auto zero = [](std::vector<u8>& b) { std::fill(b.begin(), b.end(), u8{0}); };
    const std::vector<Control> controls{
        {"the two shadow maps the other way round", [](Inputs& x) { std::swap(x.shadows[0], x.shadows[1]); }},
        {"the two components the other way round", [](Inputs& x) { std::swap(x.plan.spots[0].slot, x.plan.spots[1].slot); }},
        {"the two volumes the other way round", [](Inputs& x) { std::swap(x.plan.spots[0].first, x.plan.spots[1].first); }},
        {"the first light's matrix for both", [](Inputs& x) { x.plan.constants[1] = x.plan.constants[0]; }},
        {"one light fewer", [](Inputs& x) { x.plan.spots.pop_back(), x.plan.constants.pop_back(); }},
        {"a stencil that counts one already", [](Inputs& x) { for (u64 i = u64{x.plan.width} * x.plan.height * 4; i < x.depth.size(); ++i) x.depth[i] |= 1; }},
        {"no depth", [&](Inputs& x) { std::fill_n(x.depth.begin(), u64{x.plan.width} * x.plan.height * 4, u8{0}); }},
        {"no first shadow map", [&](Inputs& x) { zero(x.shadows[0]); }},
        {"no second shadow map", [&](Inputs& x) { zero(x.shadows[1]); }},
        {"no volumes", [&](Inputs& x) { zero(x.volumes); }},
        {"no camera", [&](Inputs& x) { zero(x.camera); }},
        {"no bias", [](Inputs& x) { for (auto& k : x.plan.constants) k[19] = 0; }},
        {"the word nobody looks at", [](Inputs& x) { for (auto& k : x.plan.constants) k[18] = 0x7fc00000; }},
    };
    for (const Control& q : controls) {
        u64 seen = 0, most = 0;
        for (std::size_t k = 0; k < in.size(); ++k) {
            Inputs x = in[k];
            q.spoil(x);
            const u64 d = Sum(Differ(table.Draw(x, sampler).mask, ours[k]));
            seen += d != 0, most = std::max(most, d);
        }
        std::printf("  %-42s noticed in %" PRIu64 " of %zu frames, up to %" PRIu64 " texels\n", q.name, seen, in.size(), most);
        const bool expected = &q != &controls.back();
        if ((seen != 0) != expected) Fail(std::string{q.name} + (expected ? " is not noticed" : " makes a difference after all"));
    }
    { // another order of the lights: each has a component of its own, and gives the count back
        u64 same = 0;
        for (std::size_t k = 0; k < in.size(); ++k) {
            Inputs x = in[k];
            std::swap(x.plan.spots[0], x.plan.spots[1]), std::swap(x.plan.constants[0], x.plan.constants[1]), std::swap(x.shadows[0], x.shadows[1]);
            same += Sum(Differ(table.Draw(x, sampler).mask, ours[k])) == 0;
        }
        std::printf("the lights in the other order: the same picture in %" PRIu64 " of %zu frames\n", same, in.size());
    }
    { // no lights: cleared, nothing else touched
        MaskFacts f = frames[0].mask;
        f.count = 0;
        auto p = Plan(f);
        if (!render::ok(p)) Fail("a frame without shadowed lights is refused");
        else {
            Inputs x = in[0];
            x.plan = std::get<Mask>(p);
            const Result_ r = table.Draw(x, sampler);
            if (std::any_of(r.mask.begin(), r.mask.end(), [](u8 b) { return b != 0; })) Fail("without lights the mask is not empty");
        }
    }
    if (c.d.validation != clean) Fail("the validation layer has something to say about the controls");
    // 4. what has to be refused
    const std::vector<std::pair<const char*, std::function<void(MaskFacts&)>>> wrong{
        {"the sun's cascades", [](MaskFacts& f) { f.cascades = true; }}, {"five lights", [](MaskFacts& f) { f.count = 5; }}, {"a fifth slot", [](MaskFacts& f) { f.spots[1].slot = 4; }},
        {"one slot twice", [](MaskFacts& f) { f.spots[1].slot = 0; }}, {"a slot that writes elsewhere", [](MaskFacts& f) { f.spots[1].write_mask = 1; }}, {"a light without a shadow map", [](MaskFacts& f) { f.spots[1].shadow = {}; }},
        {"a shadow map of another size", [](MaskFacts& f) { f.spots[0].shadow.width = 1024; }}, {"a volume outside its buffer", [](MaskFacts& f) { f.spots[1].first = 4090; }}, {"another program", [](MaskFacts& f) { f.programs[2] ^= 1; }},
        {"another stencil state", [](MaskFacts& f) { f.states[0][5] = 5; }}, {"another state of the strip", [](MaskFacts& f) { f.states[1][6] = 0; }}, {"another raster state", [](MaskFacts& f) { f.raster[1] = 2; }},
        {"no sampler", [](MaskFacts& f) { f.sampler = 0; }}, {"no depth", [](MaskFacts& f) { f.depth = {}; }}, {"a depth of another size", [](MaskFacts& f) { f.depth.width *= 2; }}, {"no mask", [](MaskFacts& f) { f.target = {}; }},
        {"no view constants", [](MaskFacts& f) { f.camera = {}; }}, {"no volumes", [](MaskFacts& f) { f.volumes = {}; }}};
    u64 refused = 0;
    for (const auto& [name, change] : wrong) {
        MaskFacts f = frames[0].mask;
        change(f);
        if (render::ok(Plan(f))) Fail(std::string{name} + " is taken"); else ++refused;
    }
    std::printf("refused: %" PRIu64 " of %zu; validation messages: %d\n", refused, wrong.size(), c.d.validation);
    std::printf("%s light mask over %s: %zu frames, %d failed\n", bad == 0 ? "PASS" : "FAIL", argv[1], in.size(), bad);
    return bad == 0 ? 0 : 1;
}
