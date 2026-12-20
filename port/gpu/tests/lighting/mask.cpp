// SPDX-License-Identifier: GPL-2.0-or-later
// The light mask as a pass of our own (native/lighting/mask), without the game, over a cave dataset. mask DATASET
// Read scene facts at camera publication. Import the S11 entry attachment and
// compare against the separate exit snapshot, cross-checked at first lighting.
// In connected mode the shadow maps come from the real library replay.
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
    std::vector<u8> depth, camera;      ///< depth: all its depth, then all its stencil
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
    Result_ Draw(const Inputs& in, vk::Sampler sampler,u32 draws=~0u) {
        const u64 n = u64{width_} * height_, map = u64{shadow_} * shadow_ * 4;
        render::gpu::HostBuffer up, back, camera, block;
        const auto make = [&](render::gpu::HostBuffer& b, u64 bytes, render::gpu::HostBuffer::For use) { if (!b.Make(c_.d.vma, bytes, use)) std::puts("FAIL no memory"), std::exit(1); };
        const auto own = BlockOf(in.plan);
        make(up, n * 8 + map * MaskLights, render::gpu::HostBuffer::For::Writing), make(back, n * 16, render::gpu::HostBuffer::For::Reading);
        make(camera, in.camera.size(), render::gpu::HostBuffer::For::Shaders), make(block, own.size(), render::gpu::HostBuffer::For::Drawing);
        std::memcpy(camera.As<u8>(), in.camera.data(), in.camera.size()), std::memcpy(block.As<u8>(), own.data(), own.size());
        std::memcpy(up.As<u8>(), in.depth.data(), n * 5);
        for (std::size_t i = 0; i < in.shadows.size(); ++i) std::memcpy(up.As<u8>() + n * 8 + i * map, in.shadows[i].data(), map);
        MaskBindings b{.target = target_.all, .stencil = depth_.all, .depth = depth_.depth, .camera = {camera.Handle(), 0, in.camera.size()}, .block = {block.Handle(), 0, own.size()}, .sampler = sampler};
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
            if (draws==~0u) gpu_.Encode(cb, in.plan, b);
            else gpu_.Prefix(cb,in.plan,b,draws);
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
    std::vector<std::vector<u8>> game; // independent exit masks
    u64 constants = 0, pairs = 0, dirty_start = 0, dirty_end = 0;
    for (std::size_t k = 0; k < frames.size(); ++k) {
        const Shot& f = frames[k];
        const std::string at = "frame " + std::to_string(f.n) + ": ";
        if (f.cull == nullptr || f.fog == nullptr || f.game.empty()) return std::printf("UNAVAILABLE frame %" PRIu64 " does not hold the cull, the fog and the lighting\n", f.n), 3;
        auto p = Plan(f.mask);
        if (!render::ok(p)) { Fail(at + "refused: " + std::get<render::Refusal>(p).detail); continue; }
        Inputs x{.plan = std::get<Mask>(p), .camera = f.view_constants};
        const json *drawn = Find(f.cull, x.plan.depth.texture), *copy = Find(f.cull, f.facts.images[At(Image::Depth)].texture), *left = Find(f.game[0], x.plan.target.texture);
        if (drawn == nullptr || copy == nullptr || left == nullptr) { Fail(at + "the mask or its depth is not what the tile cull and the lighting bound"); continue; }
        if (x.plan.depth != f.facts.images[At(Image::DepthDrawn)] || x.plan.camera != f.facts.buffers[At(Buffer::ViewConstants)]) Fail(at + "another depth or other view constants than the tile cull's");
        const u64 n = u64{x.plan.width} * x.plan.height;
        const json& boundary = f.boundary;
        if (!boundary.is_object() || boundary.contains("error") || boundary.value("view", 0ull) != f.camera_view ||
            boundary.value("depth_view", 0ull) != f.depth_view || boundary.value("mask_view", 0ull) != f.target_view ||
            !boundary.contains("snapshots")) return std::printf("UNAVAILABLE %sno matching S11 snapshots\n", at.c_str()), 3;
        const auto snapshot = [&](const char* name, u64 id, bool depth) {
            const auto& list = boundary.at("snapshots").at(name);
            if (list.size()!=1 || list.at(0).at("view")!=id || list.at(0).at("depth")!=depth ||
                (depth && !list.at(0).at("stencil").get<bool>()) || list.at(0).at("piece")=="")
                throw std::runtime_error(at + "bad S11 snapshot " + name);
            auto bytes = set.Bytes(Set::Of(list.at(0).at("piece")));
            if (bytes.size()!=n*(depth ? 5 : 4)) throw std::runtime_error(at + "wrong S11 size");
            return bytes;
        };
        x.depth = snapshot("depth", f.depth_view, true);
        game.push_back(snapshot("mask", f.target_view, false));
        if (game.back()!=set.Bytes(Set::Of((*left)["before"]))) Fail(at + "S11 mask changed before lighting");
        const auto first = set.Bytes(Set::Of((*copy)["before"]));
        for (u64 i = 0; i < n; ++i) dirty_start += (first[n * 4 + i] & 7) != 0, dirty_end += (x.depth[n * 4 + i] & 7) != 0;
        for (const SpotFact& s : x.plan.spots) {
            const json* m = Find(f.fog, s.shadow.texture);
            if (m == nullptr || (*m)["view"] != s.shadow.view) { Fail(at + "the fog did not look at the shadow map of slot " + std::to_string(s.slot)); x.shadows.emplace_back(); continue; }
            auto data = set.Bytes(Set::Of((*m)["before"]));
            if (connected::Directory()) data = connected::Read(f.n, "shadow", s.shadow.texture, data.size());
            x.shadows.push_back(std::move(data));
        }
        if (k + 1 < frames.size() && frames[k + 1].n == f.n + 1 && frames[k + 1].n % set.about["frames_a_burst"].get<u64>() != 0) { // (the next frame's memory still has this one's last look-up)
            ++pairs;
            const SpotConstants& c = x.plan.constants.back();
            if (std::equal(c.begin(), c.end(), frames[k + 1].mask_constants.begin())) ++constants;
            else { std::string w; for (u32 i = 0; i < 20; ++i) if (c[i] != frames[k + 1].mask_constants[i]) w += " " + std::to_string(i); Fail(at + "the matrix to the light is not the engine's, words" + w); }
        }
        in.push_back(std::move(x));
    }
    if (bad != 0) return std::puts("FAIL light mask"), 1;
    std::printf("light mask: %zu frames planned; the constants of the last light are the engine's, bit for bit, in %" PRIu64 " of %" PRIu64 " pairs of frames; stencil bits the volumes count in: set in %" PRIu64 " texels of the G-buffer's depth, in %" PRIu64 " at S11 entry\n",
                in.size(), constants, pairs, dirty_start, dirty_end);
    if (pairs == 0 || dirty_start != 0 || dirty_end != 0) Fail("nothing to hold the constants against, or a stencil that counts before the pass");
    // 2. the picture
    dataset::Content c;
    setenv("VK_LAYER_SYNCVAL_SHADER_ACCESSES_HEURISTIC", "1", 1), setenv("VK_LAYER_ENABLE_MESSAGE_LIMIT", "0", 1); // (as in deferred.cpp: otherwise the layer leaves things out)
    c.d.Open(headless::Pick::Gpu, true, headless::Programs::Materials);
    const auto subgroup = c.d.gpu.getProperties2<vk::PhysicalDeviceProperties2,
        vk::PhysicalDeviceSubgroupSizeControlProperties>().get<vk::PhysicalDeviceSubgroupSizeControlProperties>();
    const bool supports = subgroup.minSubgroupSize <= 64 && subgroup.maxSubgroupSize >= 64;
    const bool fixed = subgroup.minSubgroupSize == 64 && subgroup.maxSubgroupSize == 64;
    const bool request = supports && !fixed && (subgroup.requiredSubgroupSizeStages & vk::ShaderStageFlagBits::eCompute);
    dataset::Again again{set, c, fixed || request ? 64u : 0u, request};
    const vk::Sampler sampler = again.SamplerOf(frames[0].fog->whole["samplers"][0]);
    Bench table{c, set, in[0].plan.width, in[0].plan.height, frames[0].mask.shadow_size};
    u64 equal = 0, texels = 0, raw = 0, aligned = 0;
    const bool published = connected::Directory() && std::getenv("TLG_PUBLISHED_REFERENCE");
    std::vector<std::vector<u8>> ours;
    std::size_t stages=0;
    const bool requireSteps=std::getenv("TLG_TEST_MASK_STEPS") || frames.front().boundary.contains("steps");
    if (requireSteps && !connected::Directory()) for (std::size_t k=0;k<in.size();++k) {
        const auto& f=frames[k];
        if (!f.boundary.contains("steps") || f.boundary.at("steps").size()!=5 || in[k].plan.spots.size()!=2)
            return std::puts("UNAVAILABLE incomplete S11 steps"),3;
        for (u32 j=0;j<5;++j) {
            const auto& s=f.boundary.at("steps").at(j);
            const auto name="step"+std::to_string(j);
            const auto& v=f.boundary.at("snapshots").at(name);
            const auto slot=j ? in[k].plan.spots.at((j-1)/2).slot : ~0u;
            if (s.at("name")!=name || s.at("slot")!=slot || s.at("shade")!=(j && j%2==0) ||
                v.size()!=2 || v.at(0).at("view")!=f.target_view || v.at(1).at("view")!=f.depth_view ||
                v.at(0).at("depth")!=false || v.at(1).at("stencil")!=true)
                return std::puts("FAIL wrong S11 step identity"),1;
            const auto got=table.Draw(in[k],sampler,j);
            auto ds=got.depth;
            ds.insert(ds.end(),got.stencil.begin(),got.stencil.end());
            if (got.mask!=set.Bytes(Set::Of(v.at(0).at("piece"))) ||
                ds!=set.Bytes(Set::Of(v.at(1).at("piece"))))
                Fail("S11 attachments frame "+std::to_string(k)+" "+name);
            else ++stages;
        }
    }
    if (!connected::Directory()) std::printf("S11 intermediate snapshots %zu/%zu\n",stages,in.size()*5);
    std::array<u64, 4> lit{};
    for (std::size_t k = 0; k < in.size(); ++k) {
        const Result_ r = table.Draw(in[k], sampler);
        const auto d = Differ(r.mask, game[k]);
        const u64 n = u64{in[k].plan.width} * in[k].plan.height;
        for (u64 i = 0; i < n * 4; ++i) lit[i % 4] += game[k][i] != 0;
        texels += n, equal += Sum(d) == 0;
        ours.push_back(r.mask);
        // A separate counterfactual, never an exception to the raw verdict.
        // Keep depth, stencil, constants and all non-shadow inputs unchanged.
        if (Sum(d) && connected::Directory() && std::getenv("TLG_MASK_ATTRIBUTION")) {
            const Shot& frame = frames[k];
            Inputs original = in[k];
            for (std::size_t j=0; j<original.shadows.size(); ++j) {
                const auto* src = Find(frame.fog, original.plan.spots[j].shadow.texture);
                original.shadows[j] = set.Bytes(Set::Of(src->at("before")));
            }
            if (table.Draw(original, sampler).mask != game[k])
                Fail("original shadows do not recover the captured mask");
            for (std::size_t j=0; j<original.shadows.size(); ++j) {
                Inputs one = original;
                one.shadows[j] = in[k].shadows[j];
                const auto test = table.Draw(one, sampler);
                std::printf("frame %zu native shadow %zu alone: %llu changed channels, matches full substitution %d\n",
                            k,j,(unsigned long long)Sum(Differ(test.mask,game[k])),int(test.mask==r.mask));
            }
            // Replay recorded lighting with only the mask changed. Chain
            // scene colour through all three dispatches on both sides.
            for (int changed : {0,1}) {
                dataset::Change incoming;
                incoming.textures[in[k].plan.target.texture] = changed ? r.mask : game[k];
                for (std::size_t step=0;step<3;++step) {
                    const auto& job = *frame.game.at(step);
                    const auto colour = frame.facts.images[At(Image::SceneColour)].texture;
                    const auto* destination = Find(&job,colour);
                    auto result = again.Run(job,incoming);
                    if (!destination || !result.refused.empty() || !result.left.contains(colour))
                        return std::puts("FAIL mask attribution unavailable"), 1;
                    const auto expected = set.Bytes(Set::Of(destination->at("after")));
                    const auto& bytes = result.left.at(colour);
                    if (bytes.size()!=expected.size() || !n || bytes.empty() || bytes.size()%n)
                        return std::puts("FAIL mask attribution size"), 1;
                    const auto width = bytes.size()/n;
                    std::size_t delta = 0;
                    for (std::size_t off=0;off<bytes.size();off+=width)
                        delta += std::memcmp(bytes.data()+off,expected.data()+off,width)!=0;
                    if (!changed && delta) Fail("recorded colour control does not match");
                    std::printf("frame %zu changed mask %d lighting step %zu colour differences %zu\n",
                                k,changed,step,delta);
                    incoming.textures[colour]=bytes;
                }
            }
        }
        auto expected = game[k];
        if (published) {
            // Map by exact captured bytes, not light order. Restore the original
            // maps as a control, then isolate each light by changing only its
            // independently replayed map. Never sample the candidate for this.
            const auto& f = frames[k];
            Inputs base = in[k];
            std::array<u64,2> types{};
            if (base.shadows.size()!=2) return std::puts("FAIL expected two shadows"), 1;
            for (std::size_t j=0; j<2; ++j) {
                auto& map=base.shadows[j];
                const auto* src=Find(f.fog,base.plan.spots[j].shadow.texture);
                map=set.Bytes(Set::Of(src->at("before")));
                for (u64 t : {1,2}) if (connected::Read(f.n,"original",t,map.size())==map) {
                    if (types[j]) return std::puts("FAIL ambiguous reference map"), 1;
                    types[j]=t;
                }
                if (!types[j]) return std::puts("FAIL missing reference map"), 1;
            }
            if (types[0]==types[1] || table.Draw(base,sampler).mask!=game[k])
                return std::puts("FAIL recorded mask control"), 1;
            for (std::size_t j=0; j<2; ++j) {
                auto oracle=connected::Read(f.n,"published",types[j],base.shadows[j].size());
                if (oracle!=in[k].shadows[j]) Fail("upstream shadow differs from recorded-order reference");
                if (oracle==base.shadows[j]) continue;
                auto trial=base;
                trial.shadows[j]=std::move(oracle);
                const auto channel=base.plan.spots[j].slot;
                auto one=table.Draw(trial,sampler);
                if (one.mask.size()!=expected.size()) return std::puts("FAIL incomplete reference mask"), 1;
                for (std::size_t b=0;b<expected.size();++b) {
                    if (b%4==channel) expected[b]=one.mask[b];
                    else if (one.mask[b]!=game[k][b]) return std::puts("FAIL cross-channel change"), 1;
                }
            }
            connected::Write(f.n,"expectedmask",in[k].plan.target.texture,expected);
            aligned+=expected==r.mask;
        }
        if (expected!=r.mask) Fail("frame " + std::to_string(frames[k].n) + ": differing S11 components " + std::to_string(d[0]) + ", " + std::to_string(d[1]) + ", " + std::to_string(d[2]) + ", " + std::to_string(d[3]));
        for (u64 i = 0; i < n; ++i) raw += std::memcmp(&r.mask[i*4], &game[k][i*4], 4) != 0;
        connected::Write(frames[k].n, "mask", in[k].plan.target.texture, r.mask);
        if (!std::equal(r.depth.begin(), r.depth.end(), in[k].depth.begin())) Fail("frame " + std::to_string(frames[k].n) + ": the depth is not what it was");
        if (!std::equal(r.stencil.begin(), r.stencil.end(), in[k].depth.begin() + static_cast<std::ptrdiff_t>(n * 4))) Fail("frame " + std::to_string(frames[k].n) + ": the stencil is not given back as it was");
    }
    std::printf("our pass, raw: %" PRIu64 " of %zu masks are the game's in every texel; %" PRIu64 " of %" PRIu64 " texels differ; texels with light, by component: %" PRIu64 " %" PRIu64 " %" PRIu64 " %" PRIu64 "\n", equal, in.size(), raw, texels, lit[0], lit[1], lit[2], lit[3]);
    if (published) std::printf("published masks equal %zu/%zu\n",std::size_t(aligned),in.size());
    // 3. what has to be noticed
    const int clean = c.d.validation;
    if (clean != 0) Fail("the validation layer has something to say");
    struct Control { const char* name; std::function<void(Inputs&)> spoil; };
    const auto zero = [](std::vector<u8>& b) { std::fill(b.begin(), b.end(), u8{0}); };
    const std::vector<Control> controls{
        {"the two shadow maps the other way round", [](Inputs& x) { std::swap(x.shadows[0], x.shadows[1]); }},
        {"the two components the other way round", [](Inputs& x) { std::swap(x.plan.spots[0].slot, x.plan.spots[1].slot); }},
        {"the two volumes the other way round", [](Inputs& x) { std::swap(x.plan.volumes[0], x.plan.volumes[1]); }},
        {"the first light's matrix for both", [](Inputs& x) { x.plan.constants[1] = x.plan.constants[0]; }},
        {"one light fewer", [](Inputs& x) { x.plan.volumes.pop_back(), x.plan.spots.pop_back(), x.plan.constants.pop_back(); }},
        {"a stencil that counts one already", [](Inputs& x) { for (u64 i = u64{x.plan.width} * x.plan.height * 4; i < x.depth.size(); ++i) x.depth[i] |= 1; }},
        {"no depth", [&](Inputs& x) { std::fill_n(x.depth.begin(), u64{x.plan.width} * x.plan.height * 4, u8{0}); }},
        {"no first shadow map", [&](Inputs& x) { zero(x.shadows[0]); }},
        {"no second shadow map", [&](Inputs& x) { zero(x.shadows[1]); }},
        {"no volumes", [&](Inputs& x) { for (auto& v : x.plan.volumes) v = {}; }},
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
            std::swap(x.plan.volumes[0], x.plan.volumes[1]), std::swap(x.plan.spots[0], x.plan.spots[1]), std::swap(x.plan.constants[0], x.plan.constants[1]), std::swap(x.shadows[0], x.shadows[1]);
            same += Sum(Differ(table.Draw(x, sampler).mask, ours[k])) == 0;
        }
        if (same != in.size()) Fail("light order changed the mask");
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
        {"a shadow map of another size", [](MaskFacts& f) { f.spots[0].shadow.width = 1024; }}, {"a missing light matrix", [](MaskFacts& f) { f.spots[1].clip_to_world = {}; }}, {"another program", [](MaskFacts& f) { f.programs[2] ^= 1; }},
        {"another stencil state", [](MaskFacts& f) { f.states[0][5] = 5; }}, {"another state of the strip", [](MaskFacts& f) { f.states[1][6] = 0; }}, {"another raster state", [](MaskFacts& f) { f.raster[1] = 2; }},
        {"no sampler", [](MaskFacts& f) { f.sampler = 0; }}, {"no depth", [](MaskFacts& f) { f.depth = {}; }}, {"a depth of another size", [](MaskFacts& f) { f.depth.width *= 2; }}, {"no mask", [](MaskFacts& f) { f.target = {}; }},
        {"no view constants", [](MaskFacts& f) { f.camera = {}; }}, {"invalid volume coordinate", [](MaskFacts& f) { f.spots[0].clip_to_world[0] = std::numeric_limits<float>::infinity(); }}};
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
